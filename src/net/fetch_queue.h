// Asynchronous page requests (fetch, XMLHttpRequest): parallel, cancellable one by one
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "net/fetch_part.h"
#include "net/http.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#ifndef BRWSR_KRNL
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

namespace brwsr {

struct FetchCompletion {
    uint64_t     id = 0;
    uint64_t     owner = 0;
    std::shared_ptr<const HttpRequest> request;
    HttpResponse response; // the body holds the data of this part
    FetchPart    part = FetchPart::Whole;
};

// Requests belong to an owner (a script runtime), which sees only its own; the limits hold for all together.
// All methods are for the engine thread; only the sender runs on worker threads and must not use page state.
class FetchQueue {
public:
    // The sink is there for requests in parts; the sender may also return a whole response then.
    using Sender = std::function<HttpResponse(const HttpRequest&, CancelToken, const HttpBodySink*)>;
    using Wakeup = std::function<void()>;
    using Shared = std::function<bool(const Url&)>; // requests to this server share a connection; also asked on worker threads

    static constexpr size_t kMaxPerShared = 100;      // requests to one server that share connections
    static constexpr size_t kMaxWaiting = 512u << 10; // the server waits when the owner leaves so much untaken

    // At most max_parallel requests are on the wire, max_per_host to one server; the others wait in order.
    explicit FetchQueue(Sender send, size_t max_parallel = 256, size_t max_per_host = 6, Shared shared = {});
    // Cancels everything; returns once the running sends have noticed it.
    ~FetchQueue();
    FetchQueue(const FetchQueue&) = delete;
    FetchQueue& operator=(const FetchQueue&) = delete;

    // Ids are unique among all owners.
    uint64_t start(HttpRequest req, uint64_t owner = 0, bool in_parts = false);
    void want(uint64_t id, FetchWant what);
    // No completion is delivered afterwards. let_finish: the server still gets the request (keepalive).
    void cancel(uint64_t id, bool let_finish = false);
    // Appends what there is for the owner, at most one part of each request; waits up to wait_ms for the first one while
    // it has requests pending.
    size_t poll(std::vector<FetchCompletion>& out, int wait_ms = 0, uint64_t owner = 0);
    bool   has_pending(uint64_t owner = 0) const;
    bool   has_ready() const; // poll() has something to deliver to some owner
    // Called on a worker thread when there is something new; no call is running or follows once this has returned.
    void   set_wakeup(Wakeup cb);

private:
    struct Job {
        uint64_t     id = 0;
        uint64_t     owner = 0;
        std::shared_ptr<const HttpRequest> request;
        HttpResponse response; // the body holds what was not delivered yet
        bool         in_parts = false, has_head = false, told_head = false, ended = false;
        bool         dropped = false; // nobody waits for the response
        bool         held = false;    // the head waits for what comes with it, until on_idle()
        FetchWant    want = FetchWant::None;
        uint64_t     ready = 0; // the order in which the requests have something to deliver, 0 = nothing
#ifndef BRWSR_KRNL
        std::atomic<uint64_t> cancel_gen{0};
#endif
    };

    Sender _send;
    size_t _max_parallel;
    size_t _max_per_host;
    Shared _shared;
    Wakeup _wakeup;
    uint64_t _next_id = 1, _next_ready = 1;
    std::deque<std::shared_ptr<Job>> _queue;                  // not started yet
    std::unordered_map<uint64_t, std::shared_ptr<Job>> _jobs; // the last completion is still to be delivered

    size_t take_ready(std::vector<FetchCompletion>& out, uint64_t owner);
    bool   note_ready(Job& job);
    bool   owns_job(uint64_t owner, bool ready = false) const;
#ifndef BRWSR_KRNL
    void worker();
    void schedule();
    std::shared_ptr<Job> take_startable();
    void wake(std::unique_lock<std::mutex>& lk);
    HttpResponse send_in_parts(const std::shared_ptr<Job>& job, const CancelToken& token);

    mutable std::mutex _mu;
    std::condition_variable _work_cv, _ready_cv, _taken_cv, _wakeup_cv;
    std::vector<std::shared_ptr<Job>> _running; // at most max_parallel
    std::deque<std::shared_ptr<Job>> _assigned; // those of _running that no thread has yet
    std::vector<std::thread> _threads;
    size_t _idle = 0;
    size_t _in_wakeup = 0;
    bool _stop = false;
#endif
};

} // namespace brwsr
