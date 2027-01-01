// Asynchronous page requests (fetch, XMLHttpRequest): parallel, cancellable one by one
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/fetch_queue.h"
#include "core/bytes.h"

#include <algorithm>
#include <chrono>

namespace brwsr {

FetchQueue::FetchQueue(Sender send, size_t max_parallel, size_t max_per_host, Shared shared)
    : _send(std::move(send)), _max_parallel(std::max<size_t>(1, max_parallel)),
      _max_per_host(std::max<size_t>(1, max_per_host)), _shared(std::move(shared)) {}

// Whether poll() has something of this request now
bool FetchQueue::note_ready(Job& job) {
    const bool taken = job.want == FetchWant::Next || job.want == FetchWant::Each;
    const bool ready = job.ended || (job.held ? false : job.told_head ? taken && !job.response.body.empty() : job.has_head);
    if (!ready) job.ready = 0;
    else if (job.ready == 0) job.ready = _next_ready++;
    return ready;
}

size_t FetchQueue::take_ready(std::vector<FetchCompletion>& out, uint64_t owner) {
    std::vector<std::shared_ptr<Job>> ready;
    for (const auto& kv : _jobs)
        if (kv.second->owner == owner && kv.second->ready) ready.push_back(kv.second);
    std::sort(ready.begin(), ready.end(), [](const auto& a, const auto& b) { return a->ready < b->ready; });
    for (const auto& job : ready) {
        FetchCompletion c{job->id, job->owner, job->request, {}, FetchPart::Whole};
        const bool broken = job->ended && job->has_head && !job->response.error.empty(); // what came is delivered first
        if (job->ended && !(broken && (!job->told_head || (job->want != FetchWant::Rest && !job->response.body.empty())))) {
            c.part = job->told_head ? FetchPart::End : FetchPart::Whole;
            c.response = std::move(job->response);
            _jobs.erase(job->id);
        } else if (!job->told_head) {
            c.part = FetchPart::Head;
            HttpResponse rest;
            rest.body = std::exchange(job->response.body, {});
            rest.error = std::exchange(job->response.error, {});
            rest.timing = std::exchange(job->response.timing, {});
            c.response = std::exchange(job->response, std::move(rest));
            job->told_head = true;
        } else {
            c.part = FetchPart::Data;
            c.response.body = std::exchange(job->response.body, {});
            if (job->want == FetchWant::Next) job->want = FetchWant::None;
        }
        job->ready = 0;
        note_ready(*job); // the script gets the head of an answer that broke off as well
        out.push_back(std::move(c));
    }
    return ready.size();
}

bool FetchQueue::owns_job(uint64_t owner, bool ready) const {
    return std::any_of(_jobs.begin(), _jobs.end(), [&](const auto& kv) { return kv.second->owner == owner && (!ready || kv.second->ready); });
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
    _taken_cv.notify_all();
    for (auto& t : _threads) t.join();
}

uint64_t FetchQueue::start(HttpRequest req, uint64_t owner, bool in_parts) {
    auto job = std::make_shared<Job>();
    job->owner = owner;
    job->request = std::make_shared<const HttpRequest>(std::move(req));
    job->in_parts = in_parts;
    std::lock_guard<std::mutex> lk(_mu);
    job->id = _next_id++;
    _jobs.emplace(job->id, job);
    _queue.push_back(job);
    schedule();
    return job->id;
}

void FetchQueue::want(uint64_t id, FetchWant what) {
    std::unique_lock<std::mutex> lk(_mu);
    const auto it = _jobs.find(id);
    if (it == _jobs.end()) return;
    Job& job = *it->second;
    const bool known = job.ready != 0;
    job.want = what;
    _taken_cv.notify_all();
    if (note_ready(job) && !known) wake(lk); // what is here already: no thread will tell of it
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
    _taken_cv.notify_all();
}

size_t FetchQueue::poll(std::vector<FetchCompletion>& out, int wait_ms, uint64_t owner) {
    std::unique_lock<std::mutex> lk(_mu);
    if (wait_ms > 0 && owns_job(owner))
        _ready_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] { return owns_job(owner, true); });
    const size_t n = take_ready(out, owner);
    if (n == 0) return 0;
    _taken_cv.notify_all();
    if (owns_job(owner, true)) wake(lk); // more of an answer that broke off
    return n;
}

bool FetchQueue::has_pending(uint64_t owner) const {
    std::lock_guard<std::mutex> lk(_mu);
    return owns_job(owner);
}

bool FetchQueue::has_ready() const {
    std::lock_guard<std::mutex> lk(_mu);
    return std::any_of(_jobs.begin(), _jobs.end(), [](const auto& kv) { return kv.second->ready != 0; });
}

void FetchQueue::set_wakeup(Wakeup cb) {
    std::unique_lock<std::mutex> lk(_mu);
    _wakeup = std::move(cb);
    _wakeup_cv.wait(lk, [&] { return _in_wakeup == 0; });
}

// The callback runs unlocked: it may take locks of the host
void FetchQueue::wake(std::unique_lock<std::mutex>& lk) {
    _ready_cv.notify_all();
    const Wakeup cb = _wakeup;
    if (!cb) return;
    ++_in_wakeup;
    lk.unlock();
    cb();
    lk.lock();
    if (--_in_wakeup == 0) _wakeup_cv.notify_all();
}

// The first waiting request whose server has a free slot; needs _mu
std::shared_ptr<FetchQueue::Job> FetchQueue::take_startable() {
    if (_running.size() >= _max_parallel) return nullptr;
    for (auto it = _queue.begin(); it != _queue.end(); ++it) {
        const Url& u = (*it)->request->url;
        const auto same = static_cast<size_t>(std::count_if(_running.begin(), _running.end(), [&](const auto& r) {
            return r->request->url.host == u.host && r->request->url.port == u.port;
        }));
        if (same >= _max_per_host && (same >= kMaxPerShared || !_shared || !_shared(u))) continue;
        auto job = std::move(*it);
        _queue.erase(it);
        return job;
    }
    return nullptr;
}

// Gives the requests that may start to threads; needs _mu
void FetchQueue::schedule() {
    while (!_stop) {
        auto job = take_startable();
        if (!job) return;
        _running.push_back(job);
        _assigned.push_back(std::move(job));
        if (_assigned.size() > _idle && _threads.size() < _max_parallel) _threads.emplace_back([this] { worker(); });
        else _work_cv.notify_one();
    }
}

HttpResponse FetchQueue::send_in_parts(const std::shared_ptr<Job>& job, const CancelToken& token) {
    const auto gone = [&] { return job->dropped || _stop; };
    const size_t limit = max_buffered_body_bytes();
    HttpBodySink sink;
    const auto show = [&](std::unique_lock<std::mutex>& lk) {
        job->held = false;
        if (note_ready(*job)) wake(lk);
    };
    sink.on_head = [&](HttpResponse&& head) {
        std::unique_lock<std::mutex> lk(_mu);
        if (gone()) return false;
        job->response = std::move(head);
        job->has_head = true;
        schedule(); // now it is known whether the server takes more at once
        if (job->response.tells_idle) job->held = true;
        else show(lk);
        return true;
    };
    sink.on_data = [&](const uint8_t* p, size_t n) {
        std::unique_lock<std::mutex> lk(_mu);
        auto& body = job->response.body;
        if (job->held && body.size() >= kMaxWaiting) show(lk);
        _taken_cv.wait(lk, [&] { return gone() || job->want == FetchWant::Rest || body.size() < kMaxWaiting; });
        if (gone() || n > limit - std::min(limit, body.size())) return false;
        append_bytes(body, p, n);
        const bool known = job->ready != 0;
        if (note_ready(*job) && !known) wake(lk);
        return true;
    };
    sink.on_idle = [&] {
        std::unique_lock<std::mutex> lk(_mu);
        if (job->held && !gone()) show(lk);
    };
    return _send(*job->request, token, &sink);
}

void FetchQueue::worker() {
    std::unique_lock<std::mutex> lk(_mu);
    ++_idle;
    for (;;) {
        _work_cv.wait(lk, [&] { return _stop || !_assigned.empty(); });
        --_idle;
        if (_stop) return;
        const std::shared_ptr<Job> job = std::move(_assigned.front());
        _assigned.pop_front();
        const CancelToken token = CancelToken::from(job->cancel_gen);
        lk.unlock();
        HttpResponse res = job->in_parts ? send_in_parts(job, token) : _send(*job->request, token, nullptr);
        lk.lock();
        if (!job->dropped && !_stop) {
            if (!job->has_head) job->response = std::move(res);
            else job->response.error = std::move(res.error), job->response.timing = std::move(res.timing);
            job->ended = true;
            if (note_ready(*job)) wake(lk);
        }
        _running.erase(std::remove(_running.begin(), _running.end(), job), _running.end());
        ++_idle;
        schedule();
    }
}

#else

FetchQueue::~FetchQueue() = default;

uint64_t FetchQueue::start(HttpRequest req, uint64_t owner, bool) {
    auto job = std::make_shared<Job>();
    job->owner = owner;
    job->id = _next_id++;
    job->request = std::make_shared<const HttpRequest>(std::move(req));
    job->response = _send(*job->request, {}, nullptr);
    job->ended = true;
    note_ready(*job);
    _jobs.emplace(job->id, job);
    return job->id;
}

void FetchQueue::want(uint64_t, FetchWant) {}
void FetchQueue::cancel(uint64_t id, bool) { _jobs.erase(id); }
size_t FetchQueue::poll(std::vector<FetchCompletion>& out, int, uint64_t owner) { return take_ready(out, owner); }
bool FetchQueue::has_pending(uint64_t owner) const { return owns_job(owner); }
bool FetchQueue::has_ready() const { return !_jobs.empty(); }
void FetchQueue::set_wakeup(Wakeup cb) { _wakeup = std::move(cb); }

#endif

} // namespace brwsr
