// A file with data of one origin, which other processes may read and replace at any time
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace brwsr {

// Where the data of an origin is kept. group: end of the file names that share kGroupBytes, empty for none.
struct OriginPlace {
    std::string path, group;
};

// Which file a name or a descriptor stands for, and whether it has been written since
struct FileStamp {
    uint64_t volume = 0, index = 0, size = 0, written = 0;
    bool present = false;
    bool operator==(const FileStamp&) const = default;

    static FileStamp of(int fd);
    static FileStamp at(const std::string& path);
};

// Others can replace a file that is open: -1 if it cannot be opened, else close it with close()
int open_shared(const std::string& path, bool create, bool empty = false);
bool put_in_place(const std::string& from, const std::string& to); // instead of the one that has the name

class OriginFile {
public:
    // Files of all frames of other sites below the pages of one site
    static constexpr uint64_t kGroupBytes = 100u << 20;
    // How long the lock may be in use before that is reported, and how long the end of the process waits for it
    static constexpr std::chrono::milliseconds kPatience{1000};

    enum class Read { Ok, None, Unreadable };
    enum class Write {
        Ok,
        Changed, // somebody else wrote since read(): nothing is written, read again
        Busy,    // somebody else has the lock: try again later
        Full,    // the group would have more than kGroupBytes
        Failed,
    };

    explicit OriginFile(OriginPlace place = {}) : _place(std::move(place)) {}

    explicit operator bool() const { return !_place.path.empty(); }
    int64_t size() const; // as it is now, -1 if there is none
    bool changed() const; // since the last read() or replace()
    Read read(std::string& out);
    void damaged(); // what read() returned makes no sense: a copy is kept when the file is replaced
    // Never waits. last: the process ends and the data would be lost, so write even without the lock, as on a file
    // system that has none; another process can then write between the check and the write.
    Write replace(std::string_view bytes, bool last = false);
    uint64_t group_bytes() const; // of the other files of the group
    bool has_group() const { return !_place.group.empty(); }
    bool set_aside() const;       // keeps the file under another name; it can still be there under its own one

private:
    OriginPlace _place;
    FileStamp _stamp;
    bool _damaged = false, _reported = false;
    std::chrono::steady_clock::time_point _busy_since{};
};

// Held for as long as a writing transaction lasts, in a file next to the data
class OriginLock {
public:
    static constexpr std::chrono::milliseconds kPatience{5000}; // for the transaction of another process
    enum class State { Held, Busy, Failed };

    explicit OriginLock(const OriginPlace& place) : _path(place.path.empty() ? std::string() : place.path + ".lock") {}
    ~OriginLock() { release(); }
    OriginLock(const OriginLock&) = delete;
    OriginLock& operator=(const OriginLock&) = delete;

    State acquire(); // never waits. Busy: try again soon. Failed: kPatience is over, or there can be no lock.
    void release();
    bool held() const { return _fd >= 0; }

private:
    std::string _path;
    int _fd = -1;
    std::chrono::steady_clock::time_point _since{};
};

} // namespace brwsr
