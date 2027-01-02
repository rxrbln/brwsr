// A file with data of one origin, which other processes may read and replace at any time
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/origin_file.h"

#include <dirent.h>
#include <fcntl.h>
#if !defined(BRWSR_KRNL) && !defined(_WIN32)
#include <sys/file.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <process.h>
#include <windows.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <cstdio>

namespace brwsr {

namespace {

std::string directory_of(const std::string& path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? "." : path.substr(0, slash + 1);
}

// The kernel drops the lock when its process ends. Without locks on the file system nobody has it.
class DirectoryLock {
public:
#if defined(BRWSR_KRNL) || defined(_WIN32)
    explicit DirectoryLock(const std::string&) {}
    ~DirectoryLock() = default;
    bool held() const { return true; }
    bool busy() const { return false; }
#else
    explicit DirectoryLock(const std::string& path) : _fd(::open(directory_of(path).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
        while (_fd >= 0 && !_held) {
            if (::flock(_fd, LOCK_EX | LOCK_NB) == 0) _held = true;
            else if (errno != EINTR) {
                _busy = errno == EWOULDBLOCK;
                break;
            }
        }
    }
    ~DirectoryLock() {
        if (_fd >= 0) ::close(_fd);
    }
    bool held() const { return _held; }
    bool busy() const { return _busy; } // somebody else has it
#endif
    DirectoryLock(const DirectoryLock&) = delete;
    DirectoryLock& operator=(const DirectoryLock&) = delete;

#if !defined(BRWSR_KRNL) && !defined(_WIN32)
private:
    int _fd;
    bool _held = false, _busy = false;
#endif
};

#ifndef _WIN32
const timespec& modified(const struct stat& st) {
#ifdef __APPLE__
    return st.st_mtimespec;
#else
    return st.st_mtim;
#endif
}
#endif

} // namespace

int64_t OriginFile::size() const {
    struct stat now {};
    return *this && ::stat(_place.path.c_str(), &now) == 0 ? static_cast<int64_t>(now.st_size) : -1;
}

bool OriginFile::file_stamp(int fd, Stamp& stamp) {
#ifdef _WIN32
    // The CRT reports different device numbers for stat and fstat and no useful inode.
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(reinterpret_cast<HANDLE>(::_get_osfhandle(fd)), &info)) return false;
    stamp = {(uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow,
             (uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime,
             (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow, info.dwVolumeSerialNumber, true};
    return true;
#else
    return ::fstat(fd, &stamp) == 0;
#endif
}

bool OriginFile::changed() const {
    Stamp now {};
#ifdef _WIN32
    // Metadata-only open with full sharing avoids interfering with concurrent MoveFileExA replacements.
    const HANDLE h = ::CreateFileA(_place.path.c_str(), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        return (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) || _stamp.present;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) != 0;
    ::CloseHandle(h);
    if (!ok) return true;
    now = {(uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow,
           (uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime,
           (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow, info.dwVolumeSerialNumber, true};
    return now != _stamp;
#else
    if (::stat(_place.path.c_str(), &now) != 0) return _stamp.st_ino != 0;
    return now.st_ino != _stamp.st_ino || now.st_dev != _stamp.st_dev || now.st_size != _stamp.st_size ||
           modified(now).tv_sec != modified(_stamp).tv_sec || modified(now).tv_nsec != modified(_stamp).tv_nsec;
#endif
}

OriginFile::Read OriginFile::read(std::string& out) {
    out.clear();
    _stamp = {};
    _damaged = false;
    FILE* fp = std::fopen(_place.path.c_str(), "rb");
    if (!fp) return errno == ENOENT ? Read::None : Read::Unreadable;
    Stamp stamp {};
    bool ok = file_stamp(::fileno(fp), stamp);
    if (ok && stamp.st_size > 0) out.reserve(static_cast<size_t>(stamp.st_size));
    char part[65536];
    for (size_t n; ok && (n = std::fread(part, 1, sizeof part, fp)) > 0;) out.append(part, n);
    ok = ok && !std::ferror(fp);
    std::fclose(fp);
    if (!ok) {
        out.clear();
        return Read::Unreadable;
    }
    _stamp = stamp;
    return Read::Ok;
}

void OriginFile::damaged() { _damaged = true; }

// Under the first name that is free: a copy that was kept before stays
bool OriginFile::set_aside() const {
    for (unsigned n = 0;; ++n) {
        const std::string name = _place.path + ".damaged" + (n ? "-" + std::to_string(n) : "");
#ifndef _WIN32
        if (::link(_place.path.c_str(), name.c_str()) == 0) return true;
        if (errno == EEXIST) continue;
        // No hard links on this file system
        struct stat st {};
        if (::lstat(name.c_str(), &st) == 0) continue;
        return std::rename(_place.path.c_str(), name.c_str()) == 0;
#else
        struct stat st {};
        if (::stat(name.c_str(), &st) == 0) continue;
        return ::MoveFileExA(_place.path.c_str(), name.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#endif
    }
}

uint64_t OriginFile::group_bytes() const {
    if (_place.group.empty()) return 0;
    const std::string dir = directory_of(_place.path), own = _place.path.substr(_place.path.rfind('/') + 1);
    DIR* d = ::opendir(dir.c_str());
    if (!d) return 0;
    uint64_t sum = 0;
    while (const dirent* e = ::readdir(d)) {
        const std::string_view name = e->d_name;
        struct stat st {};
#ifdef _WIN32
        const std::string full = (dir.back() == '/' ? dir : dir + "/") + e->d_name;
        if (name != own && name.ends_with(_place.group) && ::stat(full.c_str(), &st) == 0)
#elif defined(BRWSR_KRNL)
        const std::string full = (dir.back() == '/' ? dir : dir + "/") + e->d_name;
        if (name != own && name.ends_with(_place.group) && ::lstat(full.c_str(), &st) == 0)
#else
        if (name != own && name.ends_with(_place.group) && ::fstatat(::dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0)
#endif
            sum += static_cast<uint64_t>(st.st_size);
    }
    ::closedir(d);
    return sum;
}

OriginFile::Write OriginFile::replace(std::string_view bytes, bool last) {
    const DirectoryLock lock(_place.path);
    if (lock.busy() && !last) {
        const auto now = std::chrono::steady_clock::now();
        if (_busy_since == std::chrono::steady_clock::time_point{}) _busy_since = now;
        if (now - _busy_since >= kPatience && !_reported) {
            _reported = true;
            std::fprintf(stderr, "[storage] another process keeps the lock, changes wait: %s\n", _place.path.c_str());
        }
        return Write::Busy;
    }
    _busy_since = {};
    _reported = false;
    if (changed()) return Write::Changed;
    if (!_place.group.empty() && bytes.size() > static_cast<uint64_t>(_stamp.st_size) && group_bytes() + bytes.size() > kGroupBytes) return Write::Full;
    if (_damaged && !set_aside()) return Write::Failed;
    _damaged = false;
    // The old file stays until the new one is complete. Without the lock another process may be using the usual name.
    const std::string next = _place.path + ".new" + (lock.held() ? "" : "-" + std::to_string(::getpid()));
    FILE* fp = std::fopen(next.c_str(), "wb");
    if (!fp) return Write::Failed;
    Stamp stamp {};
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size() && std::fflush(fp) == 0 && file_stamp(::fileno(fp), stamp);
#ifdef _WIN32
    ok = std::fclose(fp) == 0 && ok && ::MoveFileExA(next.c_str(), _place.path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    ok = std::fclose(fp) == 0 && ok && std::rename(next.c_str(), _place.path.c_str()) == 0;
#endif
    if (ok) _stamp = stamp;
    else std::remove(next.c_str());
    return ok ? Write::Ok : Write::Failed;
}

OriginLock::State OriginLock::acquire() {
    if (held()) return State::Held;
    if (_path.empty()) return State::Failed;
#ifdef _WIN32
    const int fd = ::open(_path.c_str(), O_RDWR | O_CREAT, _S_IREAD | _S_IWRITE);
#else
    const int fd = ::open(_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
#endif
    if (fd < 0) return State::Failed;
#if defined(BRWSR_KRNL) || defined(_WIN32)
    _fd = fd;
    _since = {};
    return State::Held;
#else
    int res;
    while ((res = ::flock(fd, LOCK_EX | LOCK_NB)) != 0 && errno == EINTR) {}
    if (res == 0 || errno != EWOULDBLOCK) { // without locks on the file system nobody has it
        _fd = fd;
        _since = {};
        return State::Held;
    }
    ::close(fd);
    const auto now = std::chrono::steady_clock::now();
    if (_since == std::chrono::steady_clock::time_point{}) _since = now;
    if (now - _since < kPatience) return State::Busy;
    _since = {};
    return State::Failed;
#endif
}

void OriginLock::release() {
    if (_fd >= 0) ::close(_fd);
    _fd = -1;
}

} // namespace brwsr
