// Tests for the asynchronous request queue behind fetch and XMLHttpRequest
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/fetch_queue.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_fetch_queue_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

HttpRequest request(const std::string& host, const std::string& path = "/") {
    HttpRequest r;
    r.url.scheme = "http";
    r.url.host = host;
    r.url.path = path;
    r.url.valid = true;
    return r;
}

// A server under control of the test: requests stay on the wire until release() or cancel
struct Server {
    std::mutex mu;
    std::map<std::string, int> running, peak, cancelled;
    int total = 0, total_peak = 0;
    std::atomic<bool> open{false};
    std::atomic<int> sent{0};

    HttpResponse send(const HttpRequest& r, CancelToken cancel) {
        {
            std::lock_guard<std::mutex> lk(mu);
            peak[r.url.host] = std::max(peak[r.url.host], ++running[r.url.host]);
            total_peak = std::max(total_peak, ++total);
            ++sent;
        }
        while (!(open || r.url.host == "fast") && !cancel.is_cancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        HttpResponse res;
        std::lock_guard<std::mutex> lk(mu);
        --running[r.url.host];
        --total;
        if (cancel.is_cancelled()) ++cancelled[r.url.host], res.error = "cancelled";
        else res.status = 200, res.body.assign(r.url.path.begin(), r.url.path.end());
        return res;
    }
    FetchQueue::Sender sender() {
        return [this](const HttpRequest& r, CancelToken c) { return send(r, c); };
    }
};

template <typename F> bool eventually(F f) {
    for (int i = 0; i < 10000; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

size_t drain(FetchQueue& q, std::vector<FetchCompletion>& out) {
    while (q.has_pending() && q.poll(out, 10000)) {}
    return out.size();
}

} // namespace

void run_fetch_queue_tests() {
    {
        // Limits hold, a slow host does not block another one, nothing is refused or lost
        Server srv;
        FetchQueue q(srv.sender(), 8, 3);
        std::vector<uint64_t> ids;
        for (int i = 0; i < 100; ++i) ids.push_back(q.start(request("slow", "/" + std::to_string(i))));
        const uint64_t fast = q.start(request("fast"));
        std::vector<FetchCompletion> out;
        CHECK(q.poll(out, 10000) == 1 && out[0].id == fast && out[0].response.status == 200 && out[0].request.url.host == "fast");
        CHECK(q.has_pending());
        for (int i = 0; i < 100; ++i) ids.push_back(q.start(request(i % 2 ? "a" : "b", "/" + std::to_string(100 + i))));
        CHECK(eventually([&] { std::lock_guard<std::mutex> lk(srv.mu); return srv.total == 8; }));
        srv.open = true;
        out.clear();
        CHECK(drain(q, out) == 200 && !q.has_pending());
        CHECK(std::all_of(out.begin(), out.end(), [&](const FetchCompletion& c) {
            const auto it = std::find(ids.begin(), ids.end(), c.id);
            return it != ids.end() && std::string(c.response.body.begin(), c.response.body.end()) == "/" + std::to_string(it - ids.begin());
        }));
        std::sort(ids.begin(), ids.end());
        CHECK(ids.front() > 0 && std::adjacent_find(ids.begin(), ids.end()) == ids.end());
        CHECK(srv.total_peak <= 8 && srv.peak["slow"] == 3);
    }
    {
        // cancel: running, waiting and finished requests deliver nothing; let_finish does not interrupt the send
        Server srv;
        FetchQueue q(srv.sender(), 2, 2);
        const uint64_t run = q.start(request("x")), keep = q.start(request("y"));
        CHECK(eventually([&] { return srv.sent == 2; }));
        const uint64_t waiting = q.start(request("z"));
        q.cancel(waiting); // first: the end of another request would start it
        q.cancel(run);
        q.cancel(keep, true);
        q.cancel(keep);
        q.cancel(12345);
        CHECK(!q.has_pending());
        srv.open = true;
        CHECK(eventually([&] { std::lock_guard<std::mutex> lk(srv.mu); return srv.total == 0; }));
        const uint64_t last = q.start(request("w"));
        std::vector<FetchCompletion> out;
        CHECK(drain(q, out) == 1 && out[0].id == last);
        CHECK(srv.cancelled["x"] == 1 && srv.cancelled["y"] == 0 && srv.peak.count("z") == 0);
        const uint64_t done = q.start(request("fast"));
        CHECK(eventually([&] { return srv.sent == 4; }));
        q.cancel(done);
        out.clear();
        CHECK(q.poll(out, 0) == 0 && out.empty());
    }
    {
        // Each owner gets only its own requests and does not wait for those of another one
        Server srv;
        FetchQueue q(srv.sender());
        const uint64_t slow = q.start(request("slow"), 1), a = q.start(request("fast"), 1), b = q.start(request("fast"), 2);
        CHECK(slow != a && a != b && !q.has_pending() && q.has_pending(1) && q.has_pending(2));
        std::vector<FetchCompletion> one, two, none;
        CHECK(q.poll(two, 10000, 2) == 1 && two[0].id == b && !q.has_pending(2));
        CHECK(q.poll(one, 10000, 1) == 1 && one[0].id == a && q.has_pending(1));
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(q.poll(none, 10000, 2) == 0 && q.poll(none, 10000) == 0);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
        srv.open = true;
        CHECK(q.poll(one, 10000, 1) == 1 && one[1].id == slow && !q.has_ready());
    }
    {
        // The wakeup is called for each completion and never after it was cleared
        Server srv;
        std::atomic<int> calls{0};
        FetchQueue q(srv.sender());
        q.set_wakeup([&] { ++calls; });
        std::vector<FetchCompletion> out;
        for (int i = 0; i < 50; ++i) q.start(request("fast"));
        CHECK(drain(q, out) == 50 && eventually([&] { return calls == 50; }));
        for (int i = 0; i < 50; ++i) q.start(request("fast"));
        q.set_wakeup(nullptr);
        const int after = calls;
        out.clear();
        CHECK(drain(q, out) == 50 && calls == after);
    }
    {
        // Destruction cancels running requests and drops waiting ones
        Server srv;
        const auto t0 = std::chrono::steady_clock::now();
        {
            FetchQueue q(srv.sender(), 4, 4);
            for (int i = 0; i < 50; ++i) q.start(request("slow"));
            CHECK(eventually([&] { return srv.sent == 4; }));
        }
        CHECK(srv.sent == 4 && srv.total == 0 && srv.cancelled["slow"] == 4);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
    }
}
