// Tests for the asynchronous request queue behind fetch and XMLHttpRequest
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/fetch_queue.h"
#include "net/request_pool.h"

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
        return [this](const HttpRequest& r, CancelToken c, const HttpBodySink*) { return send(r, c); };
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
        CHECK(q.poll(out, 10000) == 1 && out[0].id == fast && out[0].response.status == 200 && out[0].request->url.host == "fast");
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
        // In parts: the head at once, data as they are wanted, and a server that is ahead has to wait
        std::atomic<int> step{0};
        std::atomic<size_t> passed{0};
        std::atomic<bool> ended{false};
        FetchQueue q([&](const HttpRequest& r, CancelToken c, const HttpBodySink* sink) {
            HttpResponse res;
            if (!sink || r.url.host == "whole") {
                res.status = 200, res.body = {'w'};
                return res;
            }
            HttpResponse head;
            head.status = 201;
            head.tells_idle = r.url.host == "fast";
            res.streamed = true;
            const auto wait = [&](int n) { while (step < n && !c.is_cancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
            const auto data = [&](const std::string& s) { passed += s.size(); return sink->on_data(reinterpret_cast<const uint8_t*>(s.data()), s.size()); };
            bool on = sink->on_head(std::move(head));
            if (r.url.host == "flood") while (on) on = data(std::string(65536, 'x'));
            if (r.url.host == "fast") {
                on = on && data(r.url.path == "/long" ? std::string(600000, 'x') : "one");
                if (r.url.path == "/waits") sink->on_idle(), wait(1);
                on = on && data("two");
            }
            if (r.url.host == "drip") {
                wait(1), on = on && data("one"), wait(2), on = on && data("two"), wait(3);
                if (r.url.path == "/broken") res.error = "broke off";
            }
            if (!on) res.error = "ended";
            ended = true;
            return res;
        });
        const auto next = [&](uint64_t owner = 0) {
            std::vector<FetchCompletion> out;
            q.poll(out, 10000, owner);
            return out.empty() ? FetchCompletion{} : std::move(out[0]);
        };
        const auto body = [](const FetchCompletion& c) { return std::string(c.response.body.begin(), c.response.body.end()); };
        std::vector<FetchCompletion> none;

        uint64_t id = q.start(request("drip"), 0, true);
        FetchCompletion c = next();
        CHECK(c.id == id && c.part == FetchPart::Head && c.response.status == 201 && q.has_pending());
        step = 1;
        CHECK(q.poll(none, 50) == 0 && !q.has_ready()); // nobody has asked
        std::atomic<int> wakes{0};
        q.set_wakeup([&] { ++wakes; });
        q.want(id, FetchWant::Next); // a sleeping host has to hear of what is here already
        CHECK(wakes == 1);
        q.want(id, FetchWant::Next);
        CHECK(wakes == 1);
        CHECK(q.has_ready() && (c = next()).part == FetchPart::Data && body(c) == "one");
        step = 2;
        CHECK(q.poll(none, 50) == 0);
        step = 3;
        CHECK((c = next()).part == FetchPart::End && body(c) == "two" && c.response.error.empty() && !q.has_pending());

        step = 0;
        id = q.start(request("drip", "/broken"), 0, true);
        CHECK(next().part == FetchPart::Head);
        q.want(id, FetchWant::Each);
        step = 1;
        CHECK(body(next()) == "one");
        step = 2;
        CHECK((c = next()).part == FetchPart::Data && body(c) == "two");
        step = 3;
        CHECK((c = next()).part == FetchPart::End && !c.response.error.empty());

        // All of it was there before anybody looked; one that broke off still has its head
        ended = false;
        q.start(request("drip"), 0, true);
        CHECK(eventually([&] { return ended.load(); }) && eventually([&] { return q.has_ready(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK((c = next()).part == FetchPart::Whole && c.response.status == 201 && body(c) == "onetwo");
        ended = false;
        q.start(request("drip", "/broken"), 0, true);
        CHECK(eventually([&] { return ended.load(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        for (const FetchPart part : {FetchPart::Head, FetchPart::Data, FetchPart::End}) { // each poll tells that there is more
            wakes = 0;
            c = next();
            CHECK(c.part == part && body(c) == (part == FetchPart::Data ? "onetwo" : "") && c.response.error.empty() == (part != FetchPart::End));
            CHECK(wakes == (part != FetchPart::End));
        }
        CHECK(!q.has_pending());

        // What came with the head is told at once, a transport that has to wait shows what there is
        wakes = 0;
        q.start(request("fast"), 0, true);
        CHECK((c = next()).part == FetchPart::Whole && c.response.status == 201 && body(c) == "onetwo" && eventually([&] { return wakes == 1; }));
        step = 0;
        id = q.start(request("fast", "/waits"), 0, true);
        CHECK((c = next()).part == FetchPart::Head && c.response.status == 201 && c.response.body.empty());
        q.want(id, FetchWant::Next);
        CHECK((c = next()).part == FetchPart::Data && body(c) == "one");
        step = 1;
        CHECK((c = next()).part == FetchPart::End && body(c) == "two");
        id = q.start(request("fast", "/long"), 0, true); // more than may wait
        CHECK(next().part == FetchPart::Head);
        q.want(id, FetchWant::Rest);
        CHECK((c = next()).part == FetchPart::End && c.response.body.size() == 600003 && !q.has_pending());
        q.set_wakeup(nullptr);
        q.start(request("whole"), 0, true);
        CHECK((c = next()).part == FetchPart::Whole && body(c) == "w");

        // All at the end
        step = 0;
        id = q.start(request("drip"), 0, true);
        q.want(id, FetchWant::Rest);
        CHECK(next().part == FetchPart::Head);
        step = 2;
        CHECK(q.poll(none, 50) == 0);
        step = 3;
        CHECK((c = next()).part == FetchPart::End && body(c) == "onetwo");

        passed = 0;
        id = q.start(request("flood"), 0, true);
        CHECK(next().part == FetchPart::Head && eventually([&] { return passed > FetchQueue::kMaxWaiting; }));
        const size_t held = passed;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(passed == held && held <= FetchQueue::kMaxWaiting + 65536);
        q.want(id, FetchWant::Next);
        CHECK(next().response.body.size() == FetchQueue::kMaxWaiting && eventually([&] { return passed > held; }));
        ended = false;
        q.cancel(id);
        CHECK(eventually([&] { return ended.load(); }) && !q.has_pending());
    }
    {
        // A server whose requests share a connection takes more of them at once
        Server srv;
        std::atomic<bool> shared{false};
        FetchQueue q(srv.sender(), 64, 2, [&](const Url& u) { return shared && u.host == "a"; });
        for (int i = 0; i < 20; ++i) q.start(request("a")), q.start(request("b"));
        CHECK(eventually([&] { return srv.sent == 4; }));
        shared = true;
        q.start(request("c"));
        CHECK(eventually([&] { std::lock_guard<std::mutex> lk(srv.mu); return srv.running["a"] == 20; }));
        srv.open = true;
        std::vector<FetchCompletion> out;
        CHECK(drain(q, out) == 41 && srv.peak["b"] == 2 && srv.peak["a"] == 20);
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
    {
        // Urgent jobs start first, each kind in order; a job that is dropped never starts
        std::atomic<bool> open{false};
        std::mutex mu;
        std::string ran;
        RequestPool<char> pool([&](char& job) {
            while (job == '0' && !open) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const std::lock_guard<std::mutex> lk(mu);
            ran += job;
        }, {}, 8, 1);
        const Url url = request("a").url;
        for (const char c : std::string_view("0")) pool.add(url, c);
        for (const char c : std::string_view("abc")) pool.add(url, c, false);
        for (const char c : std::string_view("123")) pool.add(url, c);
        pool.drop_if([](char c) { return c == 'b' || c == '2'; });
        open = true;
        CHECK(eventually([&] { const std::lock_guard<std::mutex> lk(mu); return ran.size() == 5; }) && ran == "013ac");
        pool.stop();
        CHECK(!pool.add(url, '4') && ran == "013ac");
    }
}
