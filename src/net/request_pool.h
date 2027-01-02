// Requests on threads of their own, with a limit for each server: one that keeps silent holds up only its own
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"

#include <algorithm>
#include <compare>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

inline constexpr size_t kMaxRequests = 256;        // on the wire at once
inline constexpr size_t kMaxPerServer = 6;
inline constexpr size_t kMaxPerSharedServer = 100; // requests to one server that share connections

template <class Job>
class RequestPool {
public:
    using Run = std::function<void(Job&)>;
    using Shared = std::function<bool(const Url&)>; // whether requests to this server share a connection; asked on any thread

    explicit RequestPool(Run run, Shared shared = {}, size_t max_parallel = kMaxRequests, size_t max_per_server = kMaxPerServer)
        : _run(std::move(run)), _shared(std::move(shared)), _max_parallel(std::max<size_t>(1, max_parallel)),
          _max_per_server(std::max<size_t>(1, max_per_server)) {}
    ~RequestPool() { stop(); }
    RequestPool(const RequestPool&) = delete;
    RequestPool& operator=(const RequestPool&) = delete;

    // They start in order, those that are not urgent after all others. So many of those that come `later` may go first.
    // False once it was stopped.
    bool add(const Url& url, Job job, bool urgent = true, uint64_t later = 0) {
        const std::lock_guard<std::mutex> lk(_mu);
        if (_stop) return false;
        Server& server = _servers[url.host + ':' + std::to_string(url.effective_port())];
        if (!server.url.valid) server.url = url;
        server.waiting.emplace(Place{!urgent, _next + later, _next}, std::move(job));
        ++_next;
        schedule();
        return true;
    }
    // Asks for each job that has not started whether it is dropped
    template <class F>
    void drop_if(F&& drop) {
        const std::lock_guard<std::mutex> lk(_mu);
        for (auto it = _servers.begin(); it != _servers.end();) {
            std::erase_if(it->second.waiting, [&](auto& w) { return drop(w.second); });
            it = it->second.waiting.empty() && it->second.running == 0 ? _servers.erase(it) : std::next(it);
        }
    }
    // A server may take more at once now
    void look_again() {
        const std::lock_guard<std::mutex> lk(_mu);
        schedule();
    }
    // No job starts any more; returns once those that run have ended
    void stop() {
        {
            const std::lock_guard<std::mutex> lk(_mu);
            _stop = true;
        }
        _cv.notify_all();
        for (std::thread& t : _threads) t.join();
        _threads.clear();
    }

private:
    struct Place {
        bool idle = false;
        uint64_t turn = 0, number = 0;
        auto operator<=>(const Place&) const = default;
    };
    struct Server {
        Url url;
        std::map<Place, Job> waiting;
        size_t running = 0;
    };
    using Servers = std::unordered_map<std::string, Server>;
    struct Assigned {
        typename Servers::value_type* server; // stays, as one of its jobs runs
        Job job;
    };

    // The server of the first job that may start; needs _mu
    typename Servers::value_type* next_server() {
        typename Servers::value_type* best = nullptr;
        for (auto& entry : _servers) {
            Server& s = entry.second;
            if (s.waiting.empty() || (best && best->second.waiting.begin()->first < s.waiting.begin()->first)) continue;
            if (s.running >= _max_per_server && (s.running >= kMaxPerSharedServer || !_shared || !_shared(s.url))) continue;
            best = &entry;
        }
        return best;
    }

    // Gives the jobs that may start to threads; needs _mu
    void schedule() {
        while (!_stop && _running < _max_parallel) {
            auto* const server = next_server();
            if (!server) return;
            auto& waiting = server->second.waiting;
            _assigned.push_back({server, std::move(waiting.begin()->second)});
            waiting.erase(waiting.begin());
            ++server->second.running;
            ++_running;
            if (_assigned.size() > _idle && _threads.size() < _max_parallel) _threads.emplace_back([this] { work(); });
            else _cv.notify_one();
        }
    }

    void work() {
        std::unique_lock<std::mutex> lk(_mu);
        ++_idle;
        for (;;) {
            _cv.wait(lk, [&] { return _stop || !_assigned.empty(); });
            --_idle;
            if (_stop) return;
            auto* const server = _assigned.front().server;
            {
                Job job = std::move(_assigned.front().job);
                _assigned.pop_front();
                lk.unlock();
                _run(job);
            }
            lk.lock();
            --_running;
            if (--server->second.running == 0 && server->second.waiting.empty()) _servers.erase(_servers.find(server->first));
            ++_idle;
            schedule();
        }
    }

    const Run _run;
    const Shared _shared;
    const size_t _max_parallel, _max_per_server;
    std::mutex _mu;
    std::condition_variable _cv;
    Servers _servers;
    std::deque<Assigned> _assigned;
    std::vector<std::thread> _threads;
    uint64_t _next = 0;
    size_t _running = 0; // with those assigned
    size_t _idle = 0;
    bool _stop = false;
};

} // namespace brwsr
