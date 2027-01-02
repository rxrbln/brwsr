// A file with data of one origin, which other processes may read and replace at any time
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <sys/stat.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace brwsr {

// Where the data of an origin is kept. group: end of the file names that share kGroupBytes, empty for none.
struct OriginPlace {
    std::string path, group;
};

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

private:
    OriginPlace _place;
#ifdef _WIN32
    struct Stamp {
        uint64_t index, written, st_size;
        uint32_t volume;
        bool present;
        bool operator==(const Stamp&) const = default;
    };
#else
    using Stamp = struct stat;
#endif
    static bool file_stamp(int fd, Stamp& stamp);
    Stamp _stamp {};
    bool _damaged = false, _reported = false;
    std::chrono::steady_clock::time_point _busy_since{};

    bool set_aside() const;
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
