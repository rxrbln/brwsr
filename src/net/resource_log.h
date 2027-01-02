// What became of the requests of a page: times and sizes for the Resource Timing of scripts
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

// All times here are in ms of this clock; 0: the step did not happen
inline double steady_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
}

// One exchange with a server
struct FetchSteps {
    double lookup_start = 0, lookup_end = 0, connect_start = 0, secure_start = 0, connect_end = 0; // of a new connection
    double request_start = 0, response_start = 0;
    uint64_t encoded_size = 0;
    std::string protocol; // ALPN
};

enum class CacheUse : uint8_t { None, Local, Validated };

struct ResourceTiming {
    uint32_t document = 0;
    std::string initiator, url;
    double start = 0, redirect_end = 0, fetch_start = 0, end = 0;
    bool render_blocking = false;
    bool detailed = false; // the servers allow more than start and end to be seen
    CacheUse cache = CacheUse::None;
    int status = 0;
    uint64_t encoded_size = 0, decoded_size = 0;
    std::string server_timing;
    FetchSteps steps;
};

class ResourceLog {
public:
    void add(ResourceTiming t) {
#ifndef BRWSR_KRNL
        const std::lock_guard<std::mutex> lock(_mu);
#endif
        _done.push_back(std::move(t));
    }
    std::vector<ResourceTiming> take() {
#ifndef BRWSR_KRNL
        const std::lock_guard<std::mutex> lock(_mu);
#endif
        return std::exchange(_done, {});
    }

private:
#ifndef BRWSR_KRNL
    std::mutex _mu;
#endif
    std::vector<ResourceTiming> _done;
};

// Where a request is noted, for which document (its root node id, 0 = the page), and what made it
struct ResourceReport {
    std::shared_ptr<ResourceLog> log;
    uint32_t document = 0;
    std::string initiator;
    bool render_blocking = false; // nothing is shown before it is there
};

} // namespace brwsr
