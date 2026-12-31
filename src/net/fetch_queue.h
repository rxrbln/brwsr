// Asynchronous page requests (fetch, XMLHttpRequest): parallel, cancellable one by one
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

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
    HttpRequest  request;
    HttpResponse response;
};

// Requests belong to an owner (a script runtime), which sees only its own; the limits hold for all together.
// All methods are for the engine thread; only the sender runs on worker threads and must not use page state.
class FetchQueue {
public:
    using Sender = std::function<HttpResponse(const HttpRequest&, CancelToken)>;
    using Wakeup = std::function<void()>;

    // At most max_parallel requests are on the wire, max_per_host to one server; the others wait in order.
    explicit FetchQueue(Sender send, size_t max_parallel = 16, size_t max_per_host = 6);
    // Cancels everything; returns once the running sends have noticed it.
    ~FetchQueue();
    FetchQueue(const FetchQueue&) = delete;
    FetchQueue& operator=(const FetchQueue&) = delete;

    // Ids are unique among all owners.
    uint64_t start(HttpRequest req, uint64_t owner = 0);
    // No completion is delivered afterwards. let_finish: the server still gets the request (keepalive).
    void cancel(uint64_t id, bool let_finish = false);
    // Appends the owner's finished requests; waits up to wait_ms for the first one while it has requests pending.
    size_t poll(std::vector<FetchCompletion>& out, int wait_ms = 0, uint64_t owner = 0);
    bool   has_pending(uint64_t owner = 0) const;
    bool   has_ready() const; // poll() has something to deliver to some owner
    // Called on a worker thread per completion; no call is running or follows once this has returned.
    void   set_wakeup(Wakeup cb);

private:
    struct Job {
        uint64_t    id = 0;
        uint64_t    owner = 0;
        HttpRequest request;
        bool        dropped = false; // nobody waits for the response
#ifndef BRWSR_KRNL
        std::atomic<uint64_t> cancel_gen{0};
#endif
    };

    Sender _send;
    size_t _max_parallel;
    size_t _max_per_host;
    Wakeup _wakeup;
    uint64_t _next_id = 1;
    std::deque<std::shared_ptr<Job>> _queue;                  // not started yet
    std::unordered_map<uint64_t, std::shared_ptr<Job>> _jobs; // completion still to be delivered
    std::vector<FetchCompletion> _done;

    size_t take_done(std::vector<FetchCompletion>& out, uint64_t owner);
    bool   owns_job(uint64_t owner) const;
#ifndef BRWSR_KRNL
    void worker();
    std::shared_ptr<Job> take_startable();

    mutable std::mutex _mu;
    std::condition_variable _work_cv, _done_cv, _wakeup_cv;
    std::vector<std::shared_ptr<Job>> _running; // at most max_parallel
    std::vector<std::thread> _threads;
    size_t _idle = 0;
    size_t _in_wakeup = 0;
    bool _stop = false;
#endif
};

} // namespace brwsr
