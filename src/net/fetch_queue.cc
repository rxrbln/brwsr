// Asynchronous page requests (fetch, XMLHttpRequest): parallel, cancellable one by one
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/fetch_queue.h"

#include <algorithm>
#include <chrono>

namespace brwsr {

FetchQueue::FetchQueue(Sender send, size_t max_parallel, size_t max_per_host)
    : _send(std::move(send)), _max_parallel(std::max<size_t>(1, max_parallel)),
      _max_per_host(std::max<size_t>(1, max_per_host)) {}

size_t FetchQueue::take_done(std::vector<FetchCompletion>& out, uint64_t owner) {
    std::vector<FetchCompletion> others;
    const size_t before = out.size();
    for (auto& c : _done) {
        if (c.owner == owner) _jobs.erase(c.id);
        (c.owner == owner ? out : others).push_back(std::move(c));
    }
    _done = std::move(others);
    return out.size() - before;
}

bool FetchQueue::owns_job(uint64_t owner) const {
    return std::any_of(_jobs.begin(), _jobs.end(), [&](const auto& kv) { return kv.second->owner == owner; });
}

#ifndef BRWSR_KRNL

FetchQueue::~FetchQueue() {
    {
        std::lock_guard<std::mutex> lk(_mu);
        _stop = true;
        _queue.clear();
        for (auto& job : _running) job->cancel_gen.fetch_add(1, std::memory_order_release);
    }
    _work_cv.notify_all();
    for (auto& t : _threads) t.join();
}

uint64_t FetchQueue::start(HttpRequest req, uint64_t owner) {
    auto job = std::make_shared<Job>();
    job->owner = owner;
    job->request = std::move(req);
    std::lock_guard<std::mutex> lk(_mu);
    job->id = _next_id++;
    _jobs.emplace(job->id, job);
    _queue.push_back(job);
    if (_idle < _queue.size() && _threads.size() < _max_parallel) _threads.emplace_back([this] { worker(); });
    _work_cv.notify_one();
    return job->id;
}

void FetchQueue::cancel(uint64_t id, bool let_finish) {
    std::lock_guard<std::mutex> lk(_mu);
    auto it = _jobs.find(id);
    if (it == _jobs.end()) return;
    it->second->dropped = true;
    if (!let_finish) {
        it->second->cancel_gen.fetch_add(1, std::memory_order_release);
        _queue.erase(std::remove(_queue.begin(), _queue.end(), it->second), _queue.end());
    }
    _jobs.erase(it);
    _done.erase(std::remove_if(_done.begin(), _done.end(), [&](const FetchCompletion& c) { return c.id == id; }), _done.end());
}

size_t FetchQueue::poll(std::vector<FetchCompletion>& out, int wait_ms, uint64_t owner) {
    std::unique_lock<std::mutex> lk(_mu);
    if (wait_ms > 0 && owns_job(owner))
        _done_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] {
            return std::any_of(_done.begin(), _done.end(), [&](const FetchCompletion& c) { return c.owner == owner; });
        });
    return take_done(out, owner);
}

bool FetchQueue::has_pending(uint64_t owner) const {
    std::lock_guard<std::mutex> lk(_mu);
    return owns_job(owner);
}

bool FetchQueue::has_ready() const {
    std::lock_guard<std::mutex> lk(_mu);
    return !_done.empty();
}

void FetchQueue::set_wakeup(Wakeup cb) {
    std::unique_lock<std::mutex> lk(_mu);
    _wakeup = std::move(cb);
    _wakeup_cv.wait(lk, [&] { return _in_wakeup == 0; });
}

// The first waiting request whose server has a free slot; needs _mu
std::shared_ptr<FetchQueue::Job> FetchQueue::take_startable() {
    for (auto it = _queue.begin(); it != _queue.end(); ++it) {
        const Url& u = (*it)->request.url;
        const auto same = std::count_if(_running.begin(), _running.end(), [&](const auto& r) {
            return r->request.url.host == u.host && r->request.url.port == u.port;
        });
        if (static_cast<size_t>(same) >= _max_per_host) continue;
        auto job = std::move(*it);
        _queue.erase(it);
        return job;
    }
    return nullptr;
}

void FetchQueue::worker() {
    std::unique_lock<std::mutex> lk(_mu);
    for (;;) {
        std::shared_ptr<Job> job;
        ++_idle;
        _work_cv.wait(lk, [&] { return _stop || (job = take_startable()); });
        --_idle;
        if (_stop) return;
        _running.push_back(job);
        const CancelToken token = CancelToken::from(job->cancel_gen);
        lk.unlock();
        HttpResponse res = _send(job->request, token);
        lk.lock();
        _running.erase(std::remove(_running.begin(), _running.end(), job), _running.end());
        if (job->dropped || _stop) continue;
        _done.push_back({job->id, job->owner, std::move(job->request), std::move(res)});
        _done_cv.notify_all();
        // Called unlocked: the callback may take locks of the host
        if (Wakeup cb = _wakeup) {
            ++_in_wakeup;
            lk.unlock();
            cb();
            lk.lock();
            if (--_in_wakeup == 0) _wakeup_cv.notify_all();
        }
    }
}

#else

FetchQueue::~FetchQueue() = default;

uint64_t FetchQueue::start(HttpRequest req, uint64_t owner) {
    auto job = std::make_shared<Job>();
    job->owner = owner;
    job->id = _next_id++;
    job->request = std::move(req);
    _jobs.emplace(job->id, job);
    HttpResponse res = _send(job->request, {});
    _done.push_back({job->id, job->owner, std::move(job->request), std::move(res)});
    return job->id;
}

void FetchQueue::cancel(uint64_t id, bool) {
    _jobs.erase(id);
    _done.erase(std::remove_if(_done.begin(), _done.end(), [&](const FetchCompletion& c) { return c.id == id; }), _done.end());
}

size_t FetchQueue::poll(std::vector<FetchCompletion>& out, int, uint64_t owner) { return take_done(out, owner); }
bool FetchQueue::has_pending(uint64_t owner) const { return owns_job(owner); }
bool FetchQueue::has_ready() const { return !_done.empty(); }
void FetchQueue::set_wakeup(Wakeup cb) { _wakeup = std::move(cb); }

#endif

} // namespace brwsr
