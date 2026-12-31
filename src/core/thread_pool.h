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
#include <memory>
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
    explicit ThreadPool(bool io_bound = false)
#ifndef BRWSR_KRNL
        : _io_bound(io_bound)
#endif
    {
#ifdef BRWSR_KRNL
        (void)io_bound;
#endif
    }
    ~ThreadPool() { shutdown(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    void start(size_t num_workers = 0) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_mu);
        if (!_workers.empty() || _stopping) return;
        start_locked(num_workers);
#else
        (void)num_workers;
#endif
    }

    void shutdown() {
#ifndef BRWSR_KRNL
        std::vector<std::thread> to_join;
        {
            std::lock_guard<std::mutex> lk(_mu);
            if (_stopping && _workers.empty()) return;
            _stopping = true;
            to_join.swap(_workers);
        }
        _cv.notify_all();
        for (auto& t : to_join) {
            if (t.joinable()) t.join();
        }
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
            if (_workers.empty()) start_locked(0);
            _tasks.push_back(std::move(task));
        }
        _cv.notify_one();
#else
        task();
#endif
    }

    // Run fn(i) for i in [0, count) across workers + calling thread, waiting for completion.
    // Safe to call reentrantly from inside a worker thread: the caller always helps drain and
    // returns as soon as all `count` items complete without waiting for queued idle helper lambdas.
    void parallel_for(size_t count, const std::function<void(size_t)>& fn, size_t max_parallel = 0) {
        if (count == 0 || !fn) return;
        if (count == 1 || max_parallel == 1) {
            for (size_t i = 0; i < count; ++i) fn(i);
            return;
        }
#ifndef BRWSR_KRNL
        auto state = std::make_shared<ParallelState>();
        state->fn = &fn;
        state->count = count;

        size_t helpers = 0;
        {
            std::lock_guard<std::mutex> lk(_mu);
            if (!_stopping && _workers.empty()) start_locked(0);
            const size_t n_workers = _stopping ? 0 : _workers.size();
            if (n_workers > 0) {
                helpers = std::min(count - 1, n_workers);
                if (max_parallel > 0 && helpers >= max_parallel)
                    helpers = max_parallel - 1;
                for (size_t h = 0; h < helpers; ++h) {
                    _tasks.push_back([state]() { run_parallel_state(*state); });
                }
            }
        }
        if (helpers == 0) {
            for (size_t i = 0; i < count; ++i) fn(i);
            return;
        }

        _cv.notify_all();

        // Calling thread participates so parallel_for never deadlocks even if nested or pool is busy.
        run_parallel_state(*state);

        if (state->completed_items.load(std::memory_order_acquire) < count) {
            std::unique_lock<std::mutex> lk(state->done_mu);
            state->done_cv.wait(lk, [&]() {
                return state->completed_items.load(std::memory_order_acquire) >= count;
            });
        }
#else
        (void)max_parallel;
        for (size_t i = 0; i < count; ++i) fn(i);
#endif
    }

private:
#ifndef BRWSR_KRNL
    struct ParallelState {
        std::atomic<size_t> next_idx{0};
        std::atomic<size_t> completed_items{0};
        std::mutex done_mu;
        std::condition_variable done_cv;
        const std::function<void(size_t)>* fn = nullptr;
        size_t count = 0;
    };

    static void run_parallel_state(ParallelState& st) {
        const size_t total = st.count;
        for (;;) {
            if (st.next_idx.load(std::memory_order_relaxed) >= total) break;
            const size_t idx = st.next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= total) break;
            (*st.fn)(idx);
            if (st.completed_items.fetch_add(1, std::memory_order_acq_rel) + 1 == total) {
                std::lock_guard<std::mutex> lk(st.done_mu);
                st.done_cv.notify_one();
                break;
            }
        }
    }

    size_t default_worker_count() const {
        const MemoryProfile prof = active_memory_profile();
        if (_io_bound) {
            if (prof.tier == DeviceTier::WatchULV) return 4u;
            if (prof.tier == DeviceTier::Mobile) return 8u;
            return std::clamp<size_t>(static_cast<size_t>(prof.worker_threads) * 2u, 8u, 12u);
        }
        size_t n = prof.worker_threads;
        if (n < 2) n = 2;
        return n;
    }

    void start_locked(size_t num_workers) {
        if (num_workers == 0) num_workers = default_worker_count();
        _workers.reserve(num_workers);
        for (size_t i = 0; i < num_workers; ++i) {
            _workers.emplace_back([this]() { worker_loop(); });
        }
    }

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
    bool                              _io_bound = false;
#endif
};

// Global shared worker pools (namespace-scope init safe under -fno-threadsafe-statics)
// CPU compute pool (raster, decode, layout) vs I/O pool (blocking network/download waits).
inline ThreadPool g_thread_pool(false);
inline ThreadPool g_io_pool(true);

inline ThreadPool& global_thread_pool() {
    return g_thread_pool;
}

inline ThreadPool& global_io_pool() {
    return g_io_pool;
}

} // namespace brwsr
