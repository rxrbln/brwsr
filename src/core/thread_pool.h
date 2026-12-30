// Persistent lightweight worker thread pool (no exceptions, krnl-safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/memory_profile.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#ifndef BRWSR_KRNL
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#endif

namespace brwsr {

class ThreadPool {
public:
    ThreadPool() = default;
    ~ThreadPool() { shutdown(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    void start(size_t num_workers = 0) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_mu);
        if (!_workers.empty() || _stopping) return;
        if (num_workers == 0) {
            num_workers = active_memory_profile().worker_threads;
            if (num_workers < 2) num_workers = 2;
        }
        _workers.reserve(num_workers);
        for (size_t i = 0; i < num_workers; ++i) {
            _workers.emplace_back([this]() { worker_loop(); });
        }
#else
        (void)num_workers;
#endif
    }

    void shutdown() {
#ifndef BRWSR_KRNL
        {
            std::lock_guard<std::mutex> lk(_mu);
            if (_stopping && _workers.empty()) return;
            _stopping = true;
        }
        _cv.notify_all();
        for (auto& t : _workers) {
            if (t.joinable()) t.join();
        }
        _workers.clear();
#endif
    }

    size_t worker_count() const {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_mu);
        return _workers.size();
#else
        return 0;
#endif
    }

    void submit(std::function<void()> task) {
        if (!task) return;
#ifndef BRWSR_KRNL
        {
            std::lock_guard<std::mutex> lk(_mu);
            if (_stopping) return;
            if (_workers.empty()) {
                size_t n = active_memory_profile().worker_threads;
                if (n < 2) n = 2;
                _workers.reserve(n);
                for (size_t i = 0; i < n; ++i)
                    _workers.emplace_back([this]() { worker_loop(); });
            }
            _tasks.push_back(std::move(task));
        }
        _cv.notify_one();
#else
        task();
#endif
    }

    // Run fn(i) for i in [0, count) across workers + calling thread, waiting for completion.
    // Safe to call reentrantly from inside a worker thread (the caller always helps drain).
    void parallel_for(size_t count, const std::function<void(size_t)>& fn, size_t max_parallel = 0) {
        if (count == 0 || !fn) return;
        if (count == 1) {
            fn(0);
            return;
        }
#ifndef BRWSR_KRNL
        size_t n_workers = 0;
        {
            std::lock_guard<std::mutex> lk(_mu);
            if (!_stopping && _workers.empty()) {
                size_t n = active_memory_profile().worker_threads;
                if (n < 2) n = 2;
                _workers.reserve(n);
                for (size_t i = 0; i < n; ++i)
                    _workers.emplace_back([this]() { worker_loop(); });
            }
            n_workers = _stopping ? 0 : _workers.size();
        }
        if (n_workers == 0) {
            for (size_t i = 0; i < count; ++i) fn(i);
            return;
        }
        size_t helpers = std::min(count - 1, n_workers);
        if (max_parallel > 0 && helpers >= max_parallel)
            helpers = max_parallel - 1;

        std::atomic<size_t> next_idx{0};
        std::atomic<size_t> done_helpers{0};
        std::mutex done_mu;
        std::condition_variable done_cv;

        auto run_chunk = [&]() {
            for (;;) {
                size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) break;
                fn(idx);
            }
        };

        for (size_t h = 0; h < helpers; ++h) {
            submit([&]() {
                run_chunk();
                if (done_helpers.fetch_add(1, std::memory_order_acq_rel) + 1 == helpers) {
                    std::lock_guard<std::mutex> lk(done_mu);
                    done_cv.notify_one();
                }
            });
        }

        // Calling thread participates so parallel_for never deadlocks even if nested.
        run_chunk();

        if (helpers > 0 && done_helpers.load(std::memory_order_acquire) < helpers) {
            std::unique_lock<std::mutex> lk(done_mu);
            done_cv.wait(lk, [&]() {
                return done_helpers.load(std::memory_order_acquire) >= helpers;
            });
        }
#else
        (void)max_parallel;
        for (size_t i = 0; i < count; ++i) fn(i);
#endif
    }

private:
#ifndef BRWSR_KRNL
    void worker_loop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(_mu);
                _cv.wait(lk, [this]() { return _stopping || !_tasks.empty(); });
                if (_stopping && _tasks.empty()) return;
                task = std::move(_tasks.front());
                _tasks.pop_front();
            }
            if (task) task();
        }
    }

    mutable std::mutex      _mu;
    std::condition_variable _cv;
    std::deque<std::function<void()>> _tasks;
    std::vector<std::thread>          _workers;
    bool                              _stopping = false;
#endif
};

// Global shared worker pool (namespace-scope init safe under -fno-threadsafe-statics)
inline ThreadPool g_thread_pool;

inline ThreadPool& global_thread_pool() {
    return g_thread_pool;
}

} // namespace brwsr
