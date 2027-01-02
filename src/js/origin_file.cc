// A file with data of one origin, which other processes may read and replace at any time
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/origin_file.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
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

#ifdef _WIN32
// The CRT reports different device numbers for stat and fstat and no useful inode.
FileStamp stamp_of(HANDLE h) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(h, &info)) return {};
    return {info.dwVolumeSerialNumber, (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow, (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow,
            (uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime, true};
}
constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
#else
FileStamp stamp_of(const struct stat& st) {
#ifdef __APPLE__
    const timespec& t = st.st_mtimespec;
#else
    const timespec& t = st.st_mtim;
#endif
    return {static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino), static_cast<uint64_t>(st.st_size),
            static_cast<uint64_t>(t.tv_sec) * 1000000000u + static_cast<uint64_t>(t.tv_nsec), true};
}
#endif

} // namespace

int64_t OriginFile::size() const {
    struct stat now {};
    return *this && ::stat(_place.path.c_str(), &now) == 0 ? static_cast<int64_t>(now.st_size) : -1;
}

FileStamp FileStamp::of(int fd) {
#ifdef _WIN32
    return stamp_of(reinterpret_cast<HANDLE>(::_get_osfhandle(fd)));
#else
    struct stat st {};
    return ::fstat(fd, &st) == 0 ? stamp_of(st) : FileStamp();
#endif
}

FileStamp FileStamp::at(const std::string& path) {
#ifdef _WIN32
    // Metadata-only open with full sharing avoids interfering with concurrent replacements.
    const HANDLE h = ::CreateFileA(path.c_str(), 0, kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return {};
        return {0, 0, 0, 0, true}; // like no file that was read
    }
    const FileStamp stamp = stamp_of(h);
    ::CloseHandle(h);
    return stamp;
#else
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 ? stamp_of(st) : FileStamp();
#endif
}

int open_shared(const std::string& path, bool create, bool empty) {
#ifdef _WIN32
    const HANDLE h = ::CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr, empty ? CREATE_ALWAYS : create ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        errno = err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
        return -1;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDWR | _O_BINARY);
    if (fd < 0) ::CloseHandle(h);
    return fd;
#else
    return ::open(path.c_str(), O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0) | (empty ? O_TRUNC : 0), 0644);
#endif
}

bool put_in_place(const std::string& from, const std::string& to) {
#ifdef _WIN32
    return ::MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

bool OriginFile::changed() const { return FileStamp::at(_place.path) != _stamp; }

OriginFile::Read OriginFile::read(std::string& out) {
    out.clear();
    _stamp = {};
    _damaged = false;
    FILE* fp = std::fopen(_place.path.c_str(), "rb");
    if (!fp) return errno == ENOENT ? Read::None : Read::Unreadable;
    const FileStamp stamp = FileStamp::of(::fileno(fp));
    bool ok = stamp.present;
    if (ok) out.reserve(static_cast<size_t>(stamp.size));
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
    if (!_place.group.empty() && bytes.size() > _stamp.size && group_bytes() + bytes.size() > kGroupBytes) return Write::Full;
    if (_damaged && !set_aside()) return Write::Failed;
    _damaged = false;
    // The old file stays until the new one is complete. Without the lock another process may be using the usual name.
    const std::string next = _place.path + ".new" + (lock.held() ? "" : "-" + std::to_string(::getpid()));
    FILE* fp = std::fopen(next.c_str(), "wb");
    if (!fp) return Write::Failed;
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size() && std::fflush(fp) == 0;
    const FileStamp stamp = FileStamp::of(::fileno(fp));
    ok = std::fclose(fp) == 0 && ok && stamp.present && put_in_place(next, _place.path);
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
