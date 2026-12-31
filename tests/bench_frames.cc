// Cost of frames with a JavaScript runtime of their own, and whether they give everything back.
// Each case in a new process, pages over loopback.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "browser/browser.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <malloc.h>
#include <map>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

double now_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

double kilobytes(const char* file, const std::string& key) {
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);)
        if (line.starts_with(key)) return std::atof(line.c_str() + key.size());
    return -1;
}

double in_use() {
    const auto m = ::mallinfo2();
    return static_cast<double>(m.uordblks + m.hblkhd) / 1024 / 1024;
}

// "/page/<count>/<kind of frames>", "/busy/<count>" with frames of another origin that open storage, databases, ports and timers,
// "/hop" goes to itself for every message
std::string reply(const std::string& request) {
    const std::string path = request.substr(4, request.find(' ', 4) - 4);
    std::string body = "<!doctype html><html><body><p>text</p>";
    if (path.starts_with("/page/")) {
        const int count = std::atoi(path.c_str() + 6);
        const std::string attrs = path.ends_with("own") ? " sandbox=allow-scripts" : "";
        body += "<script>var ready = 0, left = 0, done = 0; onmessage = e => { if (e.data === 'ready') ready++; else if (--left > 0) e.source.postMessage(e.data, '*'); else done = 1; };"
                "function pingpong(n, size) { done = 0; left = n; frames[0].postMessage('x'.repeat(size), '*'); }"
                "function burst(n) { done = 0; left = n; for (let i = 0; i < n; i++) frames[i % frames.length].postMessage({ i, list: [1, 2, 3] }, '*'); onmessage = () => { if (--left === 0) done = 1; }; }</script>";
        for (int i = 0; i < count; ++i) body += "<iframe width=200 height=60 src='/frame'" + attrs + "></iframe>";
    } else if (path.starts_with("/busy/")) {
        const size_t host = request.find("Host: ");
        const std::string port = request.substr(request.find(':', host + 6), request.find('\r', host) - request.find(':', host + 6));
        body += "<div id=box></div><script>var ready = 0, ports = []; onmessage = e => { ready++; ports.push(...e.ports); };"
                "function fill(n, path) { ready = 0; ports = []; for (let i = 0; i < n; i++) { const f = document.createElement('iframe'); f.src = 'http://localhost" + port + "' + path; if (i % 2) f.sandbox = 'allow-scripts'; box.append(f); } }"
                "function empty() { box.textContent = ''; ports = []; }"
                "const shared = (n, path) => { ready = 0; for (let i = 0; i < n; i++) { const f = document.createElement('iframe'); f.src = path; box.append(f); } };"
                "fill(" + std::to_string(std::atoi(path.c_str() + 6)) + ", '/worker');</script>";
    } else if (path == "/worker") {
        body += "<script>const c = new MessageChannel(); c.port1.onmessage = () => {}; setInterval(() => c.port1.postMessage(1), 5); const big = Array(1e4).fill('x');"
                "const tell = () => parent.postMessage('ready', '*', [c.port2]);"
                "try { localStorage.n = 1; indexedDB.open('d', 1).onsuccess = e => { self.db = e.target.result; tell(); }; } catch (e) { tell(); }</script>";
    } else if (path.starts_with("/parts/")) {
        const auto has = [&](const char* part) { return path.find(part) != std::string::npos; };
        body += "<script>";
        if (has("big")) body += "const big = Array(1e4).fill('x');";
        if (has("port")) body += "const c = new MessageChannel(); c.port1.onmessage = () => {};";
        if (has("timer")) body += std::string("setInterval(() => ") + (has("port") ? "c.port1.postMessage(1)" : "0") + ", 5);";
        body += std::string("const tell = () => parent.postMessage('ready', '*'") + (has("port") ? ", [c.port2]" : "") + ");";
        if (has("storage")) body += "try { localStorage.n = 1; } catch (e) {}";
        if (has("database")) body += "try { indexedDB.open('d', 1).onsuccess = e => { self.db = e.target.result; tell(); }; } catch (e) { tell(); }</script>";
        else body += "tell();</script>";
    } else if (path.starts_with("/hop")) {
        body += "<script>const big = Array(1e4).fill('x'); onmessage = () => { location = '/hop?' + Math.random(); }; parent.postMessage('ready', '*');</script>";
    } else {
        body += "<script>addEventListener('message', e => e.source.postMessage(e.data, '*')); parent.postMessage('ready', '*');</script>";
    }
    body += "</body></html>";
    return "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

[[noreturn]] void serve(int fd) {
    for (;;) {
        const int c = ::accept(fd, nullptr, nullptr);
        if (c < 0) continue;
        std::thread([c] {
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::read(c, buf, sizeof buf);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            if (req.starts_with("GET ")) {
                const std::string out = reply(req);
                for (size_t at = 0; at < out.size();) {
                    const ssize_t n = ::write(c, out.data() + at, out.size() - at);
                    if (n <= 0) break;
                    at += static_cast<size_t>(n);
                }
            }
            ::close(c);
        }).detach();
    }
}

void measure(const std::string& url, int count, int out) {
    std::string line;
    const auto put = [&](const char* name, double v) { line += std::string(name) + " " + std::to_string(v) + "\n"; };
    brwsr::Browser b(1280, 900, true);
    const auto value = [&](const std::string& code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? std::atof(res.c_str()) : -1;
    };
    const double start = now_ms();
    b.navigate(url);
    put("1 navigate() ms", now_ms() - start);
    while (value("ready") < count && now_ms() - start < 15000) b.tick_frame(true, 0.016f);
    put("2 all frames ready ms", now_ms() - start);
    put("3 frames ready", value("ready"));
    for (int i = 0; i < 5; ++i) b.tick_frame(true, 0.016f);
    put("4 resident MB", kilobytes("/proc/self/status", "VmRSS:") / 1024);
    put("5 private MB", kilobytes("/proc/self/smaps_rollup", "Private_Dirty:") / 1024);
    double t = now_ms();
    for (int i = 0; i < 200; ++i) b.js_engine().tick_timers(1.0, 16);
    put("6 idle tick us", (now_ms() - t) * 1000 / 200);
    const auto until_done = [&](const std::string& code, int n) {
        const double from = now_ms();
        value(code + "; 0");
        while (value("done") != 1 && now_ms() - from < 60000) b.js_engine().tick_timers(1.0, 16);
        return value("done") == 1 ? (now_ms() - from) * 1000 / n : -1;
    };
    if (count) {
        put("7 round trip us", until_done("pingpong(500, 10)", 500));
        put("8 round trip, 100 KB, us", until_done("pingpong(100, 100000)", 100));
        put("9 burst, per message and answer, us", until_done("burst(2000)", 2000));
    }
    if (::write(out, line.data(), line.size()) < 0) std::perror("write");
}

// What stays of a frame, by what it did
void churn_parts(const std::string& host, const std::string& parts, bool shared) {
    brwsr::Browser b(1280, 900, true);
    const auto value = [&](const std::string& code) {
        std::string res;
        return b.js_engine().eval(code, &res) ? std::atof(res.c_str()) : -1;
    };
    const auto settle = [&] { for (int i = 0; i < 5; ++i) b.tick_frame(true, 0.016f); };
    b.navigate(host + "/busy/0");
    settle();
    double before = 0;
    for (int round = 1; round <= 40; ++round) {
        value((shared ? "shared(20, '/parts/" : "fill(20, '/parts/") + parts + "'); 0");
        const double start = now_ms();
        while (value("ready") < 20 && now_ms() - start < 20000) b.tick_frame(true, 0.016f);
        if (value("ready") < 20) std::printf("not all frames loaded\n");
        value("empty(); 0");
        settle();
        if (round != 10 && round != 40) continue;
        for (int i = 0; i < 2; ++i) {
            b.js_engine().runtimes_are_separate(); // collects garbage
            settle();
        }
        if (round == 10) before = in_use();
    }
    std::printf("%-40s %7.1f KB per frame\n", parts.c_str(), (in_use() - before) * 1024 / 600);
    std::fflush(stdout);
}

void churn(const std::string& host, const std::string& kind, int rounds) {
    std::printf("%s\n", kind.c_str());
    brwsr::Browser b(1280, 900, true);
    const auto value = [&](const std::string& code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? std::atof(res.c_str()) : -1;
    };
    const auto show = [&](int round) {
        const auto c = b.js_engine().census();
        std::printf("  round %3d: resident %7.1f MB   in use %7.1f MB   runtimes %zu documents %zu windows %zu ports %zu storage %zu databases %zu\n", round,
                    kilobytes("/proc/self/status", "VmRSS:") / 1024, in_use(), c.runtimes, c.documents, c.windows, c.ports, c.storage_areas, c.idb_areas);
        std::fflush(stdout);
    };
    const auto wait = [&](int count) {
        const double start = now_ms();
        while (value("ready") < count && now_ms() - start < 20000) b.tick_frame(true, 0.016f);
        if (value("ready") < count) std::printf("  only %.0f of %d frames\n", value("ready"), count);
    };
    const auto settle = [&] { for (int i = 0; i < 5; ++i) b.tick_frame(true, 0.016f); };
    b.navigate(host + "/busy/0");
    settle();
    show(0);
    for (int round = 1; round <= rounds; ++round) {
        if (kind == "navigate") {
            b.navigate(host + "/busy/20?" + std::to_string(round % 2));
            wait(20);
        } else if (kind != "hop") {
            value(kind == "remove" ? "fill(20, '/worker'); 0" : kind == "shared" ? "shared(20, '/frame'); 0" : "shared(20, '/worker'); 0");
            wait(20);
            value("empty(); 0");
        } else {
            for (int hop = 0; hop < 4; ++hop) {
                value(round == 1 && hop == 0 ? "fill(1, '/hop'); 0" : "ready = 0; frames[0].postMessage('go', '*'); 0");
                wait(1);
            }
        }
        settle();
        if (round % (rounds < 5 ? 1 : rounds / 5) == 0) show(round);
    }
    if (kind == "navigate") b.navigate(host + "/busy/0");
    else value("empty(); 0");
    settle();
    show(rounds + 1);
    b.js_engine().runtimes_are_separate(); // collects garbage
    settle();
    show(rounds + 2);
    const double t = now_ms();
    ::malloc_trim(0);
    std::printf("  malloc_trim() %.1f ms\n", now_ms() - t);
    show(rounds + 3);
}

} // namespace

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::atoi(argv[1]) : 5;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) || ::listen(fd, 64) || ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len)) return 1;
    const pid_t server = ::fork();
    if (server == 0) serve(fd);
    if (const std::string mode = argc > 1 ? argv[1] : ""; mode == "churn" || mode == "parts" || mode == "shared-parts") {
        const std::vector<const char*> parts = {"none", "big", "port", "timer", "storage", "database", "port+timer", "storage+database", "big+port+timer+storage", "big+port+timer+database", "big+port+timer+storage+database"};
        for (const char* kind : mode != "churn" ? parts : std::vector<const char*>{"remove", "shared", "shared, timers", "navigate", "hop"}) {
            if (argc > 3 && std::string(argv[3]) != kind) continue;
            const pid_t child = ::fork();
            if (child == 0) {
                const std::string host = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port));
                if (mode != "churn") churn_parts(host, kind, mode == "shared-parts");
                else churn(host, kind, argc > 2 ? std::atoi(argv[2]) : 50);
                ::_exit(0);
            }
            int status = 0;
            ::waitpid(child, &status, 0);
            if (status) std::printf("ended with status %d\n", status);
        }
        ::kill(server, SIGTERM);
        return 0;
    }
    const std::string base = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port)) + "/page/";
    for (const char* kind : {"shared", "own"})
        for (const int count : {0, 1, 5, 20}) {
            std::map<std::string, std::vector<double>> all;
            for (int r = 0; r < runs; ++r) {
                int p[2];
                if (::pipe(p)) return 1;
                const pid_t child = ::fork();
                if (child == 0) {
                    measure(base + std::to_string(count) + "/" + kind, count, p[1]);
                    ::_exit(0);
                }
                ::close(p[1]);
                std::string text;
                char buf[1024];
                for (ssize_t n; (n = ::read(p[0], buf, sizeof buf)) > 0;) text.append(buf, static_cast<size_t>(n));
                ::close(p[0]);
                int status = 0;
                ::waitpid(child, &status, 0);
                if (status) std::printf("a run ended with status %d\n", status);
                for (size_t at = 0; at < text.size();) {
                    const size_t end = text.find('\n', at), gap = text.rfind(' ', end);
                    all[text.substr(at, gap - at)].push_back(std::atof(text.c_str() + gap));
                    at = end + 1;
                }
            }
            std::printf("%s runtime, %d frames\n", kind, count);
            for (auto& [name, v] : all) {
                std::sort(v.begin(), v.end());
                std::printf("  %-38s median %10.1f   min %10.1f   max %10.1f\n", name.c_str() + 2, v[v.size() / 2], v.front(), v.back());
            }
            std::fflush(stdout);
        }
    ::kill(server, SIGTERM);
    return 0;
}
