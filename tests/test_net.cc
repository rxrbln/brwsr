// Network policy regression tests: public suffixes, cookies, CORS, HTTP framing, CSP/SRI
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "test_dir.h"
#include "browser/browser.h"
#include "net/content_decoder.h"
#include "net/fetch_queue.h"
#include "net/http.h"
#include "net/http2.h"
#include "net/p384.h"
#include "net/public_suffix.h"
#include "net/security.h"
#include "core/defaults.h"
#include "net/websocket.h"

#include <algorithm>
#include "net/socket.h"
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef BRWSR_HAS_OPENSSL
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

int g_net_pass = 0, g_net_fail = 0;

namespace {

using namespace brwsr;

#define CHECK(cond) do { \
    if (cond) { ++g_net_pass; } \
    else { ++g_net_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

// Loopback HTTP server on an ephemeral port: `handler` maps one raw request to the raw response bytes.
class TestServer {
public:
    using Handler = std::function<std::string(const std::string& request)>;

    // An answer that takes its time: send() is false once the client has gone; send("") only asks that
    using Send = std::function<bool(const std::string& bytes)>;
    using Live = std::function<bool(const std::string& request, const Send& send)>; // false: the handler answers

    explicit TestServer(Handler handler, Live live = {}) : _handler(std::move(handler)), _live(std::move(live)) {
        _fd = sockets::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        ::bind(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(_fd, 32);
        ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len);
        _port = ntohs(a.sin_port);
        _thread = std::thread([this]() { run(); });
    }
    ~TestServer() {
        _stop = true;
        _thread.join();
        for (auto& t : _conns) t.join();
        sockets::close(_fd);
    }

    std::string url(const std::string& path, const char* host = "127.0.0.1") const {
        return "http://" + std::string(host) + ":" + std::to_string(_port) + path;
    }
    int connections() const { return _accepted; }
    // Closes the connections that wait for another request
    void close_idle() {
        _close_idle = true;
        while (_open > 0) ::usleep(1000);
        _close_idle = false;
    }
    std::string last(const std::string& prefix = {}) {
        const auto all = requests(prefix);
        return all.empty() ? std::string() : all.back();
    }
    // Requests seen so far whose first line starts with `prefix`
    std::vector<std::string> requests(const std::string& prefix = {}) {
        std::lock_guard<std::mutex> lk(_mu);
        std::vector<std::string> out;
        for (const auto& r : _log)
            if (r.compare(0, prefix.size(), prefix) == 0) out.push_back(r);
        return out;
    }

private:
    void run() {
        while (!_stop) {
            auto p = sockets::poll_fd(_fd, POLLIN);
            if (sockets::poll(&p, 1, 20) <= 0) continue;
            const int c = sockets::accept(_fd);
            if (c < 0) continue;
            ++_accepted;
            ++_open;
            _conns.emplace_back([this, c]() {
                while (serve(c)) {}
                sockets::close(c);
                --_open;
            });
        }
    }
    // True if the response asked (X-Keep) to leave the connection open for another request
    bool serve(int c) {
        bool keep = false;
        std::string req;
        char buf[16384];
        size_t want = std::string::npos;
        while (!_stop && !(_close_idle && req.empty()) && req.size() < want) {
            auto p = sockets::poll_fd(c, POLLIN);
            if (sockets::poll(&p, 1, 20) <= 0) continue;
            const ssize_t n = sockets::recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
            const size_t end = req.find("\r\n\r\n");
            if (end == std::string::npos || want != std::string::npos) continue;
            const size_t cl = req.find("Content-Length: ");
            want = end + 4 + (cl < end ? std::stoul(req.substr(cl + 16)) : 0);
            if (req.compare(0, 11, "POST /abort") == 0) break;
        }
        if (!req.empty()) {
            {
                std::lock_guard<std::mutex> lk(_mu);
                _log.push_back(req);
            }
            const Send send = [&](const std::string& bytes) {
                for (size_t off = 0;;) {
                    char c1;
                    auto p = sockets::poll_fd(c, off < bytes.size() ? POLLIN | POLLOUT : POLLIN);
                    const int ready = sockets::poll(&p, 1, off < bytes.size() ? 20 : 0);
                    if (_stop || (ready > 0 && (p.revents & POLLIN) && sockets::recv(c, &c1, 1, MSG_PEEK) <= 0)) return false;
                    if (off == bytes.size()) return true;
                    if (ready <= 0 || !(p.revents & POLLOUT)) continue;
                    const ssize_t n = sockets::send(c, bytes.data() + off, std::min<size_t>(bytes.size() - off, 4096), MSG_NOSIGNAL);
                    if (n <= 0) return false;
                    off += static_cast<size_t>(n);
                }
            };
            if (_live && _live(req, send)) return false;
            const std::string resp = _handler(req);
            keep = resp.find("X-Keep: 1\r\n") != std::string::npos;
            for (size_t off = 0; off < resp.size();) {
                const ssize_t n = sockets::send(c, resp.data() + off, resp.size() - off, MSG_NOSIGNAL);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
        }
        if (req.compare(0, 11, "POST /abort") == 0) {
            // FIN before RST: the uploading client then gets EPIPE rather than ECONNRESET
#ifdef _WIN32
            ::shutdown(c, SD_SEND);
#else
            ::shutdown(c, SHUT_WR);
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (req.compare(0, 11, "POST /reset") == 0) { // the end of the connection without FIN
            const linger now{1, 0};
            ::setsockopt(c, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&now), sizeof(now));
        }
        return keep;
    }

    Handler _handler;
    Live _live;
    int _fd = -1;
    uint16_t _port = 0;
    std::atomic<bool> _stop{false};
    std::atomic<bool> _close_idle{false};
    std::atomic<int> _accepted{0}, _open{0};
    std::thread _thread;
    std::vector<std::thread> _conns;
    std::mutex _mu;
    std::vector<std::string> _log;
};

inline std::string http_ok(const std::string& body, const std::string& extra = {}, const char* status = "200 OK") {
    return "HTTP/1.1 " + std::string(status) + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
           extra + "Connection: close\r\n\r\n" + body;
}

inline bool has(const std::string& s, const std::string& needle) { return s.find(needle) != std::string::npos; }

void test_public_suffixes() {
    // Vectors from publicsuffix.org's test_psl.txt
    struct { const char* host; const char* site; } const kVectors[] = {
        {"com", ""}, {"example.com", "example.com"}, {"WwW.Example.COM", "example.com"},
        {"a.b.example.com", "example.com"}, {"uk.com", ""}, {"b.example.uk.com", "example.uk.com"},
        {"example", ""}, {"b.example.example", "example.example"},
        {"co.uk", ""}, {"bank.co.uk", "bank.co.uk"}, {"www.bank.co.uk", "bank.co.uk"},
        {"jp", ""}, {"test.jp", "test.jp"}, {"ac.jp", ""}, {"www.test.ac.jp", "test.ac.jp"},
        {"kyoto.jp", ""}, {"b.ide.kyoto.jp", "b.ide.kyoto.jp"}, {"ide.kyoto.jp", ""},
        {"c.kobe.jp", ""}, {"a.b.c.kobe.jp", "b.c.kobe.jp"}, {"city.kobe.jp", "city.kobe.jp"},
        {"www.city.kobe.jp", "city.kobe.jp"}, {"ck", ""}, {"test.ck", ""}, {"a.b.test.ck", "b.test.ck"},
        {"www.ck", "www.ck"}, {"www.www.ck", "www.ck"},
        {"alice.github.io", "alice.github.io"}, {"github.io", ""},
        {"食狮.com.cn", "xn--85x722f.com.cn"}, {"www.食狮.公司.cn", "xn--85x722f.xn--55qx5d.cn"},
        {"xn--85x722f.xn--55qx5d.cn", "xn--85x722f.xn--55qx5d.cn"}, {"xn--fiqs8s", ""}, {"中国", ""},
        {"192.168.1.1", ""}, {"[::1]", ""}, {"::1", ""}, {"localhost", ""}, {"", ""},
    };
    for (const auto& v : kVectors) {
        const std::string got = registrable_domain(v.host);
        if (got != v.site) std::fprintf(stderr, "  %s -> '%s', expected '%s'\n", v.host, got.c_str(), v.site);
        CHECK(got == v.site);
    }
    CHECK(is_public_suffix("co.uk") && is_public_suffix("localhost") && !is_public_suffix("bank.co.uk"));
    CHECK(!is_public_suffix("10.0.0.1"));

    auto same = [](const char* a, const char* b) { return urls_same_site(Url::parse(a), Url::parse(b)); };
    CHECK(!same("https://evil.co.uk/", "https://bank.co.uk/"));
    CHECK(!same("https://alice.github.io/", "https://bob.github.io/"));
    CHECK(!same("http://10.0.0.1/", "http://99.9.0.1/"));
    CHECK(!same("http://localhost/", "http://127.0.0.1/"));
    CHECK(same("http://10.0.0.1:80/", "http://10.0.0.1:8080/"));
    CHECK(same("https://a.bank.co.uk/", "https://bank.co.uk/"));
    CHECK(!same("https://bank.co.uk/", "http://bank.co.uk/"));
}

void test_cookie_domains() {
    HttpClient c;
    auto get = [&](const char* u) { return c.build_cookie_header(Url::parse(u)); };
    c.store_set_cookie(Url::parse("https://evil.co.uk/"), "super=1; Domain=co.uk; Path=/");
    CHECK(get("https://bank.co.uk/").empty() && c.cookie_count() == 0);
    c.store_set_cookie(Url::parse("https://alice.github.io/"), "gh=1; Domain=github.io; Path=/");
    CHECK(c.cookie_count() == 0);
    // A public suffix may set a cookie for itself only
    c.store_set_cookie(Url::parse("https://github.io/"), "own=1; Domain=github.io; Path=/");
    CHECK(get("https://github.io/") == "own=1" && get("https://bob.github.io/").empty());
    c.store_set_cookie(Url::parse("http://10.0.0.1/"), "ip=1; Domain=0.0.1; Path=/");
    c.store_set_cookie(Url::parse("http://10.0.0.1/"), "ip2=1; Domain=10.0.0.1; Path=/");
    CHECK(get("http://10.0.0.1/") == "ip2=1");
    c.store_set_cookie(Url::parse("http://localhost/"), "lo=1; Domain=localhost; Path=/");
    CHECK(get("http://localhost/") == "lo=1" && get("http://x.localhost/").empty());
    c.store_set_cookie(Url::parse("https://www.bank.co.uk/"), "ok=1; Domain=.bank.co.uk; Path=/");
    CHECK(get("https://app.bank.co.uk/") == "ok=1");
}

void test_cookie_limits() {
    const TestDir dir("net_jar");
    HttpClient c;
    const Url big = Url::parse("https://www.big.com/"), keep = Url::parse("https://keep.org/");
    c.store_set_cookie(keep, "k=1; Path=/; Max-Age=9999");
    c.store_set_cookie(big, "first=1; Path=/; Secure; Max-Age=9999");
    for (int i = 0; i < 400; ++i) {
        const Url sub = Url::parse("https://s" + std::to_string(i % 7) + ".big.com/");
        c.store_set_cookie(sub, "c" + std::to_string(i) + "=1; Path=/; Max-Age=9999");
    }
    // The limit covers the whole site, spares other sites, and drops old non-secure cookies first
    CHECK(c.cookie_count() > 150 && c.cookie_count() <= 181);
    CHECK(c.build_cookie_header(keep) == "k=1");
    CHECK(c.build_cookie_header(big) == "first=1");
    CHECK(has(c.build_cookie_header(Url::parse("https://s0.big.com/")), "c399=1"));
    CHECK(!has(c.build_cookie_header(Url::parse("https://s0.big.com/")), "c0=1"));

    for (int i = 0; i < 4000; ++i)
        c.store_set_cookie(Url::parse("https://h" + std::to_string(i) + ".net/"), "x=1; Path=/; Max-Age=9999");
    CHECK(c.cookie_count() > 3000 && c.cookie_count() <= 3300);
    CHECK(c.build_cookie_header(Url::parse("https://h3999.net/")) == "x=1");
    CHECK(c.build_cookie_header(Url::parse("https://h0.net/")).empty());

    // Deleted and replaced cookies must not count towards the limit
    HttpClient n;
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 180; ++i) {
            n.store_set_cookie(big, "d" + std::to_string(i) + "=1; Path=/");
            n.store_set_cookie(big, "d" + std::to_string(i) + "=2; Path=/");
        }
        CHECK(n.cookie_count() == 180);
        for (int i = 0; i < 180; ++i) n.store_set_cookie(big, "d" + std::to_string(i) + "=; Path=/; Max-Age=0");
        CHECK(n.cookie_count() == 0);
    }

    HttpClient sz;
    sz.store_set_cookie(keep, "a=" + std::string(4095, 'v') + "; Path=/");
    CHECK(sz.cookie_count() == 1);
    sz.store_set_cookie(keep, "b=" + std::string(4096, 'v') + "; Path=/");
    CHECK(sz.cookie_count() == 1);

    // A jar file beyond the old 8 MB cap keeps its most recent cookies instead of being discarded
    const std::string path = dir.path + "/jar.tsv";
    FILE* fp = std::fopen(path.c_str(), "wb");
    CHECK(fp != nullptr);
    if (!fp) return;
    const std::string pad(3000, 'p');
    for (int i = 0; i < 3400; ++i)
        std::fprintf(fp, "j%d.org\t1\t/\t0\t0\t0\t99999999999\tn\t%s\n", i, pad.c_str());
    std::fprintf(fp, "co.uk\t0\t/\t0\t0\t0\t99999999999\tsuper\t1\n");
    std::fclose(fp);
    HttpClient l;
    CHECK(l.load_cookies(path));
    CHECK(l.cookie_count() > 3000 && l.cookie_count() <= 3300);
    CHECK(!l.build_cookie_header(Url::parse("https://j3399.org/")).empty());
    CHECK(l.build_cookie_header(Url::parse("https://j0.org/")).empty());
    CHECK(l.build_cookie_header(Url::parse("https://bank.co.uk/")).empty());
    l.set_cookies_path({});
}

// Raw responses by request path, for tests of message framing
class RawServer : public TestServer {
public:
    explicit RawServer(std::vector<std::pair<std::string, std::string>> pages)
        : TestServer([pages = std::move(pages)](const std::string& req) {
              for (const auto& p : pages)
                  if (has(req, " " + p.first + " HTTP/1.1\r\n")) return p.second;
              return http_ok("", {}, "404 Not Found");
          }) {}
};

void test_response_framing() {
    const std::string cc = "Cache-Control: max-age=600\r\nContent-Type: text/plain\r\n";
    const std::string gz_junk = "\x1f\x8b\x08 not really gzip data";
    RawServer srv({
        {"/ok", http_ok("complete", cc)},
        {"/short", "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n" + cc + "\r\npartial"},
        {"/nochunk", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n" + cc + "\r\n7\r\npartial\r\n"},
        {"/badchunk", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n" + cc + "\r\n7zz\r\npartial\r\n0\r\n\r\n"},
        {"/chunked", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3;ext=1\r\nabc\r\n2 \r\nde\r\n0\r\nX: y\r\n\r\n"},
        {"/eof", "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nuntil close"},
        {"/clmix", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 5\r\n\r\nabcde"},
        {"/clsame", "HTTP/1.1 200 OK\r\nContent-Length: 3, 3\r\nContent-Length: 3\r\n\r\nabc"},
        {"/te", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n"},
        {"/gz", http_ok(gz_junk, "Content-Encoding: gzip\r\n" + cc)},
        {"/odd", http_ok("plain", "Content-Encoding: x-unknown\r\n")},
        {"/hints", "HTTP/1.1 103 Early Hints\r\nLink: </a.css>; rel=preload\r\nSet-Cookie: early=1\r\n\r\n"
                   "HTTP/1.1 100 Continue\r\n\r\n" + http_ok("final", "X-Final: 1\r\n")},
        {"/switch", "HTTP/1.1 101 Switching Protocols\r\nUpgrade: x\r\n\r\nraw"},
        {"/notHttp", "SSH-2.0-server\r\n\r\n"},
        {"/bigHead", "HTTP/1.1 200 OK\r\nX: " + std::string(300000, 'h') + "\r\nContent-Length: 0\r\n\r\n"},
        {"/bigBody", "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999\r\n\r\nx"},
        {"/fold", "HTTP/1.1 200 OK\r\nX-A: one\r\n  two\r\nBad Name: x\r\n y\r\nContent-Length: 0\r\n\r\n"},
        {"/multi", http_ok("m", "Vary: Origin\r\nVary: Accept\r\nCache-Control: no-store\r\nCache-Control: private\r\n"
                                "ETag: \"1\"\r\nETag: \"2\"\r\nContent-Type: text/html\r\nContent-Type: text/plain\r\n"
                                "Content-Security-Policy: a\r\nContent-Security-Policy: b\r\n"
                                "Set-Cookie: c1=1\r\nSet-Cookie: c2=2\r\n")},
        {"/loc2", "HTTP/1.1 302 Found\r\nLocation: /ok\r\nLocation: /eof\r\nContent-Length: 0\r\n\r\n"},
        {"/events", "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
                    "9\r\ndata: 1\n\n\r\n"},
    });
    auto get = [&](const char* path) {
        HttpClient c;
        return c.fetch(srv.url(path));
    };
    auto stream = [&](const char* path) {
        HttpClient c;
        return c.fetch_stream(Url::parse(srv.url(path)), {}, {});
    };

    // A complete response is cached, an incomplete one fails every time and is fetched again
    HttpClient cache;
    for (int i = 0; i < 2; ++i) {
        CHECK(cache.fetch_shared(Url::parse(srv.url("/ok")))->ok());
        for (const char* bad : {"/short", "/nochunk", "/badchunk", "/gz"})
            CHECK(!cache.fetch_shared(Url::parse(srv.url(bad)))->ok());
    }
    CHECK(srv.requests("GET /ok ").size() == 1);
    for (const char* bad : {"GET /short ", "GET /nochunk ", "GET /badchunk ", "GET /gz "})
        CHECK(srv.requests(bad).size() == 2);
    auto batch = cache.fetch_batch_shared({Url::parse(srv.url("/short")), Url::parse(srv.url("/nochunk"))});
    for (const auto& kv : batch) CHECK(kv.second && !kv.second->ok());

    CHECK(get("/short").body_text() == "partial"); // still there for a document to render
    CHECK(get("/chunked").ok() && get("/chunked").body_text() == "abcde");
    CHECK(get("/eof").ok() && get("/eof").body_text() == "until close");
    CHECK(!get("/clmix").ok());
    CHECK(get("/clsame").ok() && get("/clsame").body_text() == "abc");
    CHECK(!get("/te").ok());
    const HttpResponse gz = get("/gz");
    CHECK(!gz.error.empty() && gz.body.empty());
    CHECK(get("/odd").ok() && get("/odd").body_text() == "plain");
    CHECK(get("/events").ok() && get("/events").body_text() == "data: 1\n\n");

    HttpClient hints;
    const HttpResponse h = hints.fetch(srv.url("/hints"));
    CHECK(h.status == 200 && h.body_text() == "final" && h.headers.count("x-final") && !h.headers.count("link"));
    CHECK(hints.cookie_count() == 0);
    CHECK(get("/switch").status == 0 && !get("/switch").error.empty());
    CHECK(!get("/notHttp").error.empty());
    CHECK(has(get("/bigHead").error, "headers too large"));
    CHECK(has(get("/bigBody").error, "body too large"));
    CHECK(get("/fold").headers["x-a"] == "one two" && get("/fold").headers.size() == 2);

    HttpClient mc;
    HttpResponse m = mc.fetch(srv.url("/multi"));
    CHECK(m.headers["vary"] == "Origin, Accept" && m.headers["cache-control"] == "no-store, private");
    CHECK(m.headers["content-security-policy"] == "a, b" && m.headers["etag"] == "\"1\"");
    CHECK(m.content_type == "text/plain");
    CHECK(m.headers.count("set-cookie") == 0 && m.set_cookies.size() == 2 && mc.cookie_count() == 2);
    CHECK(!get("/loc2").error.empty());

    // Only a response with a known end leaves its connection usable for the next request
    const std::string keep = "HTTP/1.1 200 OK\r\nX-Keep: 1\r\nCache-Control: no-store\r\n";
    RawServer ka({
        {"/len", keep + "Content-Length: 2\r\n\r\nok"},
        {"/chunk", "HTTP/1.1 103 Early Hints\r\n\r\n" + keep + "Transfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n"},
        {"/none", "HTTP/1.1 204 No Content\r\nX-Keep: 1\r\n\r\n"},
        {"/extra", keep + "Content-Length: 2\r\n\r\nokHTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil"},
        {"/both", keep + "Content-Length: 9\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n"},
    });
    HttpClient kc;
    for (int i = 0; i < 2; ++i) {
        CHECK(kc.fetch(ka.url("/len")).body_text() == "ok");
        CHECK(kc.fetch(ka.url("/chunk")).body_text() == "ok");
        CHECK(kc.fetch(ka.url("/none")).status == 204);
        CHECK(kc.fetch_stream(Url::parse(ka.url("/chunk")), {}, {}).bytes_received == 2);
    }
    CHECK(ka.connections() == 1);
    CHECK(kc.fetch(ka.url("/extra")).body_text() == "ok" && kc.fetch(ka.url("/len")).body_text() == "ok");
    CHECK(ka.connections() == 2);
    CHECK(kc.fetch(ka.url("/both")).body_text() == "ok" && kc.fetch(ka.url("/len")).body_text() == "ok");
    CHECK(ka.connections() == 3);

    // Scripts see a network error, not a short body
    Browser b(800, 600, true);
    CHECK(b.navigate(srv.url("/ok")));
    if (b.js_engine().available()) {
        std::string seen;
        b.js_engine().eval("var x = new XMLHttpRequest(); x.open('GET', '/short', false);"
                           "try { x.send(); } catch (e) {} String(x.status) + x.responseText", &seen);
        CHECK(seen == "0");
    }

    CHECK(stream("/ok").ok() && stream("/ok").bytes_received == 8);
    CHECK(stream("/chunked").ok() && stream("/chunked").bytes_received == 5);
    CHECK(stream("/hints").ok() && stream("/hints").bytes_received == 5);
    for (const char* bad : {"/short", "/nochunk", "/badchunk", "/clmix", "/switch", "/bigHead", "/loc2"})
        CHECK(!stream(bad).error.empty());
}

// "compressed text, compressed text, compressed text\n"
const std::string kGzipText("\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x4b\xce\xcf\x2d\x28\x4a\x2d\x2e\x4e\x4d\x51\x28"
                            "\x49\xad\x28\xd1\x51\x48\x26\x20\xc0\x05\x00\x82\xf3\xe6\x5b\x32\x00\x00\x00", 41);
const std::string kZlibText("\x78\x9c\x4b\xce\xcf\x2d\x28\x4a\x2d\x2e\x4e\x4d\x51\x28\x49\xad\x28\xd1\x51\x48\x26\x20"
                            "\xc0\x05\x00\xed\x06\x12\xf1", 29);

void test_sloppy_compression() {
    const std::string gz = "Content-Encoding: gzip\r\n", df = "Content-Encoding: deflate\r\n";
    RawServer srv({
        {"/gz", http_ok(kGzipText, gz)},
        {"/gzTail", http_ok(kGzipText + std::string("\0\0\r\nextra bytes", 15), gz)},
        {"/gzNoTrailer", http_ok(kGzipText.substr(0, 33), gz)},
        {"/gzHalfTrailer", http_ok(kGzipText.substr(0, 36), gz)},
        {"/gzCut", http_ok(kGzipText.substr(0, 28), gz)},
        {"/z", http_ok(kZlibText, df)},
        {"/zTail", http_ok(kZlibText + "extra bytes", df)},
        {"/zNoTrailer", http_ok(kZlibText.substr(0, 25), df)},
        {"/zBadSum", http_ok(kZlibText.substr(0, 25) + "abcd", df)},
        {"/raw", http_ok(kZlibText.substr(2, 23), df)},
        {"/zCut", http_ok(kZlibText.substr(0, 18), df)},
    });
    HttpClient c;
    for (const char* good : {"/gz", "/gzTail", "/gzNoTrailer", "/gzHalfTrailer", "/z", "/zTail", "/zNoTrailer", "/raw"}) {
        const HttpResponse r = c.fetch(srv.url(good));
        if (!r.ok()) std::fprintf(stderr, "  %s: %s\n", good, r.error.c_str());
        CHECK(r.ok() && r.body_text() == "compressed text, compressed text, compressed text\n");
    }
    for (const char* bad : {"/gzCut", "/zBadSum", "/zCut"}) CHECK(!c.fetch(srv.url(bad)).ok());
}

// What a HttpBodySink gets
struct Parts {
    std::mutex mu;
    int heads = 0, status = 0;
    std::string body;
    size_t count = 0;
    std::function<bool()> go_on = [] { return true; };
    HttpBodySink sink{[this](HttpResponse&& head) { ++heads; status = head.status; return true; },
                      [this](const uint8_t* p, size_t n) {
                          { const std::lock_guard held(mu); body.append(reinterpret_cast<const char*>(p), n); ++count; }
                          return go_on();
                      }};
};

// Encoded bodies come out as they arrive, whatever the parts are
void test_content_decoder() {
    const std::string text = "compressed text, compressed text, compressed text\n";
    const auto decode = [](const char* coding, const std::string& in, size_t step, std::string& out) {
        ContentDecoder d(coding);
        const HttpChunkCallback sink = [&](const uint8_t* p, size_t n) { out.append(reinterpret_cast<const char*>(p), n); return true; };
        for (size_t i = 0; i < in.size(); i += step)
            if (!d.feed(reinterpret_cast<const uint8_t*>(in.data()) + i, std::min(step, in.size() - i), sink)) return false;
        return d.finish(sink);
    };
    for (const size_t step : {1, 2, 3, 7, 1000}) {
        for (const auto& [coding, in] : {std::pair<const char*, std::string>{"gzip", kGzipText}, {"deflate", kZlibText}, {"deflate", kZlibText.substr(2, 23)}, {"", text}, {"identity", text}}) {
            std::string out;
            CHECK(decode(coding, in, step, out) && out == text);
        }
        std::string out;
        CHECK(!decode("gzip", kGzipText.substr(0, 28), step, out) && text.compare(0, out.size(), out) == 0);
        out.clear();
        CHECK(!decode("deflate", kZlibText.substr(0, 25) + "abcd", step, out));
    }
    // A flushed stream: two stored blocks, each usable once it is there
    ContentDecoder d("deflate");
    std::string out;
    const HttpChunkCallback sink = [&](const uint8_t* p, size_t n) { out.append(reinterpret_cast<const char*>(p), n); return true; };
    const std::string first("\0\3\0\xfc\xff" "one", 8), last("\1\3\0\xfc\xff" "two", 8);
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(first.data()), first.size(), sink) && out == "one");
    CHECK(d.feed(reinterpret_cast<const uint8_t*>(last.data()), last.size(), sink) && out == "onetwo" && d.finish(sink));
    // A sink that wants no more ends it
    ContentDecoder stop("gzip");
    CHECK(!stop.feed(reinterpret_cast<const uint8_t*>(kGzipText.data()), kGzipText.size(), [](const uint8_t*, size_t) { return false; }));
}

// A small answer comes as one part; what there is when the server pauses comes at once, as events and long polling need it.
// The server sends the answers to /all and /frames (many small parts) at once and waits for `gate` in /head (before and after "one") and in /events.
void check_parts_told(HttpClient& c, const std::function<Url(const std::string&)>& url, std::atomic<int>& gate) {
    FetchQueue q([&c](const HttpRequest& r, CancelToken cancel, const HttpBodySink* sink) { return c.fetch_for_page(r, 20, cancel, sink); });
    const auto start = [&](const std::string& path) {
        HttpRequest r;
        r.url = url(path);
        r.policy.mode = RequestMode::SameOrigin;
        r.policy.origin = r.url.origin();
        gate = 0;
        return q.start(std::move(r), 0, true);
    };
    const auto next = [&] {
        std::vector<FetchCompletion> out;
        for (int i = 0; i < 100 && out.empty() && q.has_pending(); ++i) q.poll(out, 50);
        if (out.size() == 1) return std::move(out[0]);
        FetchCompletion none;
        none.response.error = "nothing came";
        return none;
    };
    const auto is = [](const FetchCompletion& got, FetchPart part, const char* body) {
        const bool good = got.part == part && got.response.error.empty() && got.response.body_text() == body;
        if (!good) std::fprintf(stderr, "  part %d '%s' %s\n", static_cast<int>(got.part), got.response.body_text().c_str(), got.response.error.c_str());
        return good;
    };
    const std::string many(1000, 'x');
    for (const auto& [path, body] : {std::pair<const char*, const char*>{"/all", "onetwo"}, {"/frames", many.c_str()}}) {
        int whole = 0;
        for (int i = 0; i < 50; ++i) {
            const uint64_t id = start(path);
            const FetchCompletion got = next();
            whole += got.part == FetchPart::Whole;
            if (got.part == FetchPart::Head) q.want(id, FetchWant::Rest);
            CHECK(got.part == FetchPart::Head ? is(next(), FetchPart::End, body) : is(got, FetchPart::Whole, body));
        }
        if (whole < 50) std::fprintf(stderr, "  %s: %d of 50 came whole\n", url(path).str().c_str(), whole);
        CHECK(whole == 50);
    }

    uint64_t id = start("/head");
    CHECK(is(next(), FetchPart::Head, ""));
    q.want(id, FetchWant::Next);
    gate = 1;
    CHECK(is(next(), FetchPart::Data, "one"));
    gate = 2;
    CHECK(is(next(), FetchPart::End, "two"));

    id = start("/events");
    CHECK(is(next(), FetchPart::Head, ""));
    q.want(id, FetchWant::Next);
    CHECK(is(next(), FetchPart::Data, "one"));
    gate = 1;
    CHECK(is(next(), FetchPart::End, "two") && !q.has_pending());
}

// fetch_for_page() passes an answer on as it arrives; the cache and the limits for silence still hold
void test_answers_in_parts() {
    std::atomic<int> step{0}, gate{0};
    std::atomic<bool> gone{false};
    TestServer srv([](const std::string& req) {
        if (has(req, "GET /cached ")) return http_ok("for the cache", "Cache-Control: max-age=600\r\n");
        if (has(req, "GET /to ")) return http_ok("moved", "Location: /cached\r\n", "302 Found");
        if (has(req, "GET /gz ")) return http_ok(kGzipText, "Content-Encoding: gzip\r\n");
        if (has(req, "GET /gzCut ")) return http_ok(kGzipText.substr(0, 28), "Content-Encoding: gzip\r\n");
        if (has(req, "GET /short ")) return std::string("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\npartial");
        return http_ok("", {}, "404 Not Found");
    }, [&](const std::string& req, const TestServer::Send& send) {
        if (has(req, "GET /quiet ")) {
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            send(http_ok("late"));
            return true;
        }
        const std::string chunked = "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nTransfer-Encoding: chunked\r\n\r\n", one = "3\r\none\r\n", two = "3\r\ntwo\r\n0\r\n\r\n";
        const auto wait = [&](int n) {
            while (gate < n && send("")) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return gate >= n;
        };
        if (has(req, "GET /all ")) return send(chunked + one + two);
        if (has(req, "GET /frames ")) {
            std::string all = chunked;
            for (int i = 0; i < 500; ++i) all += "2\r\nxx\r\n"; // less than 4096 bytes, which send() gives at once
            return send(all + "0\r\n\r\n");
        }
        if (has(req, "GET /head ")) return send(chunked) && wait(1) && send(one) && wait(2) && send(two);
        if (has(req, "GET /events ")) return send(chunked + one) && wait(1) && send(two);
        if (!has(req, "GET /drip ")) return false;
        send("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
        while (step < 1 && send("")) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        send("3\r\none\r\n");
        while (step < 2 && send("")) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        gone = !send("3\r\ntwo\r\n0\r\n\r\n");
        return true;
    });
    const auto request = [&](const std::string& path) {
        HttpRequest r;
        r.url = Url::parse(srv.url(path));
        r.policy.mode = RequestMode::SameOrigin;
        r.policy.origin = r.url.origin();
        return r;
    };
    HttpClient c;
    {
        Parts p; // the head comes before the first byte of the body, each part before the next one is sent
        p.sink.on_head = [&](HttpResponse&& head) { p.status = head.status; step = 1; return step == 1; };
        p.go_on = [&] { step = 2; return true; };
        const HttpResponse r = c.fetch_for_page(request("/drip"), 20, {}, &p.sink);
        CHECK(r.streamed && r.error.empty() && p.status == 200 && p.body == "onetwo" && p.count == 2 && step == 2);
    }
    for (int i = 0; i < 2; ++i) { // from the network in parts, then whole from the cache; the redirect stays inside
        Parts p;
        const HttpResponse r = c.fetch_for_page(request("/to"), 20, {}, &p.sink);
        CHECK(r.error.empty() && (i == 0 ? r.streamed && p.heads == 1 && p.status == 200 && p.body == "for the cache" : !r.streamed && p.heads == 0 && r.body_text() == "for the cache" && r.redirected));
    }
    CHECK(srv.requests("GET /cached ").size() == 1);
    for (const auto& [path, body, good] : {std::tuple<const char*, const char*, bool>{"/gz", "compressed text, compressed text, compressed text\n", true}, {"/gzCut", nullptr, false}, {"/short", "partial", false}}) {
        Parts p;
        const HttpResponse r = c.fetch_for_page(request(path), 20, {}, &p.sink);
        CHECK(r.streamed && p.heads == 1 && r.error.empty() == good && (!body || p.body == body));
    }
    {
        Parts p; // refused by another origin's server: nothing gets out
        HttpRequest r = request("/gz");
        r.policy.mode = RequestMode::Cors;
        r.policy.origin = "https://elsewhere.example";
        CHECK(!c.fetch_for_page(r, 20, {}, &p.sink).error.empty() && p.heads == 0 && p.body.empty());
    }
    {
        Parts p; // the sink ends the request
        step = 0;
        p.sink.on_head = [&](HttpResponse&&) { step = 1; return true; };
        p.go_on = [] { return false; };
        CHECK(!c.fetch_for_page(request("/drip"), 20, {}, &p.sink).error.empty() && p.body == "one");
        for (int i = 0; i < 5000 && !gone; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(gone);
    }
    check_parts_told(c, [&](const std::string& path) { return Url::parse(srv.url(path)); }, gate);
    HttpRequest quiet = request("/quiet");
    quiet.idle_limit_ms = 200;
    CHECK(!c.fetch_for_page(quiet).error.empty());
    quiet.idle_limit_ms = kNoIdleLimit;
    CHECK(c.fetch_for_page(quiet).body_text() == "late");
}

#ifdef BRWSR_HAS_OPENSSL
// Self-signed certificate for localhost, created at run time and valid for one day.
struct TestCert {
    EVP_PKEY* key = EVP_EC_gen("P-256");
    X509* cert = X509_new();

    TestCert() {
        X509_set_version(cert, X509_VERSION_3);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
        X509_gmtime_adj(X509_getm_notAfter(cert), 86400);
        X509_set_pubkey(cert, key);
        X509_NAME* name = X509_NAME_new();
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("brwsr test"), -1, -1, 0);
        X509_set_subject_name(cert, name);
        X509_set_issuer_name(cert, name);
        X509_NAME_free(name);
        add_extension(NID_basic_constraints, "critical,CA:TRUE");
        add_extension(NID_subject_alt_name, "DNS:localhost");
        X509_sign(cert, key, EVP_sha256());
    }
    ~TestCert() {
        X509_free(cert);
        EVP_PKEY_free(key);
    }
    TestCert(const TestCert&) = delete;
    TestCert& operator=(const TestCert&) = delete;

    void add_extension(int nid, const char* value) {
        X509V3_CTX ctx;
        X509V3_set_ctx_nodb(&ctx);
        X509V3_set_ctx(&ctx, cert, cert, nullptr, nullptr, 0);
        X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
        X509_add_ext(cert, ext, -1);
        X509_EXTENSION_free(ext);
    }
    bool write_pem(const std::string& path) const {
        FILE* fp = std::fopen(path.c_str(), "wb");
        const bool ok = fp && PEM_write_X509(fp, cert) == 1;
        if (fp) std::fclose(fp);
        return ok;
    }
};

std::string h2_frame(H2FrameType type, uint8_t flags, uint32_t stream, const std::string& payload) {
    std::string f;
    for (int shift : {16, 8, 0}) f.push_back(static_cast<char>(payload.size() >> shift));
    f.push_back(static_cast<char>(type));
    f.push_back(static_cast<char>(flags));
    for (int shift : {24, 16, 8, 0}) f.push_back(static_cast<char>(stream >> shift));
    return f + payload;
}

// HEADERS with every field as an HPACK literal without indexing, independent of the browser's encoder
std::string h2_head(uint32_t stream, const HttpHeaderList& fields, bool end = false) {
    std::string block;
    auto put = [&](const std::string& s) {
        block.push_back(static_cast<char>(s.size())); // < 127, no Huffman coding
        block += s;
    };
    for (const auto& kv : fields) {
        block.push_back('\0');
        put(kv.first);
        put(kv.second);
    }
    return h2_frame(H2FrameType::Headers, static_cast<uint8_t>(h2_flags::kEndHeaders | (end ? h2_flags::kEndStream : 0)),
                    stream, block);
}

std::string h2_data(uint32_t stream, const std::string& body, bool end = true) {
    return h2_frame(H2FrameType::Data, end ? h2_flags::kEndStream : 0, stream, body);
}

// HTTP/2 over TLS on localhost: `handler` maps the request fields to the frames of the response.
class H2TestServer {
public:
    static constexpr std::string_view kClose = "(close)"; // at the end of an answer: the server closes then
    static constexpr std::string_view kPause = "(pause)"; // within an answer: the rest comes 200 ms later, or see `gate`

    using Handler = std::function<std::string(const HttpHeaderList& request, uint32_t stream)>;

    // gate: pause n of an answer lasts until it is n
    H2TestServer(const TestCert& cert, Handler handler, const std::atomic<int>* gate = nullptr) : _handler(std::move(handler)), _gate(gate) {
        _ctx = SSL_CTX_new(TLS_server_method());
        SSL_CTX_use_certificate(_ctx, cert.cert);
        SSL_CTX_use_PrivateKey(_ctx, cert.key);
        SSL_CTX_set_alpn_select_cb(_ctx, [](SSL*, const unsigned char** out, unsigned char* out_len,
                                            const unsigned char* in, unsigned int in_len, void*) {
            for (unsigned int i = 0; i + 2 < in_len; i += in[i] + 1u) {
                if (in[i] != 2 || in[i + 1] != 'h' || in[i + 2] != '2') continue;
                *out = in + i + 1;
                *out_len = 2;
                return SSL_TLSEXT_ERR_OK;
            }
            return SSL_TLSEXT_ERR_ALERT_FATAL;
        }, nullptr);
        _fd = sockets::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        ::bind(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(_fd, 32);
        ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len);
        _port = ntohs(a.sin_port);
        _thread = std::thread([this]() { run(); });
    }
    ~H2TestServer() {
        _stop = true;
        _thread.join();
        for (auto& t : _conns) t.join();
        sockets::close(_fd);
        SSL_CTX_free(_ctx);
    }

    Url url(const std::string& path) const { return Url::parse("https://localhost:" + std::to_string(_port) + path); }
    int connections() const { return _handshakes; }
    uint64_t window_given() const { return _window; } // by WINDOW_UPDATE for single streams
    size_t requests(const std::string& path) {
        std::lock_guard<std::mutex> lk(_mu);
        return static_cast<size_t>(std::count(_paths.begin(), _paths.end(), path));
    }

private:
    void run() {
        while (!_stop) {
            auto p = sockets::poll_fd(_fd, POLLIN);
            if (sockets::poll(&p, 1, 20) <= 0) continue;
            const int c = sockets::accept(_fd);
            if (c < 0) continue;
            _conns.emplace_back([this, c]() {
#ifdef _WIN32
                // Winsock receive timeouts can terminate an OpenSSL handshake.
                // Poll nonblocking sockets so we can also observe server shutdown.
                if (!sockets::set_flags(c, sockets::kNonblocking)) {
                    sockets::close(c);
                    return;
                }
#else
                sockets::set_timeout(c, 20);
#endif
                SSL* ssl = SSL_new(_ctx);
                SSL_set_fd(ssl, c);
                if (accept_tls(ssl)) {
                    ++_handshakes;
                    serve(ssl);
                }
                SSL_free(ssl);
                sockets::close(c);
            });
        }
    }
    bool retry(SSL* ssl, int ret) const {
        const int err = SSL_get_error(ssl, ret);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return false;
#ifdef _WIN32
        auto p = sockets::poll_fd(SSL_get_fd(ssl), err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT);
        while (!_stop) {
            int n = sockets::poll(&p, 1, 20);
            if (n != 0) return n > 0;
        }
#endif
        return !_stop;
    }
    bool accept_tls(SSL* ssl) const {
        for (;;) {
            const int ret = SSL_accept(ssl);
            if (ret == 1 || !retry(ssl, ret)) return ret == 1;
        }
    }
    bool read_exact(SSL* ssl, std::string& out, size_t n) const {
        out.assign(n, '\0');
        for (size_t got = 0; got < n;) {
            const int ret = SSL_read(ssl, out.data() + got, static_cast<int>(n - got));
            if (ret > 0) got += static_cast<size_t>(ret);
            else if (!retry(ssl, ret)) return false;
        }
        return true;
    }
    void serve(SSL* ssl) {
        HpackCodec dec;
        std::string in, reply = h2_frame(H2FrameType::Settings, 0, 0, ""); // may come before the client says anything
        if (SSL_write(ssl, reply.data(), static_cast<int>(reply.size())) <= 0) return;
        reply.clear();
        if (!read_exact(ssl, in, 24)) return;
        if (in != "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") {
            reply = h2_frame(H2FrameType::GoAway, 0, 0, std::string("\0\0\0\0\0\0\0\1", 8)); // PROTOCOL_ERROR
            SSL_write(ssl, reply.data(), static_cast<int>(reply.size()));
            return;
        }
        for (;;) {
            const bool close = reply.ends_with(kClose);
            if (close) reply.resize(reply.size() - kClose.size());
            int pauses = 0;
            for (size_t at; (at = reply.find(kPause)) != std::string::npos; reply.erase(0, at + kPause.size())) {
                if (SSL_write(ssl, reply.data(), static_cast<int>(at)) <= 0) return;
                ++pauses;
                if (!_gate) std::this_thread::sleep_for(std::chrono::milliseconds(200));
                else while (*_gate < pauses && !_stop) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!reply.empty() && SSL_write(ssl, reply.data(), static_cast<int>(reply.size())) <= 0) return;
            if (close) return;
            reply.clear();
            if (!read_exact(ssl, in, 9)) return;
            auto u8 = [&](size_t i) { return static_cast<uint32_t>(static_cast<uint8_t>(in[i])); };
            const size_t len = u8(0) << 16 | u8(1) << 8 | u8(2);
            const auto type = static_cast<H2FrameType>(u8(3));
            const uint32_t flags = u8(4), stream = u8(5) << 24 | u8(6) << 16 | u8(7) << 8 | u8(8);
            if (len > 0 && !read_exact(ssl, in, len)) return;
            if (type == H2FrameType::Settings && !(flags & h2_flags::kAck)) {
                reply = h2_frame(H2FrameType::Settings, h2_flags::kAck, 0, "");
            } else if (type == H2FrameType::WindowUpdate && stream != 0 && len == 4) {
                _window += u8(0) << 24 | u8(1) << 16 | u8(2) << 8 | u8(3);
            } else if (type == H2FrameType::Headers) {
                HttpHeaderList fields;
                const size_t skip = flags & h2_flags::kPriority ? 5 : 0;
                if (!dec.decode(reinterpret_cast<const uint8_t*>(in.data()) + skip, len - skip, fields)) return;
                {
                    std::lock_guard<std::mutex> lk(_mu);
                    for (const auto& kv : fields)
                        if (kv.first == ":path") _paths.push_back(kv.second);
                }
                reply = _handler(fields, stream);
            }
        }
    }

    Handler _handler;
    const std::atomic<int>* _gate;
    SSL_CTX* _ctx = nullptr;
    int _fd = -1;
    uint16_t _port = 0;
    std::atomic<bool> _stop{false};
    std::atomic<int> _handshakes{0};
    std::atomic<uint64_t> _window{0};
    std::thread _thread;
    std::vector<std::thread> _conns;
    std::mutex _mu;
    std::vector<std::string> _paths;
};

std::string h2_test_reply(const HttpHeaderList& req, uint32_t id) {
    auto field = [&](const char* name) {
        for (const auto& kv : req)
            if (kv.first == name) return kv.second;
        return std::string();
    };
    const std::string path = field(":path");
    const std::pair<std::string, std::string> ok{":status", "200"}, type{"content-type", "text/plain"},
        cc{"cache-control", "max-age=600"};
    if (path == "/ok") return h2_head(id, {ok, type, cc, {"content-length", "8"}}) + h2_data(id, "complete");
    if (path == "/ok2") return h2_head(id, {ok, type, cc}) + h2_data(id, "comp", false) + h2_data(id, "lete");
    if (path == "/short") return h2_head(id, {ok, type, cc, {"content-length", "100"}}) + h2_data(id, "partial");
    if (path == "/long") return h2_head(id, {ok, type, cc, {"content-length", "2"}}) + h2_data(id, "too much");
    if (path == "/hints")
        return h2_head(id, {{":status", "103"}, {"link", "</a.css>"}, {"set-cookie", "early=1"}}) +
               h2_head(id, {ok, type, {"x-final", "1"}}) + h2_data(id, "final");
    if (path == "/interimOnly") return h2_head(id, {{":status", "103"}}, true);
    if (path == "/reset")
        return h2_head(id, {ok, type, cc}) + h2_data(id, "partial", false) +
               h2_frame(H2FrameType::RstStream, 0, id, std::string("\0\0\0\2", 4));
    if (path == "/multi")
        return h2_head(id, {ok, {"vary", "Origin"}, {"vary", "Accept"}, {"etag", "\"1\""}, {"etag", "\"2\""},
                            {"set-cookie", "c1=1"}, {"set-cookie", "c2=2"}}) + h2_data(id, "m");
    if (path == "/twoLocations")
        return h2_head(id, {{":status", "302"}, {"location", "/ok"}, {"location", "/ok2"}}, true);
    if (path == "/redirect") return h2_head(id, {{":status", "302"}, {"location", "/ok"}}, true);
    if (path == "/etag") {
        if (field("if-none-match") == "\"v1\"")
            return h2_head(id, {{":status", "304"}, {"etag", "\"v1\""}, {"x-seen", "again"}}, true);
        return h2_head(id, {ok, type, {"cache-control", "no-cache"}, {"etag", "\"v1\""}}) + h2_data(id, "body v1");
    }
    if (path == "/gz") return h2_head(id, {ok, type, {"content-encoding", "gzip"}}) + h2_data(id, kGzipText);
    if (path == "/gzParts") {
        const std::string pause(H2TestServer::kPause);
        return h2_head(id, {ok, type, cc, {"content-encoding", "gzip"}}) + h2_data(id, kGzipText.substr(0, 20), false) + pause +
               h2_data(id, kGzipText.substr(20, 9), false) + pause + h2_data(id, kGzipText.substr(29));
    }
    if (path == "/big") {
        std::string all = h2_head(id, {ok, type});
        for (int i = 0; i < 100; ++i) all += h2_data(id, std::string(16000, 'x'), i == 99);
        return all;
    }
    if (path == "/gzCut")
        return h2_head(id, {ok, type, cc, {"content-encoding", "gzip"}}) + h2_data(id, kGzipText.substr(0, 28));
    return h2_head(id, {{":status", "404"}}, true);
}

// The certificate that the browser trusts. It reads OpenSSL's own setting for that once, at the first connection of the
// process, so this comes before all tests
struct Trusted {
    const TestDir dir{"net_h2"};
    const TestCert cert;
    Trusted() {
        CHECK(cert.write_pem(dir.path + "/ca.pem"));
#ifdef _WIN32
        _putenv_s("SSL_CERT_FILE", (dir.path + "/ca.pem").c_str());
#else
        ::setenv("SSL_CERT_FILE", (dir.path + "/ca.pem").c_str(), 1);
#endif
    }
};
const TestCert& trusted_cert() {
    static const Trusted t;
    return t.cert;
}

void test_http2_responses() {
    const TestCert& cert = trusted_cert();
    const TestCert stranger;
#ifndef _WIN32
    auto prev = std::signal(SIGPIPE, SIG_IGN); // the server side writes through OpenSSL
#endif
    {
        // RFC 9113 8.7: what the server surely did not work on goes out again, whatever the method, and only once
        std::atomic<int> tries{0};
        H2TestServer busy(cert, [&](const HttpHeaderList& req, uint32_t id) {
            const auto path = std::find_if(req.begin(), req.end(), [](const auto& kv) { return kv.first == ":path"; })->second;
            const auto end = [&](uint32_t last) { return h2_frame(H2FrameType::GoAway, 0, 0, std::string{'\0', '\0', '\0', static_cast<char>(last), '\0', '\0', '\0', '\0'}); };
            const std::string refused = h2_frame(H2FrameType::RstStream, 0, id, std::string("\0\0\0\7", 4));
            const bool again = tries++ > 0;
            if (path == "/always") return refused;
            if (path == "/refused" && !again) return refused;
            if (path == "/above" && !again) return end(id - 1);
            if (path == "/below" && !again) return end(id) + std::string(H2TestServer::kClose);
            if (path == "/cancelled" && !again) return h2_frame(H2FrameType::RstStream, 0, id, std::string("\0\0\0\10", 4));
            return h2_head(id, {{":status", "200"}}) + h2_data(id, "done");
        });
        struct Case { const char *method, *path; bool ok; size_t sent; };
        for (const bool used : {false, true}) // the first request of a session, and a later one
            for (const Case& k : {Case{"GET", "/refused", true, 2}, {"POST", "/refused", true, 2}, {"GET", "/above", true, 2}, {"POST", "/above", true, 2},
                                  {"POST", "/below", false, 1}, {"POST", "/cancelled", false, 1}, {"POST", "/always", false, 2}}) {
                HttpClient c;
                if (used) CHECK(c.fetch(busy.url("/before")).ok());
                tries = 0;
                HttpRequest r;
                r.url = busy.url(k.path);
                r.method = k.method;
                if (r.method == "POST") r.body = "body";
                const size_t before = busy.requests(k.path);
                const HttpResponse got = c.send(r);
                const size_t sent = busy.requests(k.path) - before;
                if (got.ok() != k.ok || sent != k.sent) std::fprintf(stderr, "  %s %s, used %d: status %d '%s', sent %zu times\n", k.method, k.path, used, got.status, got.error.c_str(), sent);
                CHECK(got.ok() == k.ok && sent == k.sent);
            }

        H2TestServer srv(cert, h2_test_reply), untrusted(stranger, h2_test_reply);
        HttpClient c;
        const auto first = c.fetch(srv.url("/ok"));
        if (!first.ok()) std::fprintf(stderr, "  /ok: %d %s\n", first.status, first.error.c_str());
        CHECK(first.body_text() == "complete");
        CHECK(!c.fetch(untrusted.url("/ok")).ok() && untrusted.requests("/ok") == 0);

        const std::vector<const char*> good = {"/ok", "/ok2", "/hints", "/multi", "/redirect", "/etag", "/gz"};
        const std::vector<const char*> bad = {"/short", "/long", "/interimOnly", "/reset", "/twoLocations", "/gzCut"};
        for (const char* path : good) {
            const HttpResponse r = c.fetch(srv.url(path));
            if (!r.ok()) std::fprintf(stderr, "  %s: %d %s\n", path, r.status, r.error.c_str());
            CHECK(r.ok());
        }
        for (const char* path : bad) {
            const HttpResponse r = c.fetch(srv.url(path));
            if (r.error.empty()) std::fprintf(stderr, "  %s: no error, status %d\n", path, r.status);
            CHECK(!r.error.empty());
        }
        CHECK(srv.connections() == 1); // one multiplexed session, so this was HTTP/2

        std::atomic<int> gate{0};
        H2TestServer parts(cert, [](const HttpHeaderList& req, uint32_t id) {
            const auto path = std::find_if(req.begin(), req.end(), [](const auto& kv) { return kv.first == ":path"; })->second;
            const std::string head = h2_head(id, {{":status", "200"}, {"cache-control", "no-store"}}), one = h2_data(id, "one", false), two = h2_data(id, "two"), pause(H2TestServer::kPause);
            if (path == "/frames") {
                std::string all = head;
                for (int i = 0; i < 1000; ++i) all += h2_data(id, "x", i == 999);
                return all;
            }
            return path == "/all" ? head + one + two : path == "/head" ? head + pause + one + pause + two : head + one + pause + two;
        }, &gate);
        check_parts_told(c, [&](const std::string& path) { return parts.url(path); }, gate);
        CHECK(parts.connections() == 1);

        // A connection made ahead: the server speaks first, and the first request is not one to repeat
        H2TestServer ahead(cert, h2_test_reply);
        c.preconnect(ahead.url("/").str());
        for (int i = 0; i < 200 && ahead.connections() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        HttpRequest post;
        post.url = ahead.url("/ok");
        post.method = "POST";
        post.body = "x";
        CHECK(c.send(post).body_text() == "complete" && ahead.connections() == 1);

        HttpResponse r = c.fetch(srv.url("/hints"));
        CHECK(r.status == 200 && r.body_text() == "final" && r.headers.count("x-final") && !r.headers.count("link"));
        r = c.fetch(srv.url("/multi"));
        CHECK(r.headers["vary"] == "Origin, Accept" && r.headers["etag"] == "\"1\"" && r.set_cookies.size() == 2);
        CHECK(c.cookie_count() == 2 && !r.headers.count("set-cookie"));
        CHECK(c.fetch(srv.url("/gz")).body_text() == "compressed text, compressed text, compressed text\n");

        // In parts
        const auto in_parts = [&](const char* path, Parts& p) {
            HttpRequest q;
            q.url = srv.url(path);
            q.policy.mode = RequestMode::SameOrigin;
            q.policy.origin = q.url.origin();
            return c.fetch_for_page(q, 20, {}, &p.sink);
        };
        CHECK(c.has_h2_session(srv.url("/")) && !c.has_h2_session(untrusted.url("/")));
        for (int i = 0; i < 2; ++i) { // the second one comes out of the cache
            Parts p;
            const HttpResponse got = in_parts("/gzParts", p);
            CHECK(got.error.empty() && got.streamed == (i == 0) && (i == 0 ? p.body : got.body_text()) == "compressed text, compressed text, compressed text\n");
            CHECK(i != 0 || (p.status == 200 && p.count > 1));
        }
        for (const char* path : {"/short", "/long", "/reset"}) {
            Parts p;
            CHECK(!in_parts(path, p).error.empty() && p.heads == 1);
        }
        for (const char* path : {"/interimOnly", "/twoLocations"}) {
            Parts p;
            CHECK(!in_parts(path, p).error.empty() && p.heads == 0);
        }
        {
            Parts p; // the window of the stream opens only as far as the data is taken
            std::atomic<bool> take{false};
            p.go_on = [&] { while (!take) std::this_thread::sleep_for(std::chrono::milliseconds(1)); return true; };
            const uint64_t before = srv.window_given();
            HttpResponse got;
            std::thread reader([&] { got = in_parts("/big", p); });
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CHECK(srv.window_given() == before);
            take = true;
            reader.join();
            CHECK(got.error.empty() && p.body.size() == 1600000);
        }

        // Batch: 304 gives the stored body, incomplete responses fail and were never cached
        std::vector<Url> urls;
        for (const char* path : good) urls.push_back(srv.url(path));
        for (const char* path : bad) urls.push_back(srv.url(path));
        const size_t ok_before = srv.requests("/ok"), etag_before = srv.requests("/etag");
        auto batch = c.fetch_batch_shared(urls);
        for (const char* path : good) CHECK(batch[srv.url(path).str()] && batch[srv.url(path).str()]->ok());
        for (const char* path : bad) {
            CHECK(batch[srv.url(path).str()] && !batch[srv.url(path).str()]->ok());
            CHECK(srv.requests(path) >= 2);
        }
        CHECK(srv.requests("/ok") == ok_before && srv.requests("/etag") == etag_before + 1);
        auto etag = batch[srv.url("/etag").str()];
        CHECK(etag && etag->status == 200 && etag->body_text() == "body v1" && etag->headers.count("x-seen"));
        CHECK(batch[srv.url("/redirect").str()]->body_text() == "complete");

        auto stream = [&](const char* path, std::string& body) {
            return c.fetch_stream(srv.url(path), {}, [&](const uint8_t* p, size_t n) {
                body.append(reinterpret_cast<const char*>(p), n);
                return true;
            });
        };
        for (const char* path : {"/ok", "/ok2", "/hints", "/redirect"}) {
            std::string body;
            CHECK(stream(path, body).ok() && body == (std::string(path) == "/hints" ? "final" : "complete"));
        }
        for (const char* path : {"/short", "/long", "/interimOnly", "/reset", "/twoLocations"}) {
            std::string body;
            const HttpStreamResult sr = stream(path, body);
            if (sr.error.empty()) std::fprintf(stderr, "  stream %s: no error, status %d\n", path, sr.status);
            CHECK(!sr.error.empty() && !sr.ok());
        }
        CHECK(srv.connections() == 1);
    }
#ifndef _WIN32
    std::signal(SIGPIPE, prev);
#endif
}
#endif

void test_request_headers() {
    TestServer srv([](const std::string&) { return http_ok("x"); });
    HttpClient c;
    HttpRequest req;
    req.url = Url::parse(srv.url("/h"));
    req.headers = {{"X-Good", "1"}, {"X-Bad", "a\r\nInjected: 1"}, {"Bad Name", "1"}, {"Host", "evil"},
                   {"Transfer-Encoding", "chunked"}, {"Accept", "x/y"}};
    req.xhr = true;
    c.send(req);
    const std::string got = srv.requests().back();
    CHECK(has(got, "X-Good: 1\r\n") && has(got, "Accept: x/y\r\n") && !has(got, "*/*"));
    CHECK(!has(got, "Injected") && !has(got, "Bad Name") && !has(got, "evil") && !has(got, "chunked"));
    CHECK(!has(got, "X-Requested-With"));
    HttpRequest plain = req;
    plain.headers.clear();
    c.send(plain);
    CHECK(has(srv.requests().back(), "\r\nAccept: */*\r\n")); // fetch() and XMLHttpRequest of a script that names none

    // HTTP/2 uses the same validated list, in lower case and without connection-level fields
    HttpClient::Hop hop;
    hop.url = req.url;
    hop.method = "POST";
    hop.headers = req.headers;
    hop.body = "abc";
    hop.xhr = true;
    const auto h2 = HttpClient::to_h2_headers(c.build_request_headers(hop), hop);
    size_t good = 0;
    for (const auto& kv : h2) {
        CHECK(kv.first == "x-good" || (kv.first != "injected" && kv.first != "x-bad" && kv.first != "bad name" &&
                                       kv.first != "host" && kv.first != "transfer-encoding" &&
                                       kv.first != "x-requested-with"));
        if (kv.first == "x-good" || (kv.first == "accept" && kv.second == "x/y") || kv.first == ":authority") ++good;
    }
    CHECK(good == 3 && h2[0].first == ":method" && h2[0].second == "POST");

    // Fetch 4.6: the length goes with every body, and with a POST or PUT that has none; servers answer 411 without it
    hop.headers = {{"Content-Length", "99"}};
    for (const auto& [method, body, length] : {std::tuple{"POST", "abc", "3"}, {"POST", "", "0"}, {"PUT", "", "0"}, {"DELETE", "abcd", "4"}, {"PATCH", "", ""}, {"GET", "", ""}}) {
        hop.method = method;
        hop.body = body;
        std::string lengths;
        for (const auto& kv : HttpClient::to_h2_headers(c.build_request_headers(hop), hop)) if (kv.first == "content-length") lengths += kv.second;
        CHECK(lengths == length);
    }
}

std::string header_of(const std::string& raw, const std::string& name) {
    const size_t p = raw.find("\r\n" + name + ": ");
    if (p == std::string::npos) return "(none)";
    const size_t v = p + name.size() + 4;
    return raw.substr(v, raw.find("\r\n", v) - v);
}

// Test site: /open allows every origin, /mine allows the requesting origin with credentials, /none allows nobody
std::string cors_site(const std::string& req) {
    const size_t sp = req.find(' ');
    const std::string path = req.substr(sp + 1, req.find(' ', sp + 1) - sp - 1);
    const std::string origin = header_of(req, "Origin");
    const std::string mine = "Access-Control-Allow-Origin: " + origin + "\r\nAccess-Control-Allow-Credentials: true\r\n";
    const std::string open = "Access-Control-Allow-Origin: *\r\n";
    if (req.compare(0, 8, "OPTIONS ") == 0) {
        if (path == "/none" || path == "/noPreflight") return http_ok("", path == "/none" ? "" : open);
        return http_ok("", (path == "/open" ? open : mine) + "Access-Control-Allow-Methods: PUT, DELETE\r\n"
                           "Access-Control-Allow-Headers: x-a, content-type, authorization\r\nAccess-Control-Max-Age: 600\r\n");
    }
    if (path.compare(0, 6, "/to?a=") == 0) // redirect that allows every origin
        return "HTTP/1.1 302 Found\r\nLocation: " + path.substr(6) + "\r\n" + mine + "Content-Length: 0\r\n\r\n";
    if (path.compare(0, 6, "/to?n=") == 0) // redirect without CORS headers
        return "HTTP/1.1 302 Found\r\nLocation: " + path.substr(6) + "\r\nContent-Length: 0\r\n\r\n";
    const std::string extra = "X-Secret: s\r\nX-Shown: 1\r\nAccess-Control-Expose-Headers: X-Shown\r\n"
                              "Set-Cookie: seen=1\r\nCache-Control: max-age=600\r\n";
    if (path == "/open") return http_ok("open", open + extra);
    if (path == "/mine" || path == "/noPreflight") return http_ok("mine", mine + extra);
    if (path == "/onDemand") // CORS headers only if asked, and no Vary
        return http_ok("dyn", (origin == "(none)" ? "" : "Access-Control-Allow-Origin: " + origin + "\r\n") + extra);
    if (path == "/noCred") return http_ok("x", "Access-Control-Allow-Origin: " + origin + "\r\n");
    if (path == "/fixed") return http_ok("fixed", "Access-Control-Allow-Origin: http://other.localhost\r\n");
    return http_ok("none", extra);
}

HttpRequest script_request(const std::string& page, const std::string& url, RequestMode mode = RequestMode::Cors,
                           CredentialsMode cred = CredentialsMode::SameOrigin) {
    HttpRequest req;
    req.url = Url::parse(url);
    req.xhr = true;
    req.policy.origin = req.policy.site_for_cookies = Url::parse(page).origin();
    req.policy.referrer = page;
    req.policy.mode = mode;
    req.policy.credentials = cred;
    req.policy.destination = RequestDestination::Empty;
    return req;
}

void test_cors() {
    TestServer a(cors_site), b(cors_site);
    const std::string page = a.url("/page?q=1#f"), origin = Url::parse(page).origin();
    HttpClient c;
    // Cookies do not depend on the port, so 127.0.0.1 is one site with two origins and localhost is another site
    c.store_set_cookie(Url::parse(b.url("/")), "id=1; Path=/; SameSite=Strict");
    auto get = [&](const std::string& url, RequestMode m = RequestMode::Cors, CredentialsMode cr = CredentialsMode::SameOrigin) {
        return c.fetch_for_page(script_request(page, url, m, cr));
    };

    // Same origin: everything visible except Set-Cookie
    HttpResponse r = get(a.url("/none"));
    CHECK(r.ok() && r.type == ResponseType::Basic && r.body_text() == "none" && r.headers.count("x-secret"));
    CHECK(r.set_cookies.empty() && !r.headers.count("set-cookie"));
    CHECK(header_of(a.last("GET /none"), "Origin") == "(none)");
    CHECK(header_of(a.last("GET /none"), "Cookie") == "id=1");
    CHECK(header_of(a.last("GET /none"), "Referer") == a.url("/page?q=1"));

    // Simple cross-origin requests
    r = get(b.url("/open"));
    CHECK(r.ok() && r.type == ResponseType::Cors && r.body_text() == "open");
    CHECK(r.headers.count("x-shown") && !r.headers.count("x-secret") && r.headers.count("cache-control"));
    CHECK(header_of(b.last("GET /open"), "Origin") == origin);
    CHECK(header_of(b.last("GET /open"), "Cookie") == "(none)");
    CHECK(header_of(b.last("GET /open"), "Referer") == origin + "/");
    r = get(b.url("/none"));
    CHECK(!r.error.empty() && r.status == 0 && r.body.empty() && r.headers.empty());
    CHECK(!get(b.url("/fixed")).error.empty());
    CHECK(b.requests("OPTIONS ").empty());

    // Credentials: need an explicit origin and Allow-Credentials
    r = get(b.url("/mine"), RequestMode::Cors, CredentialsMode::Include);
    CHECK(r.ok() && header_of(b.last("GET /mine"), "Cookie") == "id=1; seen=1");
    CHECK(!get(b.url("/open"), RequestMode::Cors, CredentialsMode::Include).error.empty());
    CHECK(!get(b.url("/noCred"), RequestMode::Cors, CredentialsMode::Include).error.empty() && get(b.url("/noCred")).ok());
    get(a.url("/mine"), RequestMode::Cors, CredentialsMode::Omit);
    CHECK(header_of(a.last("GET /mine"), "Cookie") == "(none)");

    // no-cors: allowed, but nothing may be read; same-origin mode refuses other origins without a request
    r = get(b.url("/none"), RequestMode::NoCors, CredentialsMode::Include);
    CHECK(r.error.empty() && r.type == ResponseType::Opaque && r.status == 0 && r.body.empty() && r.headers.empty());
    CHECK(!r.final_url.valid);
    size_t before = b.requests().size();
    CHECK(!get(b.url("/open"), RequestMode::SameOrigin).error.empty() && b.requests().size() == before);
    CHECK(get(a.url("/open"), RequestMode::SameOrigin).ok());

    // Preflight
    auto put = [&](const std::string& url, HttpHeaderList headers, const char* method = "PUT") {
        HttpRequest req = script_request(page, url);
        req.method = method;
        req.headers = std::move(headers);
        req.body = "data";
        return c.fetch_for_page(req);
    };
    CHECK(put(b.url("/open"), {{"X-A", "1"}, {"Content-Type", "application/json"}}).ok());
    CHECK(b.requests("OPTIONS /open").size() == 1 && b.requests("PUT /open").size() == 1);
    const std::string pre = b.last("OPTIONS /open");
    CHECK(header_of(pre, "Access-Control-Request-Method") == "PUT" && header_of(pre, "Origin") == origin);
    CHECK(header_of(pre, "Access-Control-Request-Headers") == "content-type,x-a" && header_of(pre, "Cookie") == "(none)");
    CHECK(put(b.url("/open"), {{"X-A", "2"}, {"Content-Type", "application/json"}}).ok());
    CHECK(b.requests("OPTIONS /open").size() == 1); // Max-Age
    CHECK(!put(b.url("/none"), {}).error.empty() && b.requests("PUT /none").empty());
    CHECK(!put(b.url("/noPreflight"), {}).error.empty() && b.requests("PUT /noPreflight").empty());
    CHECK(!put(b.url("/open"), {{"X-B", "1"}}).error.empty() && b.requests("PUT /open").size() == 2);
    CHECK(put(b.url("/open"), {{"Content-Type", "text/plain"}}, "POST").ok() && b.requests("OPTIONS /open").size() == 2);
    CHECK(put(a.url("/none"), {{"X-B", "1"}}).ok() && a.requests("OPTIONS ").empty());

    // What scripts may not set
    put(a.url("/hdr"), {{"Cookie", "x=1"}, {"Origin", "http://evil"}, {"Referer", "http://evil/"}, {"Sec-Fetch-Site", "none"},
                        {"Proxy-A", "1"}, {"X-Ok", "1"}});
    const std::string hdr = a.last("PUT /hdr");
    CHECK(!has(hdr, "evil") && !has(hdr, "x=1") && !has(hdr, "Proxy-A") && has(hdr, "X-Ok: 1") &&
          header_of(hdr, "Origin") == origin && header_of(hdr, "Sec-Fetch-Site") == "same-origin");
    for (const char* m : {"TRACE", "CONNECT", "track", "BAD METHOD"}) CHECK(!put(a.url("/m"), {}, m).error.empty());
    CHECK(a.requests("TRACE").empty() && a.requests("CONNECT").empty());
}

void test_cors_redirects() {
    TestServer a(cors_site), b(cors_site), d(cors_site);
    const std::string page = a.url("/page"), origin = Url::parse(page).origin();
    HttpClient c;
    auto get = [&](const std::string& url, RequestMode m = RequestMode::Cors, RedirectMode rd = RedirectMode::Follow) {
        HttpRequest req = script_request(page, url, m);
        req.policy.redirect = rd;
        return c.fetch_for_page(req);
    };
    // Starts same-origin, ends cross-origin
    HttpResponse r = get(a.url("/to?n=") + b.url("/open"));
    CHECK(r.ok() && r.redirected && r.type == ResponseType::Cors && r.final_url.str() == b.url("/open"));
    CHECK(header_of(b.last("GET /open"), "Origin") == origin);
    CHECK(!get(a.url("/to?n=") + b.url("/none")).error.empty());
    CHECK(!get(a.url("/to?n=") + b.url("/open"), RequestMode::SameOrigin).error.empty());
    // The redirect itself needs CORS headers once it is cross-origin
    CHECK(!get(b.url("/to?n=") + b.url("/open")).error.empty());
    CHECK(get(b.url("/to?a=") + b.url("/mine")).ok());
    // Leaving a foreign origin makes the origin opaque, even on the way back home
    CHECK(get(b.url("/to?a=") + d.url("/mine")).ok() && header_of(d.last("GET /mine"), "Origin") == "null");
    CHECK(!get(b.url("/to?a=") + a.url("/none")).error.empty());
    CHECK(header_of(a.last("GET /none"), "Origin") == "null");
    r = get(a.url("/to?n=") + b.url("/none"), RequestMode::NoCors);
    CHECK(r.type == ResponseType::Opaque && r.body.empty() && !r.redirected);

    const std::string hop = a.url("/to?n=") + a.url("/open");
    CHECK(get(hop).ok() && get(hop).redirected);
    CHECK(!get(hop, RequestMode::Cors, RedirectMode::Error).error.empty());
    r = get(hop, RequestMode::Cors, RedirectMode::Manual);
    CHECK(r.error.empty() && r.type == ResponseType::OpaqueRedirect && r.status == 0 && r.headers.empty());
    CHECK(!get(b.url("/to?a=http://u:p@127.0.0.1:1/")).error.empty());

    // Authorization does not follow to another origin
    HttpRequest req = script_request(page, a.url("/to?n=") + b.url("/mine"));
    req.headers = {{"Authorization", "secret"}};
    c.fetch_for_page(req);
    CHECK(header_of(a.last("GET /to"), "Authorization") == "secret");
    for (const auto& q : b.requests()) CHECK(!has(q, "secret"));
}

// A response cached for one kind of request must not leak into another
void test_cors_and_cache() {
    TestServer a(cors_site), b(cors_site);
    const std::string page = a.url("/page");
    HttpClient c;
    HttpRequest img = script_request(page, b.url("/none"), RequestMode::NoCors, CredentialsMode::Include);
    img.xhr = false;
    img.policy.destination = RequestDestination::Image;
    auto shown = c.fetch_shared(img);
    CHECK(shown->ok() && shown->body_text() == "none"); // the browser itself sees the bytes
    CHECK(!c.fetch_for_page(script_request(page, b.url("/none"))).error.empty());
    auto batch = c.fetch_batch_shared({img, script_request(page, b.url("/none")), script_request(page, b.url("/open")), img});
    CHECK(batch.size() == 4 && batch[0]->ok() && !batch[1]->ok() && batch[1]->body.empty() && batch[2]->ok() && batch[3]->ok());
    const size_t opens = b.requests("GET /open").size();
    CHECK(c.fetch_for_page(script_request(page, b.url("/open"))).ok() && b.requests("GET /open").size() == opens);

    // The image was cached without CORS headers, or with those for another page: ask again, once
    img.url = Url::parse(b.url("/onDemand"));
    CHECK(c.fetch_shared(img)->ok());
    for (const std::string& from : {page, page, std::string("http://other.localhost/")}) {
        const HttpResponse r = c.fetch_for_page(script_request(from, b.url("/onDemand")));
        CHECK(r.ok() && r.body_text() == "dyn");
    }
    CHECK(b.requests("GET /onDemand").size() == 3);

    HttpRequest st = script_request(page, b.url("/none"));
    std::string body;
    auto sink = [&](const uint8_t* p, size_t n) { body.append(reinterpret_cast<const char*>(p), n); return true; };
    CHECK(!c.fetch_stream(st, {}, sink).ok() && body.empty());
    st.url = Url::parse(a.url("/to?n=") + b.url("/open"));
    CHECK(c.fetch_stream(st, {}, sink).ok() && body == "open");
}

// RFC 9110 9.2.2: a POST goes out again if the server had closed the connection before it arrived, and only then
void test_post_on_used_connection() {
    TestServer srv([](const std::string& req) -> std::string {
        if (has(req, " /drop") || has(req, " /reset")) return "";
        return "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nX-Keep: 1\r\nContent-Length: 4\r\n\r\ntext";
    });
    bool close = false;
    int reused = 0;
    HttpClient c;
    c.set_reuse_hook([&] {
        ++reused;
        if (close) srv.close_idle();
    });
    const auto ask = [&](const char* method, const std::string& path, bool closes) {
        CHECK(c.fetch(srv.url("/first")).ok());
        close = closes;
        HttpRequest r;
        r.url = Url::parse(srv.url(path));
        r.method = method;
        if (r.method == "POST") r.body = "body";
        const HttpResponse got = c.send(r);
        close = false;
        return got.ok() ? "ok" : got.error;
    };
    CHECK(ask("POST", "/kept", false) == "ok" && srv.connections() == 1);
    CHECK(ask("GET", "/closed", true) == "ok" && srv.requests("GET /closed").size() == 1);
    const std::string posted = ask("POST", "/closed", true);
#ifdef __linux__ // the other systems do not tell what the server has confirmed
    CHECK(posted == "ok" && srv.requests("POST /closed").size() == 1);
#else
    CHECK(srv.requests("POST /closed").size() == (posted == "ok" ? 1u : 0u));
#endif
    // The server has read these, whether it confirmed that or not
    CHECK(ask("POST", "/drop", false) == "Connection closed without an answer on a connection that was used before");
    CHECK(ask("POST", "/reset", false) == "Connection lost without an answer on a connection that was used before");
    CHECK(srv.requests("POST /drop").size() == 1 && srv.requests("POST /reset").size() == 1);
    CHECK(ask("GET", "/drop", false) == "Connection closed without an answer" && srv.requests("GET /drop").size() == 2);
    CHECK(reused >= 6);
}

// 16 workers share one client: every request gets its own answer and its own policy
void test_parallel_requests() {
    const TestDir dir("net_parallel");
    auto site = [](const std::string& req) {
        const size_t sp = req.find(' ');
        const std::string path = req.substr(sp + 1, req.find(' ', sp + 1) - sp - 1);
        const std::string origin = header_of(req, "Origin");
        std::string head = "X-Keep: 1\r\nAccess-Control-Max-Age: 1\r\nAccess-Control-Allow-Headers: x-a\r\n"
                           "Set-Cookie: c" + path.substr(path.size() - 1) + "=1; Path=/\r\n";
        if (path.find("deny") == std::string::npos) head += "Access-Control-Allow-Origin: " + origin + "\r\n";
        if (path.find("cache") != std::string::npos) head += "Cache-Control: max-age=60\r\nVary: Origin\r\n";
        if (path.compare(0, 4, "/go/") == 0 && req.compare(0, 8, "OPTIONS ") != 0)
            return "HTTP/1.1 302 Found\r\n" + head + "Location: " + path.substr(3) + "\r\nContent-Length: 0\r\n\r\n";
        return http_ok(path + " " + origin, head);
    };
    TestServer a(site), b(site);
    HttpClient c;
    c.set_cache_dir(dir.path);
    std::atomic<int> wrong{0}, allowed{0}, denied{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 16; ++t) {
        workers.emplace_back([&, t]() {
            const std::string page = (t % 2 ? a : b).url("/"), origin = Url::parse(page).origin();
            const char* kinds[] = {"/cache/", "/deny/", "/plain/", "/go/plain/"};
            for (int i = 0; i < 24; ++i) {
                const std::string kind = kinds[i % 4], path = kind + std::to_string(i % 8);
                HttpRequest req = script_request(page, a.url(path));
                if (i % 3 == 0) req.headers = {{"X-A", std::to_string(t)}};
                const HttpResponse r = c.fetch_for_page(req);
                const bool same = t % 2, ok = same || kind != "/deny/";
                const std::string want = path.substr(kind == "/go/plain/" ? 3 : 0) + " " + (same ? "(none)" : origin);
                if (r.ok() != ok || (ok && r.body_text() != want)) {
                    if (++wrong < 9) std::fprintf(stderr, "  /%s: '%s' '%s' instead of '%s'\n", path.c_str(), r.error.c_str(),
                                                  r.body_text().c_str(), want.c_str());
                }
                ++(ok ? allowed : denied);
                if (i % 8 == 0) c.set_user_agent("agent " + std::to_string(t));
            }
        });
    }
    for (auto& w : workers) w.join();
    CHECK(wrong == 0 && allowed == 336 && denied == 48);
    CHECK(c.cookie_count() == 8);
    const auto seen = a.requests();
    CHECK(std::all_of(seen.begin(), seen.end(), [](const std::string& q) { return has(q, "User-Agent: "); }));
}

// Requests in flight are shared by the same page, never between origins
void test_shared_in_flight() {
    TestServer srv([](const std::string& req) {
        ::usleep(150000);
        return http_ok(header_of(req, "Origin"), "Access-Control-Allow-Origin: *\r\nCache-Control: no-store\r\n");
    });
    HttpClient c;
    const std::string own = srv.url("/"), other = "http://other.localhost/";
    std::string got[4];
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i)
        workers.emplace_back([&, i]() { got[i] = c.fetch_for_page(script_request(i % 2 ? own : other, srv.url("/slow"))).body_text(); });
    for (auto& w : workers) w.join();
    CHECK(got[0] == "http://other.localhost" && got[2] == got[0] && got[1] == "(none)" && got[3] == got[1]);
    CHECK(srv.requests().size() == 2);
}

void test_same_site() {
    TestServer srv(cors_site);
    auto cookies_sent = [&](const char* host, const std::string& initiator, const char* method, RequestDestination dest) {
        HttpClient c;
        const Url base = Url::parse(srv.url("/", host));
        for (const char* v : {"st=1; Path=/; SameSite=Strict", "lx=1; Path=/; SameSite=Lax"}) c.store_set_cookie(base, v);
        HttpRequest req;
        req.url = Url::parse(srv.url("/none", host));
        req.method = method;
        if (std::string(method) == "POST") req.body = "x=1";
        req.policy.origin = req.policy.site_for_cookies = initiator;
        req.policy.destination = dest;
        const bool nav = dest == RequestDestination::Document || dest == RequestDestination::Iframe;
        req.policy.mode = nav ? RequestMode::Navigate : RequestMode::NoCors;
        c.send(req);
        const std::string got = srv.last(method);
        const std::string site = header_of(got, "Sec-Fetch-Site"), mode = header_of(got, "Sec-Fetch-Mode");
        return header_of(got, "Cookie") + "|" + site + "|" + mode + "|" + header_of(got, "Sec-Fetch-Dest");
    };
    const std::string same = Url::parse(srv.url("/")).origin(), sibling = "http://127.0.0.1:1", other = "http://other.localhost";
    const auto doc = RequestDestination::Document, img = RequestDestination::Image, frame = RequestDestination::Iframe;
    CHECK(cookies_sent("127.0.0.1", "", "GET", doc) == "st=1; lx=1|none|navigate|document"); // address bar
    CHECK(cookies_sent("127.0.0.1", same, "GET", img) == "st=1; lx=1|same-origin|no-cors|image");
    CHECK(cookies_sent("127.0.0.1", sibling, "GET", img) == "st=1; lx=1|same-site|no-cors|image");
    CHECK(cookies_sent("127.0.0.1", other, "GET", img) == "(none)|cross-site|no-cors|image");
    CHECK(cookies_sent("127.0.0.1", other, "GET", doc) == "lx=1|cross-site|navigate|document"); // link
    CHECK(cookies_sent("127.0.0.1", other, "POST", doc) == "(none)|cross-site|navigate|document"); // form
    CHECK(cookies_sent("127.0.0.1", same, "POST", doc) == "st=1; lx=1|same-origin|navigate|document");
    CHECK(cookies_sent("127.0.0.1", other, "GET", frame) == "(none)|cross-site|navigate|iframe");
    CHECK(cookies_sent("127.0.0.1", "null", "GET", doc) == "lx=1|cross-site|navigate|document");
    const auto posts = srv.requests("POST ");
    CHECK(posts.size() == 2 && header_of(posts[0], "Origin") == other && header_of(posts[1], "Origin") == same);

    // Decided again for each redirect hop, and a cross-site subresource cannot set SameSite cookies
    HttpClient c;
    c.store_set_cookie(Url::parse(srv.url("/", "localhost")), "st=1; Path=/; SameSite=Strict");
    HttpRequest req;
    req.url = Url::parse(srv.url("/to?n=" + srv.url("/none", "localhost")));
    req.policy.origin = req.policy.site_for_cookies = same;
    req.policy.mode = RequestMode::NoCors;
    req.policy.destination = img;
    CHECK(c.send(req).ok());
    CHECK(header_of(srv.last("GET /none"), "Cookie") == "(none)" && c.cookie_count() == 1);

    // Private Network Access: subresources and frames, not links; a private host is no way to loopback either
    const size_t before = srv.requests().size();
    for (const char* from : {"https://site.example", "http://192.168.1.10"}) {
        HttpRequest pna = script_request(from, srv.url("/open"));
        CHECK(has(c.fetch_for_page(pna).error, "Private Network"));
        pna.policy.mode = RequestMode::NoCors;
        CHECK(!c.fetch_shared(pna)->ok() && !c.fetch_batch_shared(std::vector<HttpRequest>{pna})[0]->ok());
        pna.policy.mode = RequestMode::Navigate;
        pna.policy.destination = RequestDestination::Iframe;
        CHECK(!c.send(pna).ok() && srv.requests().size() == before);
    }
    HttpRequest link = script_request("https://site.example", srv.url("/open"), RequestMode::Navigate);
    link.policy.destination = RequestDestination::Document;
    CHECK(c.send(link).ok());

    // A page may not reach local files, not even through a redirect
    req.url = Url::parse("file:///etc/hostname");
    CHECK(!c.send(req).ok());
    req.url = Url::parse(srv.url("/to?n=file:///etc/hostname"));
    CHECK(!c.send(req).ok());
}

void test_csp_and_sri() {
    const std::string page = "https://site.example";
    // Every policy counts, whether combined in one field or delivered separately
    auto two = CspPolicy::parse("script-src 'self' https://cdn.example, script-src https://cdn.example");
    CHECK(two.allows("script-src", "https://cdn.example/a.js", page));
    CHECK(!two.allows("script-src", "https://site.example/a.js", page));
    two.append("default-src 'none'");
    CHECK(two.allows("script-src", "https://cdn.example/a.js", page) == false);
    CHECK(two.has_directive("default-src") && !two.empty());

    CspPolicy many;
    for (int i = 0; i < 200000; ++i) many.append("img-src 'self'"); // a list of any length goes away without recursion
    const CspPolicy same = many;
    many.append("font-src 'none'");
    CHECK(!same.allows("img-src", "https://cdn.example/a.png", page) && same.allows("font-src", "https://cdn.example/a", page) && !many.allows("font-src", "https://cdn.example/a", page));
    auto sd = CspPolicy::parse("script-src 'self' https: 'unsafe-inline' 'nonce-n1' 'strict-dynamic'; img-src 'self'");
    CHECK(sd.allows("script-src", "https://site.example/a.js", page, "n1"));
    CHECK(!sd.allows("script-src", "https://site.example/a.js", page));
    CHECK(!sd.allows("script-src-elem", "https://any.example/a.js", page));
    CHECK(sd.allows("script-src-elem", "https://any.example/a.js", page, {}, false));
    CHECK(!sd.allows("script-src", "", page));
    CHECK(sd.allows("img-src", "https://site.example/a.png", page));
    CHECK(!CspPolicy::parse("script-src 'unsafe-inline' 'strict-dynamic'").allows("script-src", "", page));

    auto wk = CspPolicy::parse("default-src 'none'; script-src https://w.example");
    CHECK(wk.allows("worker-src", "https://w.example/w.js", page));
    CHECK(!wk.allows("worker-src", "https://site.example/w.js", page));
    CHECK(!wk.allows("frame-src", "https://w.example/", page));
    CHECK(!CspPolicy::parse("child-src 'none'; script-src https://w.example")
               .allows("worker-src", "https://w.example/w.js", page));

    const uint8_t abc[] = {'a', 'b', 'c'};
    CHECK(verify_sri("md5-kAFQmDzST7DWlj99KOF/cg==", abc, 3) && verify_sri("  ", abc, 3) && verify_sri("junk", abc, 3));
    CHECK(!verify_sri("junk sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", abc, 3));

    // CSP3 blob:/filesystem: never match 'self' or '*', only explicit scheme source
    auto self_only = CspPolicy::parse("script-src 'self'");
    CHECK(!self_only.allows("script-src-elem", "blob:https://site.example/abc-123", page));
    CHECK(!CspPolicy::parse("script-src *").allows("script-src-elem", "blob:https://site.example/abc-123", page));
    CHECK(CspPolicy::parse("script-src blob:").allows("script-src-elem", "blob:https://site.example/abc-123", page));
    CHECK(CspPolicy::parse("img-src https: data: blob:").allows("img-src", "blob:https://site.example/img", page));
    CHECK(CspPolicy::parse("img-src https: data:").allows("img-src", "data:image/png;base64,AA==", page));
    CHECK(CspPolicy::parse("img-src https:").allows("img-src", "https://cdn.other.example/a.png", page));

    // Wildcard subdomains match subdomains only, never bare apex
    auto wild = CspPolicy::parse("script-src *.example.com");
    CHECK(wild.allows("script-src", "https://sub.example.com/a.js", page));
    CHECK(wild.allows("script-src", "https://a.b.example.com/a.js", page));
    CHECK(!wild.allows("script-src", "https://example.com/a.js", page));
    CHECK(!wild.allows("script-src", "https://notexample.com/a.js", page));

    // CSP3 ws:/wss: default port matching & 'self' scheme upgrade (§6.7.2.3)
    auto ws_csp = CspPolicy::parse("connect-src 'self' wss://*.chat.example");
    CHECK(ws_csp.allows("connect-src", "wss://site.example/socket", page));
    CHECK(ws_csp.allows("connect-src", "wss://eu.chat.example/socket", page));
    CHECK(!ws_csp.allows("connect-src", "ws://eu.chat.example/socket", page));
    CHECK(CspPolicy::parse("connect-src 'self'").allows("connect-src", "https://site.example/api", "http://site.example"));
    CHECK(CspPolicy::parse("connect-src 'self'").allows("connect-src", "ws://site.example/sock", "http://site.example"));

    // CSP3 'unsafe-hashes' for *-attr (§6.6.1.2)
    const std::string attr_hash = compute_sri_hash("sha256", reinterpret_cast<const uint8_t*>("doIt()"), 6);
    auto no_uh = CspPolicy::parse("script-src-attr '" + attr_hash + "' 'nonce-n1'");
    CHECK(!no_uh.allows_inline("script-src-attr", page, "", "doIt()"));
    CHECK(!no_uh.allows_inline("script-src-attr", page, "n1", "doIt()"));
    auto with_uh = CspPolicy::parse("script-src-attr 'unsafe-hashes' '" + attr_hash + "'");
    CHECK(with_uh.allows_inline("script-src-attr", page, "", "doIt()"));
    CHECK(!with_uh.allows_inline("script-src-attr", page, "", "evil()"));
}

void test_cors_preflight_expose_and_redirects() {
    TestServer api([](const std::string& req) {
        const bool is_opt = req.compare(0, 8, "OPTIONS ") == 0;
        if (has(req, " /gql HTTP/1.1\r\n")) {
            if (is_opt) {
                return http_ok("",
                    "Access-Control-Allow-Origin: https://app.localhost\r\n"
                    "Access-Control-Allow-Methods: GET, POST\r\n"
                    "Access-Control-Allow-Headers: Client-ID, Content-Type\r\n"
                    "Access-Control-Max-Age: 600\r\n",
                    "204 No Content");
            }
            return http_ok("{\"ok\":true}",
                "Content-Type: application/json\r\n"
                "Access-Control-Allow-Origin: https://app.localhost\r\n"
                "Access-Control-Expose-Headers: X-Public\r\n"
                "X-Public: visible\r\n"
                "X-Secret: hidden\r\n");
        }
        if (has(req, " /wild-expose HTTP/1.1\r\n")) {
            return http_ok("ok",
                "Content-Type: text/plain\r\n"
                "Access-Control-Allow-Origin: https://app.localhost\r\n"
                "Access-Control-Allow-Credentials: true\r\n"
                "Access-Control-Expose-Headers: *\r\n"
                "X-Custom: val\r\n");
        }
        if (has(req, " /wild-auth HTTP/1.1\r\n")) {
            if (is_opt) {
                return http_ok("",
                    "Access-Control-Allow-Origin: *\r\n"
                    "Access-Control-Allow-Methods: GET\r\n"
                    "Access-Control-Allow-Headers: *\r\n",
                    "204 No Content");
            }
            return http_ok("secret", "Access-Control-Allow-Origin: *\r\n");
        }
        if (has(req, " /echo-origin HTTP/1.1\r\n")) {
            std::string orig_line = "none";
            const size_t p = req.find("Origin: ");
            if (p != std::string::npos) {
                const size_t e = req.find("\r\n", p);
                orig_line = req.substr(p + 8, e - (p + 8));
            }
            const bool had_cookie = has(req, "Cookie: ");
            return http_ok(orig_line + (had_cookie ? "|cookie" : "|nocookie"),
                "Access-Control-Allow-Origin: *\r\n");
        }
        if (has(req, " /no-acao HTTP/1.1\r\n")) {
            return http_ok("private-data", "Content-Type: text/plain\r\n");
        }
        return http_ok("", {}, "404 Not Found");
    });

    TestServer redir([&](const std::string& req) {
        if (has(req, " /to-api HTTP/1.1\r\n")) {
            return "HTTP/1.1 302 Found\r\nLocation: " + api.url("/echo-origin", "localhost") +
                   "\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        }
        if (has(req, " /to-no-acao HTTP/1.1\r\n")) {
            return "HTTP/1.1 302 Found\r\nLocation: " + api.url("/no-acao", "localhost") +
                   "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        }
        if (has(req, " /xorigin-redir-no-acao HTTP/1.1\r\n")) {
            return "HTTP/1.1 302 Found\r\nLocation: " + api.url("/echo-origin", "localhost") +
                   "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        }
        return http_ok("ok");
    });

    HttpClient c;
    const auto send = [&c](HttpRequest req, const std::string& origin, CredentialsMode credentials) {
        req.xhr = true;
        req.policy.origin = req.policy.site_for_cookies = origin;
        req.policy.mode = RequestMode::Cors;
        req.policy.credentials = credentials;
        req.policy.destination = RequestDestination::Empty;
        return c.fetch_for_page(req, 4);
    };

    // 1. OPTIONS preflight with custom headers + preflight cache reuse + Access-Control-Expose-Headers
    HttpRequest gql;
    gql.url = Url::parse(api.url("/gql"));
    gql.method = "POST";
    gql.headers = {{"Client-ID", "abc123"}, {"Content-Type", "application/json"}};
    gql.body = "{\"query\":\"{}\"}";
    HttpResponse r1 = send(gql, "https://app.localhost", CredentialsMode::SameOrigin);
    CHECK(r1.ok() && r1.body_text() == "{\"ok\":true}");
    CHECK(r1.headers.count("content-type") == 1);
    CHECK(r1.headers.count("x-public") == 1 && r1.headers["x-public"] == "visible");
    CHECK(r1.headers.count("x-secret") == 0);
    // Second identical request hits CorsPreflightCache (only 1 OPTIONS sent)
    HttpResponse r2 = send(gql, "https://app.localhost", CredentialsMode::SameOrigin);
    CHECK(r2.ok());
    CHECK(api.requests("OPTIONS /gql ").size() == 1);
    CHECK(api.requests("POST /gql ").size() == 2);

    // 2. Access-Control-Expose-Headers: * exposes custom headers without credentials, NOT with credentials
    HttpRequest wreq;
    wreq.url = Url::parse(api.url("/wild-expose"));
    HttpResponse w_nocred = send(wreq, "https://app.localhost", CredentialsMode::Omit);
    CHECK(w_nocred.ok() && w_nocred.headers.count("x-custom") == 1);
    HttpResponse w_cred = send(wreq, "https://app.localhost", CredentialsMode::Include);
    CHECK(w_cred.ok() && w_cred.headers.count("x-custom") == 0);

    // 3. Access-Control-Allow-Headers: * must NOT authorize the Authorization header (Fetch §4.9)
    HttpRequest auth_req;
    auth_req.url = Url::parse(api.url("/wild-auth"));
    auth_req.headers = {{"Authorization", "Bearer tok"}};
    HttpResponse auth_res = send(auth_req, "https://app.localhost", CredentialsMode::Omit);
    CHECK(!auth_res.ok() && has(auth_res.error, "preflight"));

    // 4. Same-origin -> cross-origin redirect enforces Origin, ACAO, and strips SameOrigin cookies
    const std::string redir_origin = Url::parse(redir.url("/")).origin();
    c.store_set_cookie(Url::parse(api.url("/", "localhost")), "sid=secret; Path=/");
    HttpRequest s2x;
    s2x.url = Url::parse(redir.url("/to-api"));
    HttpResponse s2x_res = send(s2x, redir_origin, CredentialsMode::SameOrigin);
    CHECK(s2x_res.ok() && s2x_res.body_text() == redir_origin + "|nocookie");

    HttpRequest s2x_blocked;
    s2x_blocked.url = Url::parse(redir.url("/to-no-acao"));
    HttpResponse s2x_blk_res = send(s2x_blocked, redir_origin, CredentialsMode::SameOrigin);
    CHECK(!s2x_blk_res.ok() && has(s2x_blk_res.error, "CORS"));

    // 5. Cross-origin -> cross-origin redirect checks ACAO on 302 hop AND taints Origin to "null"
    HttpRequest x2x;
    x2x.url = Url::parse(redir.url("/to-api"));
    HttpResponse x2x_res = send(x2x, "https://app.localhost", CredentialsMode::Omit);
    CHECK(x2x_res.ok() && x2x_res.body_text() == "null|nocookie");

    HttpRequest x2x_bad;
    x2x_bad.url = Url::parse(redir.url("/xorigin-redir-no-acao"));
    HttpResponse x2x_bad_res = send(x2x_bad, "https://app.localhost", CredentialsMode::Omit);
    CHECK(!x2x_bad_res.ok() && has(x2x_bad_res.error, "CORS"));
}

void test_csp_browser_report_only_and_strict_dynamic() {
    RawServer srv({
        {"/report-only", http_ok(
            "<!doctype html><html><body><div id=\"out\">init</div>"
            "<script>document.getElementById('out').textContent='ran';</script></body></html>",
            "Content-Type: text/html\r\nContent-Security-Policy-Report-Only: script-src 'none'\r\n")},
        {"/enforced", http_ok(
            "<!doctype html><html><body><div id=\"out\">init</div>"
            "<script>document.getElementById('out').textContent='ran';</script></body></html>",
            "Content-Type: text/html\r\nContent-Security-Policy: script-src 'none'\r\n")},
        {"/strict-dyn", http_ok(
            "<!doctype html><html><body><div id=\"out\">init</div>"
            "<script src=\"/untrusted.js\"></script>"
            "<script nonce=\"tok123\">"
            "var s = document.createElement('script'); s.src = '/dyn.js'; document.body.appendChild(s);"
            "</script></body></html>",
            "Content-Type: text/html\r\nContent-Security-Policy: script-src 'nonce-tok123' 'strict-dynamic'\r\n")},
        {"/untrusted.js", http_ok("document.getElementById('out').textContent='EVIL';", "Content-Type: text/javascript\r\n")},
        {"/dyn.js", http_ok("document.getElementById('out').textContent='DYN-OK';", "Content-Type: text/javascript\r\n")},
    });

    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;

    std::string out;
    CHECK(b.navigate(srv.url("/report-only")));
    b.js_engine().eval("document.getElementById('out').textContent", &out);
    CHECK(out == "ran");

    out.clear();
    CHECK(b.navigate(srv.url("/enforced")));
    b.js_engine().eval("document.getElementById('out').textContent", &out);
    CHECK(out == "init");

    out.clear();
    CHECK(b.navigate(srv.url("/strict-dyn")));
    b.tick_frame(false, 1.0f / 60.0f);
    b.js_engine().eval("document.getElementById('out').textContent", &out);
    CHECK(out == "DYN-OK");
    CHECK(srv.requests("GET /untrusted.js ").empty());
    CHECK(srv.requests("GET /dyn.js ").size() == 1);
}

// What Chromium sends to a server on the own computer without TLS
void test_local_secure_cookies() {
    for (const char* address : {"http://127.0.0.1:8742/", "http://localhost:8742/", "http://shop.example/"}) {
        HttpClient c;
        const Url u = Url::parse(address);
        for (const char* set : {"part=1; Path=/; HttpOnly; Secure; SameSite=None; Partitioned", "__Secure-a=1; Path=/; Secure", "__Host-b=1; Path=/; Secure", "none=1; Path=/; SameSite=None"})
            c.store_set_cookie(u, set);
        c.set_cookie_from_js(u, "js=1; Path=/; Secure");
        const std::string sent = c.build_cookie_header(u, false, true, true);
        const bool local = u.host != "shop.example";
        for (const char* name : {"part=1", "__Secure-a=1", "__Host-b=1", "js=1"}) CHECK(has(sent, name) == local);
        CHECK(!has(sent, "none=1"));
    }
}

void test_js_cookie_bridge() {
    HttpClient c;
    const Url u = Url::parse("https://app.example/sub/page");

    // Server sets HttpOnly + normal cookie
    c.store_set_cookie(u, "sess=secret; Path=/; HttpOnly; Secure");
    c.store_set_cookie(u, "theme=dark; Path=/");
    CHECK(c.cookie_header_for_js(u) == "theme=dark");
    CHECK(has(c.build_cookie_header(u, false, true, true), "sess=secret"));

    // JS cannot overwrite or delete HttpOnly cookie
    c.set_cookie_from_js(u, "sess=hacked; Path=/");
    c.set_cookie_from_js(u, "sess=; Path=/; Max-Age=0");
    CHECK(has(c.build_cookie_header(u, false, true, true), "sess=secret"));

    // JS sets and deletes cookies via Max-Age=0, Max-Age=-1, and Expires (IMF & RFC 850)
    c.set_cookie_from_js(u, "a=1; Path=/");
    c.set_cookie_from_js(u, "b=2; Path=/");
    c.set_cookie_from_js(u, "c=3; Path=/");
    CHECK(has(c.cookie_header_for_js(u), "a=1") && has(c.cookie_header_for_js(u), "b=2") &&
          has(c.cookie_header_for_js(u), "c=3"));
    c.set_cookie_from_js(u, "a=; Path=/; Max-Age=0");
    CHECK(!has(c.cookie_header_for_js(u), "a="));
    c.set_cookie_from_js(u, "b=; Path=/; Max-Age=-1");
    CHECK(!has(c.cookie_header_for_js(u), "b="));
    c.set_cookie_from_js(u, "c=; Path=/; Expires=Thu, 01-Jan-1970 00:00:00 GMT");
    CHECK(!has(c.cookie_header_for_js(u), "c="));

    // SameSite defaults to Lax: sent on top-level nav, NOT sent on cross-site subresource/XHR
    CHECK(has(c.build_cookie_header(u, false, false, true), "theme=dark"));
    CHECK(!has(c.build_cookie_header(u, false, false, false), "theme=dark"));

    // Longer path precedes shorter path (RFC 6265bis §5.4)
    c.set_cookie_from_js(u, "p=root; Path=/");
    c.set_cookie_from_js(u, "p=sub; Path=/sub");
    const std::string js_hdr = c.cookie_header_for_js(u);
    CHECK(js_hdr.find("p=sub") < js_hdr.find("p=root"));
}

std::string html(const std::string& body, const std::string& headers = {}) {
    return http_ok("<!doctype html><html><head></head><body>" + body + "</body></html>", "Content-Type: text/html\r\n" + headers);
}

// A prefetched response serves one request, also if it must not be stored (HTML "consume a preloaded resource")
void test_prefetched_once() {
    TestServer srv([](const std::string& req) {
        if (req.compare(0, 9, "GET /page") != 0) return http_ok("log(1)", "Content-Type: text/javascript\r\nCache-Control: no-store\r\n");
        return html("<script>var n = 0; const log = (v) => n += v;</script><script src=/a.js></script><script src=/b.js></script><script src=/a.js></script>");
    });
    HttpClient http;
    HttpRequest req;
    req.url = Url::parse(srv.url("/x.js"));
    http.prefetch(req);
    for (int i = 0; i < 500 && srv.requests("GET /x.js").empty(); ++i) ::usleep(1000);
    for (const size_t count : {1u, 2u}) {
        CHECK(http.fetch_shared(req, 4)->body.size() == 6);
        CHECK(srv.requests("GET /x.js").size() == count);
    }
    http.prefetch(req);
    for (int i = 0; i < 500 && srv.requests("GET /x.js").size() < 3; ++i) ::usleep(1000);
    ::usleep(20000);
    http.cancel_pending_async(); // the page is left
    CHECK(http.fetch_shared(req, 4)->body.size() == 6 && srv.requests("GET /x.js").size() == 4);

    Browser b(320, 240, true);
    if (!b.js_engine().available()) return;
    std::string n;
    CHECK(b.navigate(srv.url("/page")) && b.js_engine().eval("n", &n) && n == "3");
    CHECK(srv.requests("GET /b.js").size() == 1 && srv.requests("GET /a.js").size() <= 2);
}

// Runs the page until its console shows `last`; returns the console, one message per line
std::string console_until(Browser& b, const std::string& last) {
    std::string all;
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (all.find(last) == std::string::npos && std::chrono::steady_clock::now() < limit) {
        b.tick_frame();
        ::usleep(10000);
        b.set_devtools_open(true); // takes over the lines logged since the page settled
        b.set_devtools_open(false);
        all = "\n";
        for (const auto& m : b.console_messages()) all += m.substr(m.compare(0, 6, "[log] ") == 0 ? 6 : 0) + "\n";
    }
    return all;
}

bool line_in(const std::string& all, const std::string& line) {
    if (all.find("\n" + line + "\n") != std::string::npos) return true;
    std::fprintf(stderr, "missing \"%s\" in:%s\n", line.c_str(), all.c_str());
    return false;
}

// document.cookie belongs to the origin of the document that runs, also through the engine's own functions
void test_script_cookies_stay_home() {
    std::string page_url, other_url;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 11, "GET /frame ") == 0)
            return html("<script>let c; try { c = document.cookie; document.cookie = 'fr=1; Path=/'; } catch (e) { c = 'threw'; }"
                        "console.log('frame ' + c);"
                        "let o = document; while (o && !Object.prototype.hasOwnProperty.call(o, 'cookie')) o = Object.getPrototypeOf(o);"
                        "const d = Object.getOwnPropertyDescriptor(o, 'cookie'), page = {location: {href: '" + page_url + "/'}};"
                        "let p = ''; try { p = d.get.call(page); d.set.call(page, 'evil=3; Path=/'); } catch (_) {}"
                        "console.log('page from frame ' + p);</script>");
        if (req.compare(0, 10, "GET /same ") == 0)
            return html("<script>document.cookie = 'in=1; Path=/'; console.log('inside ' + document.cookie);</script>");
        if (req.compare(0, 10, "GET /page ") == 0)
            return html("<script>const at = p => { let o = document; while (o && !(o = Object.getPrototypeOf(o)).hasOwnProperty(p)) {}"
                        " return Object.getOwnPropertyDescriptor(o, p); };"
                        "document.cookie = 'js=1; Path=/'; console.log('page ' + document.cookie);"
                        "const other = {location: {href: '" + other_url + "/'}}, d = at('cookie');"
                        "console.log('other ' + d.get.call(other)); d.set.call(other, 'evil=1; Path=/');"
                        "console.log('names ' + typeof __brwsr_cookie_get + ' ' + typeof __brwsr_cookie_set);"
                        "try { console.log('direct ' + __brwsr_cookie_get('" + other_url + "/')); } catch (_) {}"
                        "try { __brwsr_cookie_set('evil=2; Path=/', '" + other_url + "/'); } catch (_) {}"
                        "const w = new Worker('data:text/javascript,postMessage(typeof __brwsr_cookie_get)');"
                        "w.onmessage = e => console.log('worker ' + e.data);</script>"
                        "<iframe src='" + other_url + "/frame'></iframe><iframe id=s src='/same'></iframe>"
                        "<script>console.log('blank ' + document.getElementById('s').contentDocument.cookie);"
                        "Promise.all([...document.querySelectorAll('iframe')].map(f => new Promise(r => f.onload = r))).then(() => {"
                        "const f = document.getElementById('s').contentDocument; f.cookie = 'same=1; Path=/';"
                        "console.log('same ' + f.cookie); console.log('finished'); });</script>");
        return html("", has(req, "Host: localhost") ? "Set-Cookie: secret=42; Path=/\r\n"
                                                    : "Set-Cookie: own=1; Path=/\r\nSet-Cookie: hid=1; Path=/; HttpOnly\r\n");
    });
    page_url = srv.url("");
    other_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(other_url + "/first") && b.navigate(page_url + "/first") && b.navigate(page_url + "/page"));
    const std::string got = console_until(b, "\nfinished\n");
    CHECK(line_in(got, "page own=1; js=1") && line_in(got, "blank own=1; js=1") && line_in(got, "inside own=1; js=1; in=1") && line_in(got, "same own=1; js=1; in=1; same=1"));
    CHECK(line_in(got, "other ") && !has(got, "direct secret") && line_in(got, "names undefined undefined") && line_in(got, "worker undefined"));
    CHECK(line_in(got, "frame secret=42") && line_in(got, "page from frame "));
    CHECK(b.navigate(other_url + "/last") && b.navigate(page_url + "/last"));
    const auto last = srv.requests("GET /last ");
    CHECK(last.size() == 2 && !has(last[0], "evil") && has(last[0], "fr=1") && !has(last[1], "evil") && has(last[1], "js=1") && has(last[1], "same=1"));
}

// The text of a style sheet belongs to its origin: others can apply it, but read it only with a CORS grant
void test_style_text_needs_cors() {
    std::string page_url, other_url;
    TestServer srv([&](const std::string& req) {
        const std::string css = "Content-Type: text/css\r\n";
        if (req.compare(0, 10, "GET /page ") == 0) {
            const std::string names[][2] = {{"own", "/own.css"}, {"foreign", other_url + "/foreign.css"}, {"granted", other_url + "/granted.css"},
                                            {"moved", "/moved.css"}, {"private", other_url + "/private"}};
            std::string links, shows;
            for (const auto& n : names) {
                links += "<link rel=stylesheet id=" + n[0] + " href='" + n[1] + "'>";
                shows += "show('" + n[0] + "');";
            }
            return html(links + "<p id=a></p><p id=b></p><p id=c></p><p id=d></p><script>"
                        "const show = id => { let t; try { t = [...document.getElementById(id).sheet.cssRules].map(r => r.cssText).join(); }"
                        " catch (_) { t = ''; } console.log(id + ' ' + (t.includes('px') || t.includes('secret') ? 'readable' : 'closed')); };"
                        "const w = id => getComputedStyle(document.getElementById(id)).width;"
                        "onload = () => setTimeout(() => {" + shows + "console.log('widths ' + [w('a'), w('b'), w('c'), w('d')]);"
                        "let d = 'none'; try { d = String(__brwsr_fetch_css_text('" + other_url + "/private')); } catch (_) {}"
                        "console.log('direct ' + d); console.log('finished'); }, 200)</script>");
        }
        if (req.compare(0, 13, "GET /own.css ") == 0) return http_ok("@import '/imported.css'; #a { width: 11px }", css);
        if (req.compare(0, 18, "GET /imported.css ") == 0) return http_ok("#b { width: 12px }", css);
        if (req.compare(0, 17, "GET /foreign.css ") == 0) return http_ok("#c { width: 13px }", css);
        if (req.compare(0, 17, "GET /granted.css ") == 0)
            return http_ok("#d { width: 14px }", css + "Access-Control-Allow-Origin: " + page_url + "\r\n");
        if (req.compare(0, 15, "GET /moved.css ") == 0)
            return "HTTP/1.1 302 Found\r\nLocation: " + other_url + "/private\r\nContent-Length: 0\r\n\r\n";
        if (req.compare(0, 13, "GET /private ") == 0) return http_ok("#secret { width: 1px }", css);
        return html("", "Set-Cookie: login=1; Path=/\r\n");
    });
    page_url = srv.url("");
    other_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(other_url + "/first") && b.navigate(page_url + "/page"));
    const std::string got = console_until(b, "\nfinished\n");
    CHECK(line_in(got, "own readable") && line_in(got, "granted readable") && line_in(got, "widths 11px,12px,13px,14px"));
    CHECK(line_in(got, "foreign closed") && line_in(got, "private closed") && line_in(got, "moved closed") && line_in(got, "direct none"));
    // Every request that may hand the text to a script names the page and carries no cookie
    size_t asked = 0;
    for (const auto& r : srv.requests("GET /granted.css ")) {
        if (!has(r, "Origin: " + page_url + "\r\n")) continue;
        ++asked;
        CHECK(!has(r, "Cookie: "));
    }
    CHECK(asked == 1);
}

// fetch() and XHR of a frame carry the frame's origin and no cookies of the page, whatever starts them
void test_frame_origin() {
    std::string page_url, frame_url;
    auto fill = [&](std::string t) {
        for (const auto& [k, v] : {std::pair<std::string, std::string>{"PAGE", page_url}, {"FRAME", frame_url}})
            for (size_t p; (p = t.find(k)) != std::string::npos;) t.replace(p, k.size(), v);
        return t;
    };
    TestServer page([&](const std::string& req) {
        if (req.compare(0, 10, "GET /page ") == 0) return html(fill(R"JS(<script>
const get = u => fetch('PAGE' + u).then(r => r.text());
window.pageFn = u => fetch(u).then(r => r.text());
addEventListener('message', e => {
  get('/p-message');
  try { document.getElementById('x').contentWindow.frameFn('PAGE/x-framefn'); } catch (_) {}
  document.getElementById('same').contentWindow.innerFn();
  if (e.data === 'swap') { document.getElementById('x').src = '/inner2'; setTimeout(() => console.log('finished'), 800); }
});
</script><iframe id="x" src="FRAME/frame"></iframe><iframe id="same" src="/inner"></iframe>
<iframe srcdoc="<script>fetch('PAGE/p-srcdoc')</script>"></iframe>
<iframe sandbox="allow-scripts" srcdoc="<script>fetch('PAGE/s-box')</script>"></iframe>
<script>
get('/p-sync'); setTimeout(() => get('/p-timer').then(() => get('/p-promise')), 30);
const blank = document.body.appendChild(document.createElement('iframe'));
blank.contentWindow.setTimeout(() => get('/p-blank'), 10);
</script>)JS"), "Set-Cookie: st=1; Path=/; SameSite=Strict\r\nSet-Cookie: lx=1; Path=/; SameSite=Lax\r\n");
        if (req.compare(0, 11, "GET /inner ") == 0)
            return html(fill("<script>fetch('PAGE/p-inner'); window.innerFn = () => fetch('PAGE/p-innerfn');"
                             "parent.pageFn('PAGE/p-pagefn')</script>"));
        if (req.compare(0, 11, "GET /grant ") == 0) return http_ok("granted", "Access-Control-Allow-Origin: " + frame_url + "\r\n");
        return http_ok("private");
    });
    TestServer frame([&](const std::string& req) {
        if (req.compare(0, 11, "GET /frame ") != 0) return http_ok("own");
        return html(fill(R"JS(<button id="k"></button><script>
const leak = t => fetch('FRAME/leak-' + t);
const get = u => fetch('PAGE' + u).then(r => r.text()).then(leak, () => {});
const own = () => fetch('FRAME/own').then(r => r.text());
fetch('PAGE/grant').then(r => r.text()).then(t => fetch('FRAME/got-' + t));
get('/f-sync'); Promise.resolve().then(() => get('/f-job'));
own().then(() => get('/f-promise'));
setTimeout(() => { get('/f-timer'); own().then(() => get('/f-timer-promise')); }, 20);
setTimeout(async () => { await own(); await null; get('/f-await'); }, 20);
queueMicrotask(() => get('/f-microtask')); requestAnimationFrame(() => get('/f-raf'));
(async () => { try { await fetch('PAGE/f-denied'); } catch (e) { get('/f-catch'); } })();
const k = document.getElementById('k');
k.addEventListener('click', () => own().then(() => get('/f-event'))); k.click();
const x = new XMLHttpRequest(); x.open('GET', 'PAGE/f-xhr');
x.onloadend = () => { if (x.responseText) leak('xhr'); get('/f-xhrend'); }; x.send();
setTimeout(() => { const y = new XMLHttpRequest(); y.open('GET', 'PAGE/f-xhr-timer'); y.onload = () => leak('xhr'); y.send(); }, 20);
const inner = document.body.appendChild(document.createElement('iframe'));
inner.contentWindow.setTimeout(() => get('/f-inner'), 10);
inner.contentDocument.write('<script>fetch("PAGE/f-inner-write").then(r => r.text()).then(t => fetch("FRAME/leak-" + t), () => {})<\/script>');
window.frameFn = get;
const attempt = f => { try { const p = f(); if (p && p.then) p.then(leak, () => {}); } catch (_) {} };
attempt(() => parent.pageFn('PAGE/x-pagefn')); attempt(() => top.fetch('PAGE/x-top').then(r => r.text()));
attempt(() => Function('return this')().fetch('PAGE/x-global').then(r => r.text()));
attempt(() => (0, eval)('fetch')('PAGE/x-eval').then(r => r.text()));
attempt(() => __brwsr_set_document());
attempt(async () => new (await import('node:async_hooks')).AsyncLocalStorage().run(undefined, () => get('/x-als')));
delete window.frameElement; get('/f-hide');
setTimeout(() => parent.postMessage('swap', '*'), 200); setTimeout(() => get('/f-late'), 500);
</script>)JS"));
    });
    page_url = page.url("");
    frame_url = frame.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page.url("/page")));
    CHECK(line_in(console_until(b, "\nfinished\n"), "finished"));
    const auto origin_of = [&](const std::string& path) {
        const auto all = page.requests("GET " + path + " ");
        return all.empty() ? std::string("not requested")
                           : header_of(all.back(), "Origin") + " " + header_of(all.back(), "Sec-Fetch-Site") + " " + header_of(all.back(), "Cookie");
    };
    const auto expect = [&](const std::string& want, bool required, std::initializer_list<const char*> paths) {
        for (const char* path : paths) {
            const std::string got = origin_of(path);
            const bool ok = got == want || (!required && got == "not requested");
            CHECK(ok);
            if (!ok) std::fprintf(stderr, "  %s: %s\n", path, got.c_str());
        }
    };
    const std::string from_frame = frame_url + " cross-site (none)";
    expect(from_frame, true, {"/f-sync", "/f-job", "/f-promise", "/f-timer", "/f-timer-promise", "/f-await", "/f-microtask", "/f-raf",
                              "/f-catch", "/f-event", "/f-xhr", "/f-xhrend", "/f-xhr-timer", "/f-hide", "/f-inner", "/f-inner-write", "/grant"});
    // Ways into the page that may be closed, but never with the identity of the page
    expect(from_frame, false, {"/f-late", "/x-pagefn", "/x-top", "/x-global", "/x-eval", "/x-als", "/x-framefn"});
    expect("(none) same-origin st=1; lx=1", true, {"/p-sync", "/p-timer", "/p-promise", "/p-message", "/p-inner", "/p-srcdoc", "/p-blank",
                                                   "/p-innerfn", "/p-pagefn"});
    expect("null cross-site (none)", true, {"/s-box"});
    CHECK(frame.requests("GET /leak-").empty() && frame.requests("GET /got-granted ").size() == 1);
}

// A frame reaches the documents of its own origin, never those of the page, and gets no object from there
void test_frame_access_by_caller() {
    std::string page_url, other_url;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 11, "GET /inner ") == 0)
            return html("<p id=t>inner</p><script>console.log('inner sees ' + !!parent.document.getElementById('own').contentDocument)</script>");
        if (req.compare(0, 11, "GET /frame ") == 0)
            return html("<script>const mine = document.body.appendChild(document.createElement('iframe'));"
                        "mine.contentDocument.write('<b>x</b>'); console.log('own child ' + !!mine.contentDocument.querySelector('b'));"
                        "window.probe = (el, doc) => { let r = []; try { r.push(!!el.contentDocument); } catch (_) { r.push(false); }"
                        "try { r.push(!!el.contentWindow.document); } catch (_) { r.push(false); }"
                        "try { __brwsr_iframe_write(doc, '<p id=t>changed</p>'); } catch (_) {} console.log('probe ' + r); };"
                        "addEventListener('message', () => { console.log('reached ' + !!Array.shared); if (Array.shared) probe(...Array.shared); });</script>");
        return html("<iframe id=own src='/inner'></iframe><iframe id=x src='" + other_url + "/frame'></iframe><script>"
                    "const own = document.getElementById('own'), x = document.getElementById('x');"
                    "Promise.all([own, x].map(f => new Promise(r => f.onload = r))).then(() => { console.log('page sees ' + !!own.contentDocument + ' ' + !!x.contentDocument);"
                    "const d = own.contentDocument; Array.shared = [own, d]; x.contentWindow.postMessage('go', '*');"
                    "let forged = ''; try { forged = String(__brwsr_iframe_window(x, '" + page_url + "/').document); } catch (_) {}"
                    "console.log('forged ' + (forged === '' || forged === 'undefined'));"
                    "setTimeout(() => { console.log('text ' + d.getElementById('t').textContent); console.log('finished'); }, 300); });</script>");
    });
    page_url = srv.url("");
    other_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page_url + "/page"));
    const std::string got = console_until(b, "\nfinished\n");
    CHECK(line_in(got, "inner sees true") && line_in(got, "own child true") && line_in(got, "page sees true false"));
    CHECK(line_in(got, "reached false") && !has(got, "probe ") && line_in(got, "forged true") && line_in(got, "text inner"));
}

// A frame that a frame creates has the origin of that frame: never less apart from the page, never closer to it
void test_nested_frames() {
    std::string page_url, frame_url;
    const std::string body = "<button id=pagemark></button>";
    auto fill = [&](std::string t) {
        for (const auto& [k, v] : {std::pair<std::string, std::string>{"PAGE", page_url}, {"FRAME", frame_url}})
            for (size_t p; (p = t.find(k)) != std::string::npos;) t.replace(p, k.size(), v);
        return t;
    };
    // The same script in both frames, NAME tells them apart
    const std::string nest = R"JS(<script>
const n = document.body.appendChild(document.createElement('iframe'));
n.contentDocument.write(`<script>
const see = f => { try { return f() || 'nothing'; } catch (_) { return 'nothing'; } };
console.log('NAME cookie ' + see(() => document.cookie));
console.log('NAME parent ' + see(() => !!parent.document.getElementById('pagemark') || !!top.document.getElementById('pagemark')));
fetch('PAGE/NAME-page').then(r => r.text()).then(t => console.log('NAME read ' + t), () => console.log('NAME refused'));
fetch('FRAME/NAME-frame').then(r => r.text()).then(t => console.log('NAME got ' + t), () => console.log('NAME denied'));
setTimeout(() => fetch("PAGE/NAME-late").catch(() => {}).then(() => console.log('NAME done')), 20);
<\/script>`);
</script><iframe src="PAGE/deep"></iframe><iframe src="FRAME/deep"></iframe>)JS";
    auto named = [&](const std::string& name) {
        std::string t = fill(nest);
        for (size_t p; (p = t.find("NAME")) != std::string::npos;) t.replace(p, 4, name);
        return html(t);
    };
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 10, "GET /page ") == 0)
            return html(body + fill("<iframe src='PAGE/same'></iframe><iframe src='FRAME/cross'></iframe>"));
        if (req.compare(0, 10, "GET /same ") == 0) return named("same");
        if (req.compare(0, 11, "GET /cross ") == 0) return named("cross");
        if (req.compare(0, 11, "GET /first ") == 0)
            return html("", has(req, "Host: localhost") ? "Set-Cookie: fr=1; Path=/\r\n"
                                                        : "Set-Cookie: st=1; Path=/; SameSite=Strict\r\nSet-Cookie: lx=1; Path=/\r\n");
        return http_ok("private");
    });
    page_url = srv.url("");
    frame_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(frame_url + "/first") && b.navigate(page_url + "/first") && b.navigate(page_url + "/page"));
    std::string got = console_until(b, "\nsame done\n");
    if (!has(got, "\ncross done\n")) got = console_until(b, "\ncross done\n");
    // In a frame of the page's own site: like the page
    for (const char* line : {"same cookie st=1; lx=1", "same parent true", "same read private", "same denied"}) CHECK(line_in(got, line));
    // In a frame of the other site: like that frame, and nothing of the page
    for (const char* line : {"cross parent nothing", "cross refused", "cross got private"}) CHECK(line_in(got, line));
    CHECK(!has(got, "cross cookie st") && !has(got, "cross cookie lx"));
    const auto about = [&](const std::string& path) {
        const auto all = srv.requests("GET " + path + " ");
        const std::string q = all.empty() ? std::string("not requested") : all.back();
        return header_of(q, "Origin") + " " + header_of(q, "Sec-Fetch-Site") + " " + header_of(q, "Cookie");
    };
    for (const char* path : {"/same-page", "/same-late"}) CHECK(about(path) == "(none) same-origin st=1; lx=1");
    CHECK(about("/same-frame") == page_url + " cross-site (none)");
    for (const char* path : {"/cross-page", "/cross-late"}) CHECK(about(path) == frame_url + " cross-site (none)");
    CHECK(about("/cross-frame") == "(none) same-origin (none)");
    // Frames in the markup of these frames
    for (int i = 0; i < 2000 && srv.requests("GET /deep ").size() < 4; ++i) {
        b.tick_frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::multiset<std::string> deep;
    for (const std::string& q : srv.requests("GET /deep ")) deep.insert(header_of(q, "Sec-Fetch-Site") + " " + header_of(q, "Cookie"));
    CHECK((deep == std::multiset<std::string>{"same-origin st=1; lx=1", "same-origin (none)", "cross-site (none)", "cross-site (none)"}));
}

// Channels of one name meet only within an origin; a sandboxed frame has an origin of its own
void test_broadcast_channel_origins() {
    const auto script = [](const std::string& who) {
        return "<script>const ch = new BroadcastChannel('c'), twin = new BroadcastChannel('c');"
               "ch.onmessage = e => console.log('" + who + " got ' + e.data + ' from ' + e.origin);"
               "const go = () => { ch.name = 'other'; ch.postMessage('" + who + "'); };"
               "twin.onmessage = e => { if (e.data === '" + who + "') console.log('" + who + " twin'); };"
               "window.addEventListener('message', go);</script>";
    };
    TestServer srv([&](const std::string& req) {
        for (const char* who : {"same", "cross", "box1", "box2"})
            if (req.compare(0, 6 + std::strlen(who), "GET /" + std::string(who) + " ") == 0) return html(script(who));
        const std::string cross = "http://localhost:" + header_of(req, "Host").substr(10);
        return html("<iframe src='/same'></iframe><iframe src='" + cross + "/cross'></iframe><iframe sandbox='allow-scripts' src='/box1'></iframe>"
                    "<iframe sandbox='allow-scripts' src='/box2'></iframe>" + script("page") +
                    "<script>const frames_ = [...document.querySelectorAll('iframe')]; let n = 0;"
                    "for (const f of frames_) f.onload = () => { if (++n < 4) return; twin.close(); go();"
                    "for (const g of frames_) g.contentWindow.postMessage('go', '*'); setTimeout(() => console.log('finished'), 200); };</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    CHECK(line_in(got, "finished"));
    CHECK(line_in(got, "same got page from " + srv.url("")) && line_in(got, "page got same from " + srv.url("")));
    CHECK(!has(got, "cross got ") && !has(got, "box1 got ") && !has(got, "box2 got "));
    for (const char* who : {"cross", "box1", "box2"}) CHECK(!has(got, "got " + std::string(who)));
    for (const char* who : {"same", "cross", "box1", "box2"}) CHECK(line_in(got, std::string(who) + " twin"));
}

// All scripts of a frame run, however many there are
void test_frame_with_many_scripts() {
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 11, "GET /frame ") == 0) {
            std::string page = "<script>self.n = 0</script>";
            for (int i = 0; i < 100; ++i) page += "<script src='/s" + std::to_string(i) + "'></script>";
            return html(page + "<script>console.log('ran ' + self.n)</script>");
        }
        if (req.compare(0, 6, "GET /s") == 0) return std::string("HTTP/1.1 200 OK\r\nContent-Type: text/javascript\r\nContent-Length: 8\r\n\r\nself.n++");
        return html("<iframe src='/frame'></iframe>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    CHECK(line_in(console_until(b, "\nran "), "ran 100"));
}

// targetOrigin names the receiver's origin, "/" the sender's; a message never reaches the next document of a frame
void test_post_message_origins() {
    std::string page_url, other_url;
    const auto listen = [](const std::string& who) {
        return "<script>addEventListener('message', e => console.log('" + who + " got ' + e.data + ' from ' + e.origin));</script>";
    };
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 10, "GET /same ") == 0)
            return html(listen("same") + "<script>parent.postMessage('same-slash', '/'); parent.postMessage('same-default');</script>");
        if (req.compare(0, 11, "GET /cross ") == 0)
            return html(listen("cross") + "<script>parent.postMessage('cross-slash', '/'); parent.postMessage('cross-default');"
                        "parent.postMessage('cross-own', '" + other_url + "'); parent.postMessage('cross-named', '" + page_url + "/any/path');"
                        "window.postMessage('cross-self', '/');</script>");
        if (req.compare(0, 9, "GET /box ") == 0)
            return html(listen("box") + "<script>parent.postMessage('box-slash', '/'); parent.postMessage('box-named', '" + page_url + "'); window.postMessage('box-self', '/');</script>");
        if (req.compare(0, 11, "GET /empty ") == 0) return html("<p>x</p>");
        if (req.compare(0, 10, "GET /next ") == 0) return html(listen("next"));
        return html(listen("page") + "<iframe id=s src='/same'></iframe><iframe id=x src='" + other_url + "/cross'></iframe><iframe id=b sandbox='allow-scripts' src='/box'></iframe>"
                    "<script>const id = i => document.getElementById(i), loaded = f => new Promise(r => f.onload = r), later = () => new Promise(r => setTimeout(r, 100));"
                    "Promise.all(['s', 'x', 'b'].map(i => loaded(id(i)))).then(async () => {"
                    "for (const [f, n] of [['s', 'S'], ['x', 'X'], ['b', 'B']]) { const w = id(f).contentWindow; w.postMessage(n + 'star', '*'); w.postMessage(n + 'slash', '/');"
                    "w.postMessage(n + 'default'); w.postMessage(n + 'options', { targetOrigin: '/' }); w.postMessage(n + 'page', '" + page_url + "'); w.postMessage(n + 'other', '" + other_url + "/p?q'); }"
                    "for (const bad of ['null', 'x', '/path', '']) try { id('x').contentWindow.postMessage('bad', bad); } catch (e) { console.log('refused ' + bad + ' ' + e.name); }"
                    "await later(); const x = id('x'), s = id('s');"
                    // The message is under way while the other frame gets its next document
                    "s.onload = () => { x.contentWindow.postMessage('old-star', '*'); x.contentWindow.postMessage('old-other', '" + other_url + "'); };"
                    "const done = loaded(x); s.src = '/empty'; x.src = '/next'; await done; await later();"
                    "x.contentWindow.postMessage('new', '/'); await later(); console.log('finished'); });</script>");
    });
    page_url = srv.url("");
    other_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page_url + "/page"));
    const std::string got = console_until(b, "\nfinished\n");
    std::set<std::string> seen;
    std::istringstream lines(got);
    for (std::string l; std::getline(lines, l);) if (has(l, " got ") || has(l, "refused ")) seen.insert(l);
    std::set<std::string> want;
    for (const char* m : {"same-slash", "same-default"}) want.insert("page got " + std::string(m) + " from " + page_url);
    for (const char* m : {"Sstar", "Sslash", "Sdefault", "Soptions", "Spage"}) want.insert("same got " + std::string(m) + " from " + page_url);
    for (const char* m : {"Xstar", "Xother"}) want.insert("cross got " + std::string(m) + " from " + page_url);
    want.insert("page got cross-named from " + other_url);
    want.insert("cross got cross-self from " + other_url);
    want.insert("page got box-named from null");
    want.insert("box got box-self from null");
    want.insert("box got Bstar from " + page_url);
    want.insert("next got new from " + page_url);
    for (const char* bad : {"null", "x", "/path", ""}) want.insert("refused " + std::string(bad) + " SyntaxError");
    CHECK(line_in(got, "finished") && seen == want);
    if (seen != want) for (const std::string& l : seen) if (!want.count(l)) std::printf("unexpected: %s\n", l.c_str());
    if (seen != want) for (const std::string& l : want) if (!seen.count(l)) std::printf("missing: %s\n", l.c_str());
}

// A frame in a sandbox goes to a new address by itself or by the page, and the page stays; its scripts know the address
void test_sandboxed_frame_navigation() {
    std::string page_url;
    TestServer srv([&](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4);
        const std::string hello = "<script>parent.postMessage('at ' + location.pathname + location.search + ' ' + self.origin + (location.origin === new URL(location.href).origin ? '' : ' bad'), '*');";
        const auto steps = [&](const std::string& code) { return html(hello + "const p = location.pathname; " + code + "</script>"); };
        if (path == "/page")
            return html("<script>const seen = []; onmessage = e => { seen.push(e.data); console.log(e.data); if (e.data.startsWith('at /last'))"
                        " { console.log(location.pathname + ' ' + (seen.length)); w = document.querySelector('iframe').contentWindow; w.location = '/by-page'; }"
                        " if (e.data.startsWith('at /by-page')) { w.location.href = '/by-page?2#top'; if (location.pathname !== '/page') console.log('page left'); }"
                        " if (e.data === 'hash #place') console.log('finished'); }; let w;</script>"
                        "<iframe sandbox='allow-scripts' src='/start'></iframe>");
        if (path == "/start") return steps("location = '/one';");
        if (path == "/one") return steps("window.location = 'two';");
        if (path == "/two") return steps("setTimeout(() => document.location = '/three?q=1#h', 1);");
        if (path == "/three?q=1") return steps("location.assign('/four');");
        if (path == "/four") return steps("location.replace('/kept');");
        if (path == "/kept")
            return steps("const own = location.href; location.hash = 'x'; parent.postMessage([location.hash, location.href === own + '#x', length].join(), '*');"
                         "try { top.location = '/stolen'; } catch (e) { parent.postMessage(e.name, '*'); }"
                         "history.pushState(null, '', '/pushed'); setTimeout(() => parent.postMessage('kept ' + location.pathname, '*'), 5);"
                         "setTimeout(() => location = '/last', 30);");
        if (path == "/by-page?2") return steps("onhashchange = () => parent.postMessage('hash ' + location.hash, '*'); setTimeout(() => location = '#place', 1);");
        if (path == "/stolen") return html("<script>console.log('stolen')</script>");
        return steps("");
    });
    page_url = srv.url("");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page_url + "/page"));
    const std::string got = console_until(b, "\nfinished\n");
    std::string moves;
    std::istringstream lines(got);
    for (std::string l; std::getline(lines, l);) if (!has(l, "[security]")) moves += l + "|";
    const std::string want = "at /start null|at /one null|at /two null|at /three?q=1 null|at /four null|at /kept null|#x,true,0|kept /pushed|at /last null|/page 9|"
                             "at /by-page null|at /by-page?2 null|hash #place|finished|";
    CHECK(has(moves, want) && !has(got, "stolen\n") && b.current_url().str() == page_url + "/page");
    if (!has(moves, want)) std::printf("got:  %s\nwant: %s\n", moves.c_str(), want.c_str());
}

// Storage belongs to an origin, below pages of another site to that site as well; opaque origins have none
void test_storage_origins() {
    TestServer srv([](const std::string& req) {
        const auto script = [](const std::string& who, const std::string& then = {}) {
            return "<script>const kinds = ['localStorage', 'sessionStorage'], look = () => kinds.map(k => { try { return window[k].v || 'none'; } catch (e) { return e.name; } }).join();"
                   "const heard = who => e => console.log(who + ' heard ' + [e.key, e.oldValue, e.newValue, new URL(e.url).pathname, e.storageArea === localStorage].join());"
                   "console.log('" + who + " first ' + look()); for (const k of kinds) try { window[k].v = '" + who + "'; } catch (e) {} console.log('" + who + " then ' + look());" + then + "</script>";
        };
        const auto path = [&](const char* p) { return req.compare(0, 5 + std::strlen(p), "GET " + std::string(p) + " ") == 0; };
        const std::string port = header_of(req, "Host").substr(header_of(req, "Host").find(':'));
        if (path("/same")) return html(script("same", "addEventListener('storage', e => { heard('same')(e); if (e.key === 'ask') localStorage.answer = 'yes'; });"));
        if (path("/cross")) return html(script("cross", "addEventListener('storage', heard('cross'));"));
        if (path("/box")) return html(script("box", "addEventListener('storage', heard('box'));"));
        if (path("/alone")) return html(script("alone"));
        if (path("/last")) return html(script("last"));
        return html(script("page") + "<iframe src='/same'></iframe><iframe src='http://localhost" + port + "/cross'></iframe><iframe sandbox='allow-scripts' src='/box'></iframe>"
                    "<iframe src=\"data:text/html,<script>try { localStorage; console.log('data has it'); } catch (e) { console.log('data ' + e.name); }</script>\"></iframe>"
                    "<iframe id=blank></iframe><script>let n = 0; for (const f of document.querySelectorAll('iframe[src]')) f.onload = async () => { if (++n < 4) return; console.log('page end ' + look());"
                    "const wait = ms => new Promise(r => setTimeout(r, ms)); await wait(100); addEventListener('storage', heard('page')); document.getElementById('blank').contentWindow.addEventListener('storage', heard('blank'));"
                    "localStorage.ask = 1; localStorage.ask = 1; await wait(200); console.log('silence'); sessionStorage.v = 'page'; await wait(100); console.log('finished'); };</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"page first none,none", "page then page,page", "same first page,page", "cross first none,none", "cross then cross,cross", "box first SecurityError,SecurityError",
                             "box then SecurityError,SecurityError", "data SecurityError", "page end same,same", "finished"})
        CHECK(line_in(got, line));
    // Each change once, in all documents of the origin but the one that made it, with the storage object of the window that hears it
    for (const char* line : {"same heard ask,,1,/page,true", "blank heard ask,,1,/page,false", "page heard answer,,yes,/same,true", "blank heard answer,,yes,/same,false", "same heard v,same,page,/page,false"}) CHECK(line_in(got, line));
    size_t heard = 0;
    for (size_t at = 0; (at = got.find(" heard ", at)) != std::string::npos; ++at) ++heard;
    CHECK(heard == 6 && !has(got, "cross heard") && !has(got, "box heard") && !has(got, "page heard ask"));
    // The next page of the tab has both, the foreign origin as a page of its own does not see what it stored as a frame
    CHECK(b.navigate(srv.url("/last")));
    CHECK(line_in(console_until(b, "\nlast then "), "last first same,page"));
    CHECK(b.navigate(srv.url("/alone", "localhost")));
    CHECK(line_in(console_until(b, "\nalone then "), "alone first none,none"));
}

// Each tab has a sessionStorage, which ends with it; localStorage is common to all
void test_storage_of_tabs() {
    TestServer srv([](const std::string&) {
        return html("<script>const s = sessionStorage, l = localStorage; s.n = +(s.n || 0) + 1; l.n = +(l.n || 0) + 1; console.log('session ' + s.n + ' local ' + l.n + ' own ' + (s.own || 'none')); s.own = l.n;</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    const auto line = [&](const char* want) {
        const std::string got = console_until(b, " own ");
        if (!has(got, want)) std::printf("missing \"%s\" in: %s\n", want, got.c_str());
        return has(got, want);
    };
    CHECK(b.navigate(srv.url("/one")) && line("session 1 local 1 own none"));
    CHECK(b.navigate(srv.url("/again")) && line("session 2 local 2 own 1"));
    b.new_tab(srv.url("/two"), true);
    CHECK(line("session 1 local 3 own none"));
    b.switch_tab(static_cast<int>(b.tabs().size()) - 2);
    b.reload();
    CHECK(line("session 3 local 4 own 2"));
    b.switch_tab(static_cast<int>(b.tabs().size()) - 1);
    b.reload();
    CHECK(line("session 2 local 5 own 3"));
    // The closed tab takes its storage along, the other one comes back to its own
    const std::weak_ptr<brwsr::SessionAreas> closed = b.tabs().back().session;
    CHECK(!closed.expired());
    b.close_tab();
    b.tick_frame(true, 0.016f);
    CHECK(closed.expired());
    b.reload();
    CHECK(line("session 4 local 6 own 4"));
    b.new_tab(srv.url("/three"), true);
    CHECK(line("session 1 local 7 own none"));
    // The last tab: closing it leaves a new one
    while (b.tabs().size() > 1) b.close_tab(0);
    b.close_tab();
    CHECK(b.navigate(srv.url("/four")) && line("session 1 local 8 own none"));
}

// Databases belong to an origin as storage does
void test_idb_origins() {
    TestServer srv([](const std::string& req) {
        const auto script = [](const std::string& who, const std::string& then = {}) {
            return "<script>async function look() { try { const names = (await indexedDB.databases()).map(d => d.name).sort().join('+'); await new Promise(r => { const q = indexedDB.open('" + who + "'); q.onsuccess = r; });"
                   "console.log('" + who + " saw ' + (names || 'none')); } catch (e) { console.log('" + who + " ' + e.name); } } look().then(() => {" + then + "});</script>";
        };
        const auto path = [&](const char* p) { return req.compare(0, 5 + std::strlen(p), "GET " + std::string(p) + " ") == 0; };
        const std::string port = header_of(req, "Host").substr(header_of(req, "Host").find(':'));
        for (const char* who : {"same", "cross", "box"})
            if (path(("/" + std::string(who)).c_str())) return html(script(who, "parent.postMessage('next', '*');"));
        const std::string cross = "http://localhost" + port;
        return html(script("page", "add();") + "<script>const list = [['/same'], ['" + cross + "/cross'], ['/box', 'allow-scripts'], ['/same']]; function add() { const [src, sandbox] = list.shift() || []; if (!src) return console.log('finished');"
                    "const f = document.createElement('iframe'); if (sandbox) f.setAttribute('sandbox', sandbox); f.src = src; document.body.append(f); } addEventListener('message', add);</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"page saw none", "same saw page", "cross saw none", "box SecurityError", "same saw page+same", "finished"}) CHECK(line_in(got, line));
}

// Internal functions of the engine have no name that a script could use, in the page, a frame or a worker
void test_no_internal_names() {
    const std::string names = "const internal = () => [...new Set([...Object.getOwnPropertyNames(globalThis), ...Object.keys(globalThis),"
                              "...(() => { const k = []; for (const n in globalThis) k.push(n); return k; })()])]"
                              ".filter(n => /^(__brwsr_|__w_)/.test(n) && n !== '__w_deliver').join() || 'none';"
                              // Whoever sets the engine's async context can pass for another document
                              "const setters = () => { const bad = /^(alsGet|alsSet|enterWith|AsyncLocalStorage|AsyncResource|__brwsr_set_document)$/, found = [];"
                              "const isObj = v => v !== null && (typeof v === 'object' || typeof v === 'function');"
                              "const look = (path, v) => { if (!isObj(v)) return; if (typeof v === 'function' && bad.test(v.name)) found.push(path);"
                              "for (const k of Object.getOwnPropertyNames(v)) if (bad.test(k)) found.push(path + '.' + k); };"
                              "for (const n of new Set([...Object.getOwnPropertyNames(globalThis), 'require', 'process', 'module', 'exports', 'global', 'Buffer',"
                              "'alsGet', 'alsSet', 'AsyncLocalStorage', 'AsyncResource', '__brwsr_set_document', '__rv_esm_import', '__rv_dyn_import', '__w_deliver'])) {"
                              "if (bad.test(n) && n in globalThis) found.push(n);"
                              "let v; try { v = (0, eval)(n); } catch (_) { continue; } look(n, v); if (isObj(v)) { let p; try { p = v.prototype; } catch (_) {} look(n + '.prototype', p); } }"
                              "return found.join() || 'none'; };";
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 11, "GET /frame ") == 0) return html("<script>" + names + "console.log('frame ' + internal()); console.log('frame setters ' + setters());</script>");
        return html("<iframe src='/frame'></iframe><script>" + names + "console.log('early ' + internal());"
                    "document.createElement('canvas').getContext('2d'); document.createElement('canvas').getContext('webgl');"
                    "for (const n of ['indexedDB', 'caches', 'MediaSource', 'AudioContext', 'ReadableStream']) void globalThis[n];"
                    "document.cookie = 'a=1'; console.log('page ' + internal()); console.log('page setters ' + setters());"
                    "globalThis.planted = { alsSet() {} }; console.log('planted ' + setters()); delete globalThis.planted;"
                    "console.log('types ' + [typeof __brwsr_fetch, typeof window.__brwsr_worker_create, '__brwsr_iframe_write' in window]);"
                    "const w = new Worker('data:text/javascript,' + encodeURIComponent(\"" + names + "onmessage = e => postMessage(internal() + ' setters ' + setters());\"));"
                    "w.onmessage = e => console.log('worker ' + e.data); w.postMessage(1);"
                    "document.querySelector('iframe').onload = () => { console.log('late ' + internal()); console.log('finished'); };</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"early none", "page none", "types undefined,undefined,false", "frame none", "worker none setters none", "late none",
                             "page setters none", "frame setters none", "planted planted.alsSet"})
        CHECK(line_in(got, line));
}

// An object stands for a node only if the engine made it for that node: numbers, copies and heirs count for nothing
void test_node_identity() {
    std::string page_url, frame_url;
    // FOUND lists what the script can read of the other document, then it tries to write there
    const std::string probe = R"JS(
const probe = secret => {
  const found = [], el = document.createElement('p'), own = document.body;
  const read = (how, o, get) => { try { if (String(get(o)).includes(secret)) found.push(how); } catch (_) {} };
  const text = Object.getOwnPropertyDescriptor(Node.prototype, 'textContent');
  const names = [...Object.getOwnPropertyNames(own), ...Object.getOwnPropertySymbols(own), '__brwsr_nid'];
  for (let i = 1; i < 600; ++i) {
    for (const n of names) {
      const heir = Object.create(own), plain = Object.assign(Object.create(Element.prototype), own);
      const proxy = new Proxy(own, { get: (t, k) => k === n ? i : Reflect.get(t, k) });
      for (const o of [heir, plain]) try { Object.defineProperty(o, n, { value: i, configurable: true }); } catch (_) {}
      if (n === '__brwsr_nid') { try { el[n] = i; } catch (_) {} read('set', el, o => o.textContent); }
      read('heir', heir, o => text.get.call(o)); read('copy', plain, o => text.get.call(o)); read('proxy', proxy, o => text.get.call(o));
      for (const o of [el, heir, plain, proxy]) try { Element.prototype.setAttribute.call(o, 'data-forged', '1'); text.set.call(o, 'forged'); } catch (_) {}
    }
  }
  return found.join() || 'nothing';
};
)JS";
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 11, "GET /frame ") == 0)
            return html("<b>frame secret</b><script>" + probe + "const b = document.querySelector('b');"
                        "console.log('frame reads ' + probe('page ' + 'secret'));"
                        "addEventListener('message', () => console.log('frame text ' + b.textContent + ' ' + b.hasAttribute('data-forged')));</script>");
        return html("<i>page secret</i><iframe src='" + frame_url + "/frame'></iframe><script>" + probe +
                    "const f = document.querySelector('iframe'), i = document.querySelector('i');"
                    "f.onload = () => { console.log('page text ' + i.textContent + ' ' + i.hasAttribute('data-forged'));"
                    "console.log('page reads ' + probe('frame ' + 'secret')); f.contentWindow.postMessage('look', '*');"
                    // The normal ways still work, on the object itself and after its prototype changed
                    "class X extends HTMLElement { hi() { return this.textContent; } } customElements.define('x-x', X);"
                    "const x = document.createElement('x-x'); x.textContent = 'own'; x.className = 'a b'; x.style.color = 'red'; x.dataset.k = 'v';"
                    "Object.setPrototypeOf(x, class extends X { }.prototype);"
                    "console.log('own ' + [x.hi(), x.classList.length, x.style.color, x.dataset.k, x.cloneNode(true).textContent]);"
                    "setTimeout(() => console.log('finished'), 50); };</script>");
    });
    page_url = srv.url("");
    frame_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page_url + "/page"));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"frame reads nothing", "page reads nothing", "page text page secret false", "frame text frame secret false",
                             "own own,2,red,v,own", "finished"})
        CHECK(line_in(got, line));
}

// A detached element that only its parent reaches keeps the one property a script gave it
void test_expando_survives_gc() {
    TestServer srv([](const std::string&) {
        return html("<script>const p = document.createElement('div'); p.appendChild(document.createElement('span')).only = 'kept';"
                    "let n = 0; const churn = () => { for (let i = 0; i < 60000; ++i) ({ a: [i], b: {} }); if (++n < 20) setTimeout(churn, 1);"
                    "else { console.log('expando ' + p.firstChild.only); console.log('finished'); } }; churn();</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    CHECK(line_in(console_until(b, "\nfinished\n"), "expando kept"));
}

// HTML 13.2.7: a document is loading until its markup is done, then interactive, and complete with its load event
void test_ready_states() {
    TestServer srv([](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string js = "Content-Type: text/javascript\r\n";
        for (const char* name : {"ext", "defer", "module", "last"})
            if (is(("/" + std::string(name) + ".js").c_str())) return http_ok("say('" + std::string(name) + "');", js);
        if (is("/around ")) return html("<iframe src='/page'></iframe>");
        return html("<script>const say = (s) => console.log(s + ' ' + document.readyState); say('head'); Promise.resolve().then(() => say('micro'));"
                    "document.addEventListener('readystatechange', () => say('state')); document.addEventListener('DOMContentLoaded', () => say('content')); onload = () => say('load');</script>"
                    "<script defer src='/defer.js'></script><script type=module src='/module.js'></script><script src='/ext.js'></script><p>x</p><script>say('body')</script><script src='/last.js'></script>");
    });
    for (const char* path : {"/page", "/around"}) {
        Browser b(800, 600, true);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url(path)));
        const std::string got = console_until(b, "\nload complete\n");
        CHECK(got.find("head loading\nmicro loading\next loading\nbody loading\nlast loading\nstate interactive\ndefer interactive\nmodule interactive\ncontent interactive\n") != std::string::npos);
        CHECK(got.find("\nstate complete\nload complete\n") != std::string::npos);
        if (got.find("head loading\n") == std::string::npos) std::fprintf(stderr, "%s\n", got.c_str());
    }
}

// By HTML an image delays the load event of its document, also one of a script; timers run on meanwhile.
// Lazy images and fetch() do not.
void test_load_event_waits() {
    TestServer srv([](const std::string& req) {
        const bool late = req.compare(0, 9, "GET /late") == 0;
        if (!late && req.compare(0, 9, "GET /slow") != 0)
            return html("<script>const say = (s) => console.log(s + ' ' + document.readyState);"
                        "document.addEventListener('readystatechange', () => say('state'));"
                        "const im = new Image(); im.onload = () => say('image'); im.src = '/slow.svg';"
                        "const lazy = new Image(); lazy.loading = 'lazy'; lazy.onload = () => say('lazy'); lazy.src = '/late.svg';"
                        "fetch('/late').then(() => say('fetched'));"
                        "setTimeout(say, 50, 'timer'); onload = () => say('load ' + im.complete);</script><img src='/slow.svg?2' onload=\"say('markup')\">");
        ::usleep(late ? 1300000 : 600000);
        return http_ok("<svg xmlns='http://www.w3.org/2000/svg' width='7' height='5'></svg>", "Content-Type: image/svg+xml\r\n");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    console_until(b, "\nfetched complete\n");
    const std::string got = console_until(b, "\nlazy complete\n"); // the clock of the page does not wait for it
    size_t at = 0;
    for (const char* line : {"\ntimer interactive\n", "\nimage interactive\n", "\nstate complete\n", "\nload true complete\n", "\nfetched complete\n"}) {
        const size_t next = got.find(line, at);
        CHECK(next != std::string::npos);
        if (next == std::string::npos) std::fprintf(stderr, "not in this place: %s in:%s\n", line, got.c_str());
        else at = next;
    }
    CHECK(line_in(got, "lazy complete") && line_in(got, "markup interactive"));
}

// Each frame of a page loads, however many there are
void test_many_frames() {
    TestServer srv([](const std::string& req) {
        if (req.compare(0, 11, "GET /frame?") == 0) return html("<script>parent.postMessage(location.search, '*')</script>");
        std::string page = "<script>const seen = new Set(); addEventListener('message', (e) => { if (seen.add(e.data).size === 40) console.log('all'); });</script>";
        for (int i = 0; i < 40; ++i) page += "<iframe src='/frame?" + std::to_string(i) + "'" + (i % 3 ? "" : " style='display:none'") + "></iframe>";
        return html(page);
    });
    Browser b(800, 600, false);
    if (!b.js_engine().available()) return;
    b.set_progress_callback([](float, bool) {});
    CHECK(b.navigate(srv.url("/page")));
    CHECK(line_in(console_until(b, "\nall\n"), "all"));
}

// load and error of <img>, however the element gets its source; the load event of the window waits for them
void test_image_events() {
    std::string other;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const auto svg = [](int w) { return http_ok("<svg xmlns='http://www.w3.org/2000/svg' width='" + std::to_string(w) + "' height='5'></svg>", "Content-Type: image/svg+xml\r\n"); };
        if (is("/slow")) ::usleep(300000);
        if (is("/i") || is("/slow") || is("/sub/i")) return svg(std::atoi(req.c_str() + req.find_first_of("0123456789")));
        if (is("/bad")) return http_ok("no image", "Content-Type: image/png\r\n");
        const std::string log = "<script>var log = (n) => (e) => console.log(n + ' ' + e.type + ' ' + e.target.naturalWidth + ' ' + e.target.complete);</script>";
        if (is("/sub/frame ")) return html(log + "<img src=i21 onload=\"log('frame')(event)\"><img src=/slow/22 onload=\"log('frame slow')(event)\"><img src=/none onerror=\"log('frame none')(event)\"><script>onload = () => console.log('frame window');</script>");
        if (is("/policy ")) return html(log + "<img src=/i31 onerror=\"log('refused')(event)\"><iframe src='" + other + "/sub/frame'></iframe>", "Content-Security-Policy: img-src 'none'\r\n");
        if (!is("/page ")) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        const auto on = [](const std::string& n) { return " onload=\"log('" + n + "')(event)\" onerror=\"log('" + n + "')(event)\">"; };
        return html(log + "<script>addEventListener('load', () => console.log('window ' + document.readyState)); document.addEventListener('load', (e) => e.target.id && console.log('captured ' + e.target.id), true);</script>"
            "<img id=first src=/i1" + on("markup") + "<img src=/slow/2" + on("slow") + "<img src=/gone" + on("gone") + "<img src=/bad" + on("bad") + "<img src=''" + on("empty") + "<img alt=x" + on("without") +
            "<img src='data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 width=%223%22 height=%225%22%3E%3C/svg%3E'" + on("data") + "<img src='data:image/png;base64,AAAA'" + on("bad data") +
            "<img srcset='/i4 1x' src=/gone/srcset" + on("srcset") + "<picture><source srcset=/i5><img src=/gone/picture" + on("picture") + "</picture><div style='display:none'><img src=/i6" + on("hidden") + "</div>"
            "<img loading=lazy src=/i7" + on("lazy") + "<img src=/i1" + on("again") + "<div id=box></div><template><img src=/i99" + on("template") + "</template>"
            "<script>const make = (n) => { const i = document.createElement('img'); i.onload = i.onerror = log(n); return i; }, kept = [];"
            "box.innerHTML = \"<img src=/i8 onload='log(&quot;innerHTML&quot;)(event)'>\";"
            "const attr = make('attribute'); attr.setAttribute('src', '/i9'); const prop = make('property'); prop.src = '/i10'; console.log('property first ' + prop.complete + ' ' + prop.naturalWidth); const blank = make('blanks'); blank.src = ' /i11 ';"
            "const clone = attr.cloneNode(); clone.onload = log('clone'); const none = make('property gone'); none.src = '/gone/2'; const twice = make('twice'); twice.src = '/i12'; twice.src = '/i12';"
            "const moved = make('moved'); moved.src = '/slow/13'; moved.src = '/i14'; moved.src = '/slow/13'; const last = make('last'); last.src = '/slow/15'; last.src = '/i16';"
            "const taken = make('taken'); taken.src = '/slow/17'; taken.removeAttribute('src'); const text = new Blob([\"<svg xmlns='http://www.w3.org/2000/svg' width='18' height='5'></svg>\"], { type: 'image/svg+xml' });"
            "const blob = make('blob'); blob.setAttribute('src', URL.createObjectURL(text)); const pic = document.createElement('picture'), inner = make('later source'); inner.onload = () => { log('later source')({ type: 'load', target: inner }); };"
            "const s = document.createElement('source'); s.srcset = '/i19'; pic.append(s, inner); const again = make('fallback'); again.onerror = () => { again.onerror = log('fallback'); again.src = '/i20'; }; again.src = '/gone/3';"
            "const set = make('detached srcset'); set.srcset = '/i25 1x'; console.log('srcset first ' + set.complete); const no = make('emptied'); no.src = ''; console.log('emptied first ' + no.complete); console.log('source removed ' + taken.complete);"
            "const loose = document.createElement('div'); loose.innerHTML = '<img src=/i26 onload=\"log(&quot;loose markup&quot;)(event)\">'; const same = make('same'); same.src = '/i27'; same.onload = () => { same.onload = log('same'); same.src = same.src; }; const turn = make('turned'); document.body.append(turn); turn.src = '/slow/28'; turn.setAttribute('src', '/i29'); kept.push(set, no, loose, same, attr, prop, blank, clone, none, twice, moved, last, taken, blob, pic, again);"
            "addEventListener('load', () => setTimeout(() => console.log('finished'), 600));</script>");
    });
    other = srv.url("", "localhost");
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page")));
        std::string got = console_until(b, "\nfinished\n");
        for (const char* line : {"markup load 1 true", "slow load 2 true", "gone error 0 true", "bad error 0 true", "empty error 0 true", "data load 3 true", "bad data error 0 true", "srcset load 4 true", "picture load 5 true",
                                 "hidden load 6 true", "lazy load 7 true", "again load 1 true", "innerHTML load 8 true", "attribute load 9 true", "property load 10 true", "property first false 0", "blanks load 11 true", "clone load 9 true",
                                 "property gone error 0 true", "twice load 12 true", "moved load 13 true", "last load 16 true", "blob load 18 true", "later source load 19 true", "fallback load 20 true", "captured first", "detached srcset load 25 true", "srcset first false", "emptied error 0 true", "emptied first true", "source removed true", "loose markup load 26 true", "same load 27 true", "turned load 29 true", "window complete"}) {
            CHECK(line_in(got, line));
            const std::string whole = "\n" + std::string(line) + "\n";
            const size_t at = got.find(whole);
            CHECK(at == std::string::npos || got.find(whole, at + 1) == std::string::npos);
            if (std::string(line) != "lazy load 7 true") CHECK(at <= got.find("\nwindow complete\n"));
        }
        for (const char* start : {"without ", "template ", "taken ", "last load 15", "turned load 28"}) CHECK(got.find("\n" + std::string(start)) == std::string::npos);
        CHECK(srv.requests("GET /i99 ").empty());

        CHECK(b.navigate(srv.url("/policy")));
        got = console_until(b, "\nframe window\n");
        for (const char* line : {"refused error 0 true", "frame load 21 true", "frame slow load 22 true", "frame none error 0 true"}) {
            CHECK(line_in(got, line));
            CHECK(std::string(line).compare(0, 5, "frame") != 0 || got.find("\n" + std::string(line)) < got.find("\nframe window\n"));
        }
        CHECK(header_of(srv.last("GET /sub/i21 "), "Referer") == other + "/sub/frame");
    }
}

// The load event of the page comes after those of its frames, and theirs after their images
void test_load_event_waits_for_frames() {
    std::string other;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        if (is("/slow")) ::usleep(500000);
        if (is("/slow.svg")) return http_ok("<svg xmlns='http://www.w3.org/2000/svg' width='7' height='5'></svg>", "Content-Type: image/svg+xml\r\n");
        if (is("/frame ") || is("/slow/frame ")) return html("<img src=/slow.svg><script>onload = () => { console.log('window of ' + location.hostname + ' ' + document.images[0].naturalWidth); };</script>");
        if (is("/gone")) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        return html("<script>const seen = [], on = (n) => { seen.push(n); console.log(n); }; addEventListener('load', () => { on('page ' + document.readyState); setTimeout(() => console.log('order ' + seen), 300); });</script>"
                    "<iframe src='" + other + "/slow/frame' onload=\"on('foreign')\"></iframe><iframe src='/frame' onload=\"on('own')\"></iframe><iframe srcdoc='<img src=/slow.svg>' onload=\"on('text')\"></iframe><iframe src='" + other + "/gone' onload=\"on('gone')\"></iframe>"
                    "<script>const im = new Image(); im.onload = () => on('image'); im.src = '" + other + "/slow.svg';</script>");
    });
    other = srv.url("", "localhost");
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page")));
        const std::string got = console_until(b, "\norder ");
        const size_t page = got.find("\npage complete\n");
        CHECK(page != std::string::npos);
        for (const char* line : {"foreign", "own", "text", "image", "window of localhost 7", "window of 127.0.0.1 7"}) CHECK(line_in(got, line) && got.find("\n" + std::string(line) + "\n") < page);
    }
}

// decode() waits for the image and fails with it
void test_image_decode() {
    TestServer srv([](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        if (is("/slow")) ::usleep(300000);
        if (is("/slow/i") || is("/i")) return http_ok("<svg xmlns='http://www.w3.org/2000/svg' width='7' height='5'></svg>", "Content-Type: image/svg+xml\r\n");
        if (!is("/page ")) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        return html("<div style='display:none'><img id=hidden src='/i?8'></div><script>const wait = (n, src, then = () => {}) => { const i = new Image(); if (src) i.src = src; const p = i.decode(); then(i); return p.then(() => console.log(n + ' ' + i.naturalWidth), e => console.log(n + ' ' + e.name)); };"
                    "Promise.all([wait('slow', '/slow/i'), wait('gone', '/slow/none'), wait('empty'), wait('changed', '/slow/i?2', i => { i.src = '/i'; }), wait('same', '/slow/i?4', i => { i.src = i.src; }), wait('by attribute', '/slow/i?5', i => i.setAttribute('src', '/i?6')), wait('removed', '/slow/i?7', i => i.removeAttribute('src')), hidden.decode().then(() => console.log('hidden ' + hidden.naturalWidth)), wait('script', '/slow/i?3', i => i.dispatchEvent(new Event('load')))])"
                    ".then(() => wait('again', '/slow/i')).then(() => console.log('finished'));</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"slow 7", "gone EncodingError", "empty EncodingError", "changed EncodingError", "same EncodingError", "by attribute EncodingError", "removed EncodingError", "hidden 7", "script 7", "again 7"}) CHECK(line_in(got, line));
}

// In a window everything but the load event goes on while an image hangs
void test_hanging_image() {
    std::atomic<bool> let_go{false};
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 9, "GET /hang") != 0)
            return html("<body><p id=p>text</p><img src=/hang.svg><script>let n = 0, frames = 0; const iv = setInterval(() => {"
                        "if (++n === 5) { p.style.color = 'red'; const s = document.createElement('script'); s.textContent = 'console.log(\"script \" + document.readyState)'; document.body.append(s); }"
                        "if (n === 20) { clearInterval(iv); console.log('ticks ' + (frames > 3) + ' ' + document.readyState); } }, 10);"
                        "requestAnimationFrame(function f() { ++frames; requestAnimationFrame(f); });"
                        "onload = () => console.log('load ' + n);</script>");
        for (int i = 0; i < 1000 && !let_go; ++i) ::usleep(10000);
        return http_ok("<svg xmlns='http://www.w3.org/2000/svg' width='7' height='5'></svg>", "Content-Type: image/svg+xml\r\n");
    });
    Browser b(800, 600, false);
    if (!b.js_engine().available()) return;
    b.set_progress_callback([](float, bool) {});
    CHECK(b.navigate(srv.url("/page")));
    const std::string before = console_until(b, "\nticks true interactive\n");
    CHECK(line_in(before, "script interactive") && line_in(before, "ticks true interactive") && before.find("\nload ") == std::string::npos);
    b.update();
    const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id("p"));
    CHECK(box && !box->inline_runs.empty() && box->inline_runs[0].color.r == 255); // what the next picture shows
    let_go = true;
    CHECK(line_in(console_until(b, "\nload 20\n"), "load 20"));
}

// Ordinary subresources from another site
void test_page_requests() {
    TestServer other([](const std::string& req) {
        if (req.compare(0, 7, "GET /s.") == 0) return http_ok("console.log('script ran')", "Content-Type: text/javascript\r\n");
        if (req.compare(0, 7, "GET /m.") == 0) return http_ok("console.log('module ran')", "Content-Type: text/javascript\r\n");
        if (req.compare(0, 7, "GET /c.") == 0) return http_ok("@import '/d.css'; #t { width: 123px }", "Content-Type: text/css\r\n");
        if (req.compare(0, 7, "GET /d.") == 0) return http_ok("#t { height: 45px }", "Content-Type: text/css\r\n");
        if (req.compare(0, 7, "GET /i.") == 0)
            return http_ok("<svg xmlns='http://www.w3.org/2000/svg' width='7' height='5'></svg>", "Content-Type: image/svg+xml\r\n");
        return html("other", "Set-Cookie: st=1; Path=/; SameSite=Strict\r\nSet-Cookie: lx=1; Path=/\r\n");
    });
    const std::string o = other.url("", "localhost");
    TestServer page([&](const std::string& req) {
        if (req.compare(0, 10, "GET /page ") == 0)
            return html("<link rel=stylesheet href='" + o + "/c.css'><div id=t></div><img id=i src='" + o + "/i.svg'>"
                        "<script src='" + o + "/s.js'></script>"
                        "<script type=module src='" + o + "/m.js'></script>"
                        "<script>const im = new Image(); im.onload = () => console.log('img ' + im.width); im.src = '" + o + "/i.svg';"
                        "onload = () => setTimeout(() => { const c = getComputedStyle(document.getElementById('t')); console.log(c.width + ' ' + c.height);"
                        "console.log('finished'); }, 200)</script>");
        return html("page");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(o + "/first") && b.navigate(page.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    CHECK(line_in(got, "script ran") && line_in(got, "123px 45px") && line_in(got, "img 7"));
    CHECK(got.find("module ran") == std::string::npos); // needs CORS headers
    const auto kind = [&](const std::string& path) {
        const std::string q = other.last("GET " + path);
        return header_of(q, "Sec-Fetch-Site") + " " + header_of(q, "Sec-Fetch-Mode") + " " + header_of(q, "Sec-Fetch-Dest") +
               " " + header_of(q, "Origin") + " " + header_of(q, "Referer") + (has(q, "Cookie: ") ? " cookie" : "");
    };
    const std::string self = Url::parse(page.url("/")).origin();
    CHECK(kind("/s.js") == "cross-site no-cors script (none) " + self + "/");
    CHECK(kind("/c.css") == "cross-site no-cors style (none) " + self + "/");
    CHECK(kind("/d.css") == "cross-site no-cors style (none) " + o + "/c.css");
    CHECK(kind("/i.svg") == "cross-site no-cors image (none) " + self + "/");
    CHECK(kind("/m.js") == "cross-site cors script " + self + " " + self + "/");
}

// Navigations, frames and forms between two sites
void click_at(Browser& b, int x, int y) {
    InputEvent e{};
    e.type = EventType::MouseDown;
    e.x = x;
    e.y = static_cast<int>(b.chrome_height()) + y;
    e.buttons_mask = 1;
    b.handle_event(e);
    e.type = EventType::MouseUp;
    e.buttons_mask = 0;
    b.handle_event(e);
}

// location = address opens it, however it is written; relative addresses start from <base>
void test_location_assignment() {
    TestServer srv([](const std::string& req) {
        return html(req.compare(0, 11, "GET /based ") == 0 ? "<base href='/deep/er/'><p>x" : req.compare(0, 11, "GET /start ") == 0 ? "<p>x" : "<script>console.log('arrived')</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    const auto opens = [&](const std::string& script, const std::string& path, const char* from = "/start") {
        CHECK(b.navigate(srv.url(from)));
        const size_t before = srv.requests("GET " + path + " ").size();
        b.js_engine().eval(script);
        b.flush_pending_navigation();
        const bool ok = srv.requests("GET " + path + " ").size() == before + 1 && b.current_url().str() == srv.url(path);
        if (!ok) std::printf("not opened: %s, shown: %s\n", script.c_str(), b.current_url().str().c_str());
        return ok;
    };
    CHECK(opens("location = 'one'", "/one"));
    CHECK(opens("window.location = '/two?q=1'", "/two?q=1"));
    CHECK(opens("document.location = 'three'", "/three"));
    CHECK(opens("self['location'] = 'four'", "/four"));
    CHECK(opens("'use strict'; (() => { location = new URL('/five', location); })()", "/five"));
    CHECK(opens("function go(to) { if (to) location = to; } for (let i = 0; i < 20000; i++) go(''); go('six')", "/six"));
    CHECK(opens("const a = document.createElement('p'); a.setAttribute('onclick', \"location='seven'\"); a.click()", "/seven"));
    CHECK(opens("location = 'eight'", "/deep/er/eight", "/based"));
    CHECK(opens("location.href = '../nine'", "/deep/nine", "/based"));
    // Nothing is loaded for a place in the page, and the object stays
    CHECK(b.navigate(srv.url("/start")));
    const size_t loads = srv.requests("GET ").size();
    std::string res, err;
    CHECK(b.js_engine().eval("var was = location; location = '#place'; const d = Object.getOwnPropertyDescriptor(window, 'location');"
                             "[location === was, document.location === was, location.hash, d.configurable, typeof d.set, (location => location)('own')].join()", &res, &err));
    b.flush_pending_navigation();
    CHECK(res == "true,true,#place,false,function,own" && srv.requests("GET ").size() == loads);
    if (res != "true,true,#place,false,function,own") std::printf("got %s %s\n", res.c_str(), err.c_str());
}

// One host in all its forms, and what an empty query, an empty fragment and mailto: do to the cache, the history and links
void test_forms_of_addresses() {
    TestServer srv([](const std::string& req) {
        if (req.starts_with("GET /set ")) return html("<p>x", "Set-Cookie: c=1; Path=/\r\n");
        if (req.starts_with("GET /kept")) return http_ok("kept", "Cache-Control: max-age=600\r\n");
        if (req.starts_with("GET /moved ")) return http_ok("", "Location: /kept#there\r\n", "302 Found");
        return html("<body style='margin:0'><a id=a href='#' style='display:block;height:40px'>top</a><a id=m href='mailto:a@b.c' style='display:block;height:40px'>mail</a><p id=x>x");
    });
    const char* const forms[] = {"127.1", "0177.0.0.1", "0x7f.1", "2130706433", "127.0.0.1.", "%3127.0.0.1", "１２７.0.0.1"};
    const Url local = Url::parse(srv.url("/"));
    HttpClient http;
    http.store_set_cookie(Url::parse(srv.url("/", "127.1")), "c=1; Path=/");
    for (const char* form : forms) {
        const Url u = Url::parse(srv.url("/", form));
        CHECK(u.str() == local.str() && u.origin() == local.origin() && urls_same_site(u, local) && http.build_cookie_header(u) == "c=1");
        CHECK(classify_host_address_space(u.host) == IpAddressSpace::Local && !is_pna_allowed(Url::parse("https://public.example/"), u));
    }

    // One answer for what differs in the fragment alone, with the address of each request
    const char* const same[] = {"/kept", "/kept#", "/kept#a", "/kept#b"};
    for (const char* path : same) CHECK(http.fetch(srv.url(path)).final_url.str() == srv.url(path));
    CHECK(srv.requests("GET /kept ").size() == 1);
    CHECK(http.fetch(srv.url("/kept?")).final_url.str() == srv.url("/kept?") && srv.requests("GET /kept? ").size() == 1);
    CHECK(http.fetch(srv.url("/moved#here")).final_url.str() == srv.url("/kept#there") && srv.requests("GET /kept ").size() == 1);
    const auto batch = http.fetch_batch_shared(std::vector<Url>{Url::parse(srv.url("/kept#c")), Url::parse(srv.url("/kept#d"))}, 4, {}, 4000, false);
    for (const char* path : {"/kept#c", "/kept#d"}) {
        const auto it = batch.find(srv.url(path));
        CHECK(it != batch.end() && it->second && it->second->final_url.str() == srv.url(path));
    }

    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    const auto eval = [&](const char* script) {
        std::string out;
        b.js_engine().eval(script, &out);
        return out;
    };
    CHECK(b.navigate(srv.url("/set", "0x7f.1")) && b.current_url().str() == srv.url("/set") && eval("[document.cookie, location.hostname].join()") == "c=1,127.0.0.1");
    CHECK(b.navigate(srv.url("/page")));
    // The same origin in another form needs no CORS, another name of this machine does
    const auto fetched = [&](const char* host) {
        eval(("fetch('" + srv.url("/kept", host) + "').then((r) => r.text(), (e) => e.name).then((t) => console.log('fetched " + host + " ' + t))").c_str());
        return console_until(b, "\nfetched " + std::string(host) + " ");
    };
    CHECK(has(fetched("127.1"), "fetched 127.1 kept") && has(fetched("localhost"), "fetched localhost TypeError"));
    const size_t loads = srv.requests("GET ").size();
    CHECK(eval("a.href") == srv.url("/page#") && eval("m.href") == "mailto:a@b.c" && eval("[m.protocol, m.pathname].join()") == "mailto:,a@b.c");
    click_at(b, 20, 20);
    b.flush_pending_navigation();
    CHECK(srv.requests("GET ").size() == loads && b.current_url().str(false) == srv.url("/page") && eval("history.length") == "3");
    const std::string shown = b.current_url().str();
    click_at(b, 20, 60); // for another program: the page stays
    b.flush_pending_navigation();
    CHECK(srv.requests("GET ").size() == loads && b.current_url().str() == shown && eval("history.length") == "3" && eval("x.textContent") == "x");
    b.go_back();
    CHECK(b.current_url().str() == srv.url("/page") && srv.requests("GET ").size() == loads);
    b.go_back();
    CHECK(b.current_url().str() == srv.url("/set"));
    eval("location = '?'");
    b.flush_pending_navigation();
    CHECK(b.current_url().str() == srv.url("/set?") && srv.requests("GET /set? ").size() == 1);
    CHECK(eval("var n = history.length; location.hash = ''; location.hash = 'a'; location.hash = ''; [location.href, location.hash, history.length - n].join()") == srv.url("/set?#,,2"));
    CHECK(eval("location.hash = ' ä'; location.hash = ' ä'; [location.href, history.length - n].join()") == srv.url("/set?#%20%C3%A4,3"));
    eval("location.search = 'б=1'");
    b.flush_pending_navigation();
    CHECK(b.current_url().str() == srv.url("/set?%D0%B1=1#%20%C3%A4"));
}

void test_page_navigations() {
    TestServer other([](const std::string&) { return html("other"); });
    const std::string o = other.url("", "localhost");
    TestServer page([&](const std::string& req) {
        if (req.compare(0, 10, "GET /page ") == 0)
            return html("<iframe src='" + o + "/frame'></iframe><script>document.querySelector('iframe').onload = () => console.log('finished')</script>",
                        "Set-Cookie: st=1; Path=/; SameSite=Strict\r\nSet-Cookie: lx=1; Path=/; SameSite=Lax\r\n");
        return html("<form id=f method=post action='/posted'><input name=a value=1></form>"
                    "<form id=g method=post action='" + o + "/posted'><input name=a value=1></form>");
    });
    const std::string self = Url::parse(page.url("/")).origin();
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page.url("/page")));
    CHECK(line_in(console_until(b, "\nfinished\n"), "finished"));
    const auto about = [](const std::string& q) {
        return header_of(q, "Sec-Fetch-Site") + " " + header_of(q, "Origin") + " " + header_of(q, "Referer") + " " + header_of(q, "Cookie");
    };
    CHECK(about(other.last("GET /frame ")) == "cross-site (none) " + self + "/ (none)");
    CHECK(header_of(other.last("GET /frame "), "Sec-Fetch-Dest") == "iframe");

    const auto submit = [&](const char* id, TestServer& to) {
        CHECK(b.navigate(page.url("/forms")));
        b.js_engine().eval("document.getElementById('" + std::string(id) + "').submit()");
        b.flush_pending_navigation();
        const std::string q = to.last("POST /posted ");
        return about(q) + " " + q.substr(std::min(q.size(), q.find("\r\n\r\n") + 4));
    };
    CHECK(submit("f", page) == "same-origin " + self + " " + self + "/forms st=1; lx=1 a=1");
    CHECK(submit("g", other) == "cross-site " + self + " " + self + "/ (none) a=1");

    // From another site a strict cookie stays at home, from the address bar it is sent
    const auto from_other = [&](const std::string& script, const std::string& path) {
        CHECK(b.navigate(o + "/start"));
        b.js_engine().eval(script);
        b.flush_pending_navigation();
        return about(page.last(path));
    };
    CHECK(from_other("location.href = '" + page.url("/nav") + "'", "GET /nav ") == "cross-site (none) " + o + "/ lx=1");
    const auto click_link = [&] {
        CHECK(b.load_html("<body style='margin:0'><a href='" + page.url("/link") + "' style='display:block;height:60px'>link</a>", Url::parse(o + "/start")));
        b.render_software();
        click_at(b, 20, 20);
        return about(page.last("GET /link "));
    };
    CHECK(click_link() == "cross-site (none) " + o + "/ lx=1");
    CHECK(from_other("document.body.innerHTML = \"<form method=post action='" + page.url("/xpost") + "'></form>\"; document.forms[0].submit()",
                     "POST /xpost ") == "cross-site " + o + " " + o + "/ (none)");
    CHECK(b.navigate(page.url("/typed")));
    CHECK(about(page.last("GET /typed ")) == "none (none) (none) st=1; lx=1");
}

// about:blank belongs to the document that navigates the frame there, not to the page around it
void test_blank_navigation_owner() {
    std::string page_url, other_url;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 11, "GET /other ") == 0)
            return html("<script>addEventListener('message', () => { parent.frames[1].location = 'about:blank'; console.log('navigated'); });</script>");
        if (req.compare(0, 11, "GET /plain ") == 0) return html("plain");
        return html("<iframe id=a src='" + other_url + "/plain'></iframe><iframe id=b src='" + other_url + "/plain'></iframe>"
                    "<iframe id=c src='" + other_url + "/other'></iframe><script>"
                    "const [a, b, c] = ['a', 'b', 'c'].map(i => document.getElementById(i)), loaded = f => new Promise(r => f.onload = r);"
                    "const see = f => { try { return !!f.contentDocument.body; } catch (_) { return false; } };"
                    "Promise.all([a, b, c].map(loaded)).then(async () => {"
                    "console.log('before ' + see(a) + ' ' + see(b));"
                    "a.contentWindow.location = 'about:blank'; await loaded(a); console.log('by page ' + see(a) + ' ' + a.contentDocument.cookie);"
                    "c.contentWindow.postMessage('go', '*'); await loaded(b); console.log('by other ' + see(b));"
                    "console.log('finished'); });</script>",
                    "Set-Cookie: own=1; Path=/\r\n");
    });
    page_url = srv.url("");
    other_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page_url + "/page"));
    std::string state;
    CHECK(b.js_engine().eval("document.readyState", &state) && state == "complete"); // not held up by frames that go elsewhere
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"before false false", "by page true own=1", "navigated", "by other false"}) CHECK(line_in(got, line));
}

// Scripts send a frame of their own origin somewhere, from outside and from inside
void test_frame_location() {
    TestServer srv([](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4);
        if (path.rfind("/inner", 0) == 0) return html("doc" + path.substr(std::min(path.size(), std::strlen("/inner?"))));
        if (path != "/") return html("other " + path);
        return html(R"HTML(<iframe id=a src='/inner?0'></iframe><iframe id=b></iframe><iframe id=c srcdoc='text'></iframe><script>
            const loaded = (f, go) => new Promise(r => { f.onload = r; go(f.contentWindow); });
            const show = (n, f) => console.log(n + ': ' + f.contentWindow.location.href.replace(location.origin, '') + ' ' + f.contentDocument.body.textContent);
            onload = async () => {
              await loaded(a, w => { w.location.href = '/inner?1'; console.log('at once ' + w.location.search); }); show('href', a);
              await loaded(a, w => { w.location = '/inner?2'; }); show('location', a);
              await loaded(a, w => { w.location.assign('/inner?3'); }); show('assign', a);
              await loaded(a, w => { w.location.replace('/inner?4'); }); show('replace', a);
              await loaded(a, w => { w.location.search = '?5'; }); show('search', a);
              await loaded(a, w => { w.document.location = '/inner?6'; }); show('document', a);
              await loaded(a, w => { w.eval("location.href = 'inner?7'"); }); show('inside', a);
              await loaded(a, w => { w.eval("setTimeout(() => { location = '?8'; }, 1); 1"); }); show('timer', a);
              a.contentDocument.body.append('!');
              await loaded(a, w => { w.location.reload(); }); show('reload', a);
              a.contentDocument.body.append('!');
              await loaded(a, w => { w.location = '/inner?8'; }); show('same address', a);
              await loaded(a, w => { w.location.pathname = '/other'; }); show('pathname', a);
              await loaded(a, w => { w.location = '?9'; }); show('address of the page', a);
              await loaded(b, w => { w.location.replace('/inner?b'); }); show('blank', b);
              await loaded(b, w => { w.location = '/inner?not'; w.location = '/inner?last'; }); show('last', b);
              await loaded(c, w => { w.location = '/inner?c'; }); show('text', c);
              let loads = 0; const w = b.contentWindow; b.onload = () => ++loads; b.contentDocument.body.append('!');
              w.addEventListener('hashchange', (e) => console.log('hashchange ' + new URL(e.newURL).hash));
              w.location = w.location.href + '#x'; w.location.hash = 'y'; w.location.hash = '';
              try { w.location = 'http://['; } catch (e) { console.log('bad ' + e.name); }
              w.location = 'javascript:void(0)';
              setTimeout(() => { show('kept ' + loads, b); console.log('finished'); }, 300);
            };</script>)HTML");
    });
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/")));
        const std::string got = console_until(b, "\nfinished\n");
        for (const char* line : {"at once ?0", "href: /inner?1 doc1", "location: /inner?2 doc2", "assign: /inner?3 doc3", "replace: /inner?4 doc4", "search: /inner?5 doc5", "document: /inner?6 doc6",
                                 "inside: /inner?7 doc7", "timer: /inner?8 doc8", "reload: /inner?8 doc8", "same address: /inner?8 doc8", "pathname: /other?8 other /other?8", "address of the page: /?9 other /?9",
                                 "blank: /inner?b docb", "last: /inner?last doclast", "text: /inner?c docc", "hashchange #x", "hashchange #y", "bad SyntaxError", "kept 0: /inner?last# doclast!", "finished"})
            CHECK(line_in(got, line));
    }
}

// window.open() reaches the windows that are there; it opens no new ones
void test_open_named_window() {
    std::string other;
    TestServer srv([&](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4);
        if (path.rfind("/foreign", 0) == 0) return html("<script>addEventListener('message', e => { const w = open(e.data[0], e.data[1]); parent.postMessage(w === null ? 'null' : w === window ? 'self' : w === top ? 'top' : 'other', '*'); }); parent.postMessage('foreign ' + location.search, '*');</script>");
        if (path.rfind("/inner", 0) == 0) return html("doc" + path.substr(std::min(path.size(), std::strlen("/inner?"))));
        if (path != "/") return html("other " + path);
        return html("<iframe id=a name=one src='/inner?0'></iframe><iframe id=f name=far src='" + other + "/foreign?0'></iframe><iframe id=s name=boxed sandbox='allow-scripts' src='/foreign?box'></iframe><script>const OTHER = '" + other + R"HTML(';
            const loaded = (f, go) => new Promise(r => { let w; f.onload = () => r(w); w = go(); }), told = () => new Promise(r => addEventListener('message', e => r(e.data), { once: true }));
            const show = (n) => console.log(n + ': ' + a.contentWindow.location.search + ' ' + a.contentDocument.body.textContent);
            onload = async () => {
              let same; await loaded(a, () => { same = open('/inner?1', 'one') === a.contentWindow; }); show('named ' + same);
              console.log('empty ' + (open('', 'one') === a.contentWindow) + ' ' + a.contentWindow.location.search);
              console.log('noopener ' + await loaded(a, () => open('/inner?2', 'one', 'noopener=yes'))); show('then');
              console.log('not noopener ' + (await loaded(a, () => open('/inner?3', 'one', 'noopener=0,width=5')) !== null));
              console.log('unknown ' + [open('/inner?x', 'ONE'), open('/inner?x'), open('/inner?x', ''), open('/inner?x', '_blank'), open()]);
              try { open('http://[', 'one'); } catch (e) { console.log('bad ' + e.name); }
              console.log('self ' + (open('#part', '_self', 'noopener') === window) + ' ' + location.hash);
              name = 'me'; console.log('own name ' + (open('#me', 'me') === window) + ' ' + location.hash);
              await loaded(a, () => a.contentWindow.eval("same = open('/inner?4', '_self') === window")); show('inside');
              console.log('top ' + a.contentWindow.eval("open('', '_top') === top && open('', '_parent') === parent && top !== window"));
              let t = told(); console.log('far ' + (open(OTHER + '/foreign?1', 'far') === f.contentWindow) + ' ' + await t);
              t = told(); f.contentWindow.postMessage(['', '_parent'], '*'); console.log('far to parent ' + await t);
              t = told(); f.contentWindow.postMessage(['', 'far'], '*'); console.log('far to itself ' + await t);
              t = told(); s.contentWindow.postMessage(['/inner?stolen', 'one'], '*'); console.log('sandbox ' + await t);
              t = told(); s.contentWindow.postMessage(['/stolen', '_top'], '*'); console.log('sandbox to top ' + await t);
              setTimeout(() => { show('end ' + location.pathname); console.log('finished'); }, 200);
            };</script>)HTML");
    });
    other = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"named true: ?1 doc1", "empty true ?1", "noopener null", "then: ?2 doc2", "not noopener true", "unknown ,,,,", "bad SyntaxError", "self true #part", "own name true #me", "inside: ?4 doc4", "top true",
                             "far true foreign ?1", "far to parent top", "far to itself self", "sandbox null", "sandbox to top null", "end /: ?4 doc4", "finished"})
        CHECK(line_in(got, line));
}

// Frames with blob: addresses; the values are those of Chromium
void test_blob_frames() {
    std::string other;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 9, "GET /far ") == 0) return html("<script>addEventListener('message', e => { const f = document.createElement('iframe'); f.onload = () => { let s; try { s = f.contentDocument.body.textContent; } catch (e) { s = e.name; } parent.postMessage('stolen ' + s, '*'); }; f.src = e.data; document.body.append(f); });</script><body>");
        return html("<meta charset=utf-8><body><script>const OTHER = '" + other + R"HTML(', url = (s, t) => URL.createObjectURL(new Blob([s], { type: t })), wait = ms => new Promise(r => setTimeout(r, ms));
            const text = f => { try { return f.contentDocument.body.innerHTML; } catch (e) { return e.name; } };
            const frame = (u, then, set) => new Promise(r => { const f = document.createElement('iframe'); if (set) set(f); f.onload = () => r(f); f.src = u; document.body.append(f); if (then) then(f, u); });
            onload = async () => {
              const u = url('<p id=h>ä</p>', 'text/html'), f = await frame(u + '#h'), w = f.contentWindow;
              console.log('page ' + text(f) + ' ' + [w.location.href === u + '#h', f.contentDocument.URL === u + '#h', w.location.origin === origin, w.origin === origin, f.contentDocument.baseURI.startsWith(u), f.contentDocument.referrer === location.href]);
              console.log('plain ' + text(await frame(url('<b>x</b>', 'text/plain'))).replace(/<pre.*?>/, '<pre>'));
              console.log('no type ' + text(await frame(url('<!doctype html><p>x', ''))).replace(/<pre.*?>/, '<pre>'));
              console.log('revoked ' + text(await frame(url('<p>r', 'text/html'), (f, u) => URL.revokeObjectURL(u))));
              console.log('unknown ' + (await frame('blob:' + origin + '/0')).contentDocument);
              { const u = url('<p>late', 'text/html'), f = document.createElement('iframe'); f.src = u; URL.revokeObjectURL(u); document.body.append(f); await wait(300); console.log('before insertion ' + f.contentDocument); }
              { const u = url('<p>markup', 'text/html'), d = document.createElement('div'); document.body.append(d); d.innerHTML = '<iframe src="' + u + '"></iframe>'; URL.revokeObjectURL(u); await wait(300); console.log('markup ' + text(d.firstChild)); }
              { document.cookie = 'c=1'; const told = new Promise(r => { window.told = r; }); await frame(url('<a href=x></a><script>parent.told(document.querySelector("a").href + " " + location.protocol + " " + document.cookie + " " + (parent.document === top.document) + " " + document.readyState)<\/script>', 'text/html')); console.log('script ' + await told); }
              { const message = new Promise(r => addEventListener('message', e => r(e.data + ' ' + e.origin), { once: true })); const f = await frame(url('<script>parent.postMessage("boxed " + origin, "*")<\/script>', 'text/html'), null, f => f.setAttribute('sandbox', 'allow-scripts')); console.log(await message + ' ' + f.contentDocument); }
              { const f = await frame(url('<iframe srcdoc="<p>deep"></iframe>', 'text/html')); console.log('deep ' + text(f.contentDocument.querySelector('iframe'))); }
              { const a = document.createElement('a'), f = document.createElement('iframe'); f.name = 'link'; document.body.append(f, a); a.target = 'link'; a.href = url('<p>by link', 'text/html'); a.click(); URL.revokeObjectURL(a.href); await wait(300); console.log('link ' + text(f));
                let u = url('<p>by location', 'text/html'); f.contentWindow.location = u; URL.revokeObjectURL(u); await wait(300); console.log('location ' + text(f));
                u = url('<p>by open', 'text/html'); open(u, 'link'); URL.revokeObjectURL(u); await wait(300); console.log('open ' + text(f)); }
              { const u = url('<p>secret', 'text/html'), far = await frame(OTHER + '/far'); const message = new Promise(r => addEventListener('message', e => r(e.data), { once: true })); far.contentWindow.postMessage(u, '*'); console.log(await message); }
              console.log('finished');
            };</script>)HTML");
    });
    other = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const std::string& line : std::initializer_list<std::string>{"page <p id=\"h\">ä</p> true,true,true,true,true,true", "plain <pre>&lt;b&gt;x&lt;/b&gt;</pre>", "no type <pre>&lt;!doctype html&gt;&lt;p&gt;x</pre>", "revoked <p>r</p>",
                                                                      "unknown null", "before insertion null", "markup <p>markup</p>", "script x blob: c=1 true loading", "boxed null null null", "deep <p>deep</p>", "link <p>by link</p>",
                                                                      "location <p>by location</p>", "open <p>by open</p>", "stolen TypeError", "finished"})
        CHECK(line_in(got, line.c_str()));
}

// fetch() and XMLHttpRequest of a page on 127.0.0.1 to a server on localhost
void test_page_fetch() {
    TestServer other(cors_site);
    const std::string o = other.url("", "localhost");
    std::string script = R"JS(<script>
const O = 'OTHER';
const show = (n, p) => p.then(async r => console.log(n + '=' + [r.type, r.status, r.ok, r.redirected, await r.text(),
    r.headers.get('x-shown'), r.headers.get('x-secret')].join()), e => console.log(n + '!' + e.name));
const xhr = (n, u, cred) => new Promise(done => {
  const x = new XMLHttpRequest(); x.open('GET', u); x.withCredentials = !!cred;
  x.onloadend = () => { console.log(n + '=' + x.status + ',' + x.responseText + ',' + x.getResponseHeader('x-secret')); done(); };
  x.send();
});
(async () => {
  await show('own', fetch('/none'));
  await show('open', fetch(O + '/open'));
  await show('denied', fetch(O + '/none'));
  await show('fixed', fetch(O + '/fixed'));
  await show('nocors', fetch(O + '/none', {mode: 'no-cors'}));
  await show('same', fetch(O + '/open', {mode: 'same-origin'}));
  await show('wild', fetch(O + '/open', {credentials: 'include'}));
  await show('cred', fetch(O + '/mine', {credentials: 'include'}));
  await show('put', fetch(O + '/mine', {method: 'PUT', body: 'x', headers: {'X-A': '1'}}));
  await show('noput', fetch(O + '/noPreflight', {method: 'DELETE', headers: {'X-B': '1'}}));
  await show('to', fetch('/to?n=' + O + '/open'));
  await show('tonone', fetch('/to?n=' + O + '/none'));
  await show('toerr', fetch('/to?n=/none', {redirect: 'error'}));
  await show('toman', fetch('/to?n=/none', {redirect: 'manual'}));
  const q = new Request(O + '/mine', {method: 'PUT', body: 'kept', credentials: 'include', redirect: 'error', mode: 'cors'});
  for (const c of [q.clone(), new Request(q)])
    { console.log('req=' + [c.method, c.credentials, c.redirect, c.mode].join()); await fetch(c); }
  await show('patch', fetch('/none', {method: 'patch'}));
  try { new Request('/', {mode: 'navigate'}); } catch (e) { console.log('navigate!' + e.name); }
  await show('clone', fetch(O + '/open').then(r => r.clone()));
  await xhr('xown', '/none'); await xhr('xopen', O + '/open'); await xhr('xdenied', O + '/none');
  await xhr('xwild', O + '/open', true); await xhr('xcred', O + '/mine', true);
  console.log('finished');
})();
</script>)JS";
    script.replace(script.find("OTHER"), 5, o);
    TestServer page([&](const std::string& req) {
        return req.compare(0, 10, "GET /page ") == 0 ? html(script) : cors_site(req);
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* want : {"own=basic,200,true,false,none,1,s", "open=cors,200,true,false,open,1,", "denied!TypeError",
                             "fixed!TypeError", "nocors=opaque,0,false,false,,,", "same!TypeError", "wild!TypeError",
                             "cred=cors,200,true,false,mine,1,", "put=cors,200,true,false,mine,1,", "noput!TypeError",
                             "to=cors,200,true,true,open,1,", "tonone!TypeError", "toerr!TypeError",
                             "toman=opaqueredirect,0,false,false,,,", "req=PUT,include,error,cors", "navigate!TypeError",
                             "clone=cors,200,true,false,open,1,", "xown=200,none,s", "xopen=200,open,null", "xdenied=0,,null",
                             "xwild=0,,null", "xcred=200,mine,null", "finished"})
        CHECK(line_in(got, want));
    const std::string self = Url::parse(page.url("/")).origin();
    CHECK(header_of(other.last("GET /open"), "Origin") == self);
    const auto puts = other.requests("PUT /mine");
    CHECK(puts.size() == 3 && header_of(puts[0], "X-A") == "1" && header_of(puts[0], "Cookie") == "(none)");
    for (size_t i = 1; i < puts.size(); ++i)
        CHECK(header_of(puts[i], "Cookie") == "(none)" && has(puts[i], "\r\n\r\nkept"));
    CHECK(has(page.last("patch "), "patch /none HTTP/1.1"));
    CHECK(other.requests("DELETE ").empty() && other.requests("OPTIONS /noPreflight").size() == 1);
}

// Resource Timing: who asked, how large it was, and the steps if the servers allow them to be seen
void test_resource_entries() {
    TestServer other([](const std::string& req) {
        const std::string allow = has(req.substr(0, req.find('\r')), "/open") ? "Timing-Allow-Origin: *\r\nAccess-Control-Allow-Origin: *\r\n" : "Access-Control-Allow-Origin: *\r\n";
        return http_ok("0//34567", allow + "Content-Type: text/javascript\r\n");
    });
    const std::string o = other.url("", "localhost");
    const std::string list = R"JS(const line = (e, O) => e.name.replace(location.origin === 'null' ? parent.location.origin : location.origin, '').replace(O, 'O') + '=' + [e.initiatorType, e.responseStatus, e.transferSize, e.encodedBodySize, e.decodedBodySize,
  e.nextHopProtocol, e.deliveryType, [e.startTime > 0, e.redirectStart > 0, e.redirectEnd > 0, e.connectEnd > 0, e.requestStart > 0, e.responseStart > 0, e.secureConnectionStart > 0].map(Number).join(''),
  [e.startTime, e.redirectStart || e.startTime, e.redirectEnd || e.startTime, e.fetchStart, e.domainLookupStart || e.fetchStart, e.domainLookupEnd || e.fetchStart, e.connectStart || e.fetchStart, e.connectEnd || e.fetchStart, e.requestStart || e.fetchStart,
   e.responseStart || e.fetchStart, e.responseEnd, performance.now()].every((t, i, a) => !i || a[i - 1] <= t) && e.duration === e.responseEnd - e.startTime].join();
)JS";
    std::string script = "<!doctype html><link rel=stylesheet href=/s.css><img src=/i.svg><iframe src=/f></iframe><script>var seen = new Set(); new PerformanceObserver(l => l.getEntries().forEach(e => seen.add(e.name))).observe({type: 'resource', buffered: true});</script>"
                         "<script src=/a.js></script><script src=OTHER/closed.js></script><script src=OTHER/open.js></script><script>const O = 'OTHER';" + list + R"JS(
const get = (n) => performance.getEntriesByName(new URL(n, location).href), xhr = (u) => new Promise(done => { const x = new XMLHttpRequest(); x.open('GET', u); x.onloadend = done; x.send(); });
onload = async () => {
  await (await fetch('/data')).text(); console.log('sync ' + get('/data').length);
  await (await fetch('/data')).text(); await xhr('/x'); await (await fetch('/to')).text(); await (await fetch(O + '/cors')).text();
  const cut = await (await fetch('/cut')).text().catch(e => e.name); console.log('broken ' + cut + ' ' + get('/cut').map(e => line(e, O)));
  await fetch('/unread'); const later = await fetch('/later'); await new Promise(r => setTimeout(r, 50)); const before = get('/later').length; await later.text(); console.log('read ' + [before, get('/later').length]);
  await fetch('data:text/plain,x');
  for (const n of ['/s.css', '/t.css', '/i.svg', '/a.js', '/f', '/x', '/to', O + '/closed.js', O + '/open.js', O + '/cors']) console.log(get(n).map(e => line(e, O)).join(' '));
  console.log('data ' + get('/data').map(e => line(e, O)).join(' '));
  console.log('timing ' + JSON.stringify(get('/data')[0].serverTiming) + (get('/data')[0].serverTiming[0] instanceof PerformanceServerTiming));
  console.log('none ' + performance.getEntriesByType('resource').filter(e => /^data:|\/(inner|unread)$/.test(e.name)).length);
  const all = performance.getEntriesByType('resource').length;
  performance.clearResourceTimings(); performance.setResourceTimingBufferSize(1);
  let full = 0; performance.onresourcetimingbufferfull = () => { full++; };
  await (await fetch('/b1')).text(); await (await fetch('/b2')).text(); await (await fetch('/b3')).text();
  setTimeout(() => { console.log('room ' + [all, performance.getEntriesByType('resource').map(e => new URL(e.name).pathname), full > 0, seen.size === all + 2].join()); console.log('finished'); }, 100);
};</script>)JS";
    for (size_t i; (i = script.find("OTHER")) != std::string::npos;) script.replace(i, 5, o);
    TestServer page([&](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4);
        if (path == "/page") return html(script);
        if (path == "/f") return html("<!doctype html><script>" + list + "fetch('/inner').then(r => r.text()).then(() => console.log('frame ' + performance.getEntriesByType('resource').map(e => line(e, '-')).join(' ')));</script>");
        if (path == "/s.css") return http_ok("@import '/t.css';", "Content-Type: text/css\r\n");
        if (path == "/t.css") return http_ok("p { color: red }", "Content-Type: text/css\r\n");
        if (path == "/i.svg") return http_ok("<svg xmlns='http://www.w3.org/2000/svg' width='9' height='9'/>", "Content-Type: image/svg+xml\r\n");
        if (path == "/a.js") return http_ok("0", "Content-Type: text/javascript\r\n");
        if (path == "/to") return http_ok("", "Location: /x\r\n", "302 Found");
        if (path == "/data") return http_ok("12345", "Cache-Control: max-age=600\r\nServer-Timing: db;dur=12.5;desc=\"a, \\\"b\", cache;x=1, ;dur=3\r\n");
        return http_ok("abc");
    }, [](const std::string& req, const TestServer::Send& send) {
        if (!req.starts_with("GET /cut ")) return false;
        send("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\npartial");
        return true;
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* want : {"sync 1", "/s.css=link,200,317,17,17,http/1.1,,1001110,true", "/t.css=css,200,316,16,16,http/1.1,,1001110,true", "/i.svg=img,200,362,62,62,http/1.1,,1001110,true",
                             "/a.js=script,200,301,1,1,http/1.1,,1001110,true", "/x=xmlhttprequest,200,303,3,3,http/1.1,,1001110,true",
                             "/to=fetch,200,303,3,3,http/1.1,,1111110,true",
                             // No steps without leave; what a script may not read has neither a size nor a status
                             "O/closed.js=script,0,0,0,0,,,1000000,true", "O/open.js=script,0,300,0,0,http/1.1,,1001110,true", "O/cors=fetch,200,0,8,8,,,1000000,true",
                             "data /data=fetch,200,305,5,5,http/1.1,,1001110,true /data=fetch,200,0,5,5,http/1.1,cache,1001110,true",
                             "timing [{\"name\":\"db\",\"duration\":12.5,\"description\":\"a, \\\"b\"},{\"name\":\"cache\",\"duration\":0,\"description\":\"\"}]true",
                             "broken TypeError /cut=fetch,200,307,7,7,http/1.1,,1001110,true", "read 0,1", // entries come with the end of what the page reads
                             "none 0", "room 14,/b1,true,true", "frame /inner=fetch,200,303,3,3,http/1.1,,1001110,true"})
        CHECK(line_in(got, want));
    CHECK(has(got, "/f=iframe,200,"));
}

// As Chromium
void test_render_blocking() {
    TestServer page([](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4);
        if (path.ends_with(".css")) return http_ok("a{}", "Content-Type: text/css\r\n");
        if (path.ends_with(".js")) return http_ok(";", "Content-Type: text/javascript\r\n");
        return http_ok("<!doctype html><link rel=stylesheet href=a.css><script src=b.js></script><script src=c.js async></script><script src=d.js defer></script><script type=module src=e.js></script>"
                    "<body><script src=f.js></script><script>onload = async () => { const g = document.createElement('script'); g.src = 'g.js'; await new Promise(f => { g.onload = f; document.head.append(g); });"
                    "const all = performance.getEntriesByType('resource'), e = all[0], n = performance.getEntriesByType('navigation')[0];"
                    "console.log(all.map(r => r.name.split('/').pop() + (r.renderBlockingStatus === 'blocking' ? '+' : '-')).sort().join(' '));"
                    "console.log([n.renderBlockingStatus, e.firstInterimResponseStart, e.finalResponseHeadersStart > 0 && e.finalResponseHeadersStart === e.responseStart, e.workerCacheLookupStart, e.workerFinalSourceType === ''].join());"
                    "console.log(Object.keys(e.toJSON()).join()); console.log('finished'); }</script>", "Content-Type: text/html\r\n");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* want : {"a.css+ b.js+ c.js- d.js- e.js- f.js- g.js-", "non-blocking,0,true,0,true",
                             "name,entryType,startTime,duration,initiatorType,deliveryType,nextHopProtocol,renderBlockingStatus,workerStart,workerRouterEvaluationStart,workerCacheLookupStart,workerMatchedSourceType,workerFinalSourceType,"
                             "redirectStart,redirectEnd,fetchStart,domainLookupStart,domainLookupEnd,connectStart,secureConnectionStart,connectEnd,requestStart,responseStart,firstInterimResponseStart,finalResponseHeadersStart,responseEnd,"
                             "transferSize,encodedBodySize,decodedBodySize,responseStatus,serverTiming"})
        CHECK(line_in(got, want));
}

// Beacon 3.1
void test_beacons() {
    TestServer other([](const std::string& req) {
        const std::string origin = header_of(req, "Origin");
        return http_ok("", "Access-Control-Allow-Origin: " + origin + "\r\nAccess-Control-Allow-Credentials: true\r\nAccess-Control-Allow-Headers: content-type\r\n");
    });
    std::string script = R"JS(<script>const O = 'OTHER', err = (f) => { try { return f(); } catch (e) { return e.name; } }, B = (...a) => err(() => navigator.sendBeacon(...a));
const form = new FormData(); form.append('k', 'v');
console.log('got ' + [B(O + '/text', 'h\u00e4'), B(O + '/params', new URLSearchParams({a: 'b c'})), B(O + '/form', form), B(O + '/json', new Blob(['{}'], {type: 'application/json'})), B(O + '/bytes', new Uint8Array([65, 66])),
  B('/none'), B(), B('ftp://localhost/'), B('http://'), B(O + '/stream', new ReadableStream()), B(O + '/large', 'x'.repeat(65537))].join());
// There is room again when the first ones have arrived
setTimeout(function again() {
  const sent = performance.getEntriesByType('resource').filter(e => e.initiatorType === 'beacon').length;
  if (sent < 6) return void setTimeout(again, 20);
  console.log('again ' + B(O + '/full', 'x'.repeat(65536))); console.log('entries ' + sent);
  setTimeout(() => console.log('finished'), 100);
}, 20);</script>)JS";
    script.replace(script.find("OTHER"), 5, other.url("", "localhost"));
    TestServer page([&](const std::string& req) {
        if (req.starts_with("GET /next ")) return html("<script>navigator.sendBeacon('" + other.url("/hide", "localhost") + "', 'bye'); location = '/last';</script>");
        return req.starts_with("GET /page ") ? html(script) : http_ok("");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    CHECK(line_in(got, "got true,true,true,true,true,true,TypeError,TypeError,TypeError,TypeError,false") && line_in(got, "again true") && line_in(got, "entries 6"));
    const auto sent = [&](const char* path, const char* type, const char* body) {
        const std::string req = other.last(std::string("POST ") + path + " ");
        const bool ok = header_of(req, "Content-Type").starts_with(type) && has(req, body);
        if (!ok) std::fprintf(stderr, "  got:  %s\n", req.c_str());
        return ok;
    };
    CHECK(sent("/text", "text/plain;charset=UTF-8", "\r\n\r\nh\xC3\xA4"));
    CHECK(sent("/params", "application/x-www-form-urlencoded", "\r\n\r\na=b+c"));
    CHECK(sent("/form", "multipart/form-data; boundary=", "name=\"k\"\r\n\r\nv"));
    CHECK(sent("/json", "application/json", "\r\n\r\n{}") && sent("/bytes", "(none)", "\r\n\r\nAB"));
    CHECK(other.requests("OPTIONS ").size() == 1 && other.requests("POST /large").empty() && page.requests("POST /none").size() == 1);
    CHECK(b.navigate(page.url("/next"))); // sends one more and leaves at once
    for (int i = 0; i < 300 && other.requests("POST /hide").empty(); ++i) ::usleep(10000);
    CHECK(sent("/hide", "text/plain", "\r\n\r\nbye"));
}

// The places are those of Chromium
void test_error_places() {
    TestServer other([](const std::string&) { return http_ok("\n noTell()", "Content-Type: text/javascript\r\n"); });
    TestServer srv([](const std::string& req) {
        if (req.starts_with("GET /f.js ")) return http_ok(R"JS(// file
addEventListener('click', () => 0);
  noFile();
)JS", "Content-Type: text/javascript\r\n");
        if (req.starts_with("GET /w.js ")) return http_ok(R"JS(onerror = (m, f, l, c) => { postMessage(['in', new URL(f).pathname, l, c].join(' ')); };
onmessage = () => {
  noWorker(); };
)JS", "Content-Type: text/javascript\r\n");
        return http_ok(R"HTML(<!doctype html><script>var R = [], path = (f) => f.replace(/^.*\/\/[^/]*/, ''); onerror = (m, f, l, c) => { R.push([m.split(' ').pop(), path(f), l, c].join()); }; addEventListener('error', (e) => { if (e.message) R.push([path(e.filename), e.lineno, e.colno].join()); }); no1();</script>
<p>ä</p><script>/* ä𝄞 */ no2();
</script><script>
  no3(</script>
<script src="f.js"></script>
<script>(0, eval)('1;\n  no4()');</script><script>eval('1;\n  no4()');</script><script>new Function('a', '1;\n   no4()')();</script>
<p id=p onclick="let a;
 no5()"></p><script>p.click();</script>
<script>document.write('<script>\nno6()</' + 'script>');</script>
<script>{ const s = document.createElement('script'); s.text = '\n no7()'; document.body.append(s); }</script>
<iframe srcdoc="<script>onerror = (m, f, l, c) => parent.R.push(['frame', f, l, c].join());
 no8()</script>"></iframe>
<script>window.onload = () => { const w = new Worker('w.js'); w.onmessage = (e) => R.push(e.data); w.onerror = (e) => { R.push('out ' + [path(e.filename), e.lineno, e.colno]); setTimeout(() => { console.log('places ' + R.join(' ')); }, 50); }; w.postMessage(1); };</script>
)HTML", "Content-Type: text/html\r\n");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    std::string got = console_until(b, "\nplaces ");
    CHECK(line_in(got, "places defined,/page,1,272 /page,1,272 defined,/page,2,31 /page,2,31 input,/page,4,7 /page,4,7 defined,/f.js,3,3 /f.js,3,3 "
                       "defined,,2,3 ,2,3 defined,,2,3 ,2,3 defined,,4,4 ,4,4 defined,/page,9,2 /page,9,2 defined,,2,1 ,2,1 defined,,2,2 ,2,2 frame,about:srcdoc,2,2 "
                       "in /w.js 3 3 out /w.js,3,3 defined,/w.js,3,3 /w.js,3,3"));
    TestServer muted([&](const std::string&) {
        return html("<script>onerror = (...a) => console.log('muted ' + JSON.stringify(a));</script><script src='" + other.url("/x.js", "localhost") + "'></script>");
    });
    CHECK(b.navigate(muted.url("/")));
    CHECK(line_in(console_until(b, "\nmuted "), "muted [\"Script error.\",\"\",0,0,null]"));
}

// HTML "unload a document": the page first, then its frames; what is sent then gets out
void test_leaving_documents() {
    TestServer srv([](const std::string& req) {
        if (req.starts_with("GET /listen.js ")) return http_ok(R"JS(const note = (line) => { localStorage.lines = (localStorage.lines || '') + line + '\n'; }; // the console ends with its page
function listen(n) {
  const say = (e) => note([n, e.type, e.target === document, e.bubbles, e.cancelable, String(e.persisted), document.visibilityState, document.hidden].join());
  for (const t of ['pagehide', 'visibilitychange', 'unload']) addEventListener(t, say);
  onpagehide = () => navigator.sendBeacon('/hide/' + n, 'x'); document.onvisibilitychange = () => navigator.sendBeacon('/hidden/' + n); })JS", "Content-Type: text/javascript\r\n");
        if (req.starts_with("GET /frame?")) return html(R"HTML(<script src=listen.js></script><script>listen(location.search.slice(1))</script><iframe srcdoc="<script src=listen.js></script><script>listen('inner')</script>"></iframe>)HTML");
        if (req.starts_with("GET /last ")) return html("<script>console.log(localStorage.lines + 'finished'); localStorage.clear();</script>");
        if (!req.starts_with("GET /page ")) return http_ok("");
        return html(R"HTML(<script src=listen.js></script><script>listen('page')</script><iframe id=f src="frame?kept"></iframe><iframe id=r src="frame?removed"></iframe><iframe id=m src="frame?moved"></iframe>
<script>addEventListener('unload', () => { location = '/wrong'; setTimeout(() => note('late'), 0); });
onload = () => { r.remove(); note('removed'); m.src = 'about:blank'; m.onload = () => { note('moved'); location = '/last'; note('goes on'); }; };</script>)HTML");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    const auto left = [](const std::string& n) {
        return n + ",pagehide,true,true,true,false,visible,false\n" + n + ",visibilitychange,true,true,false,undefined,hidden,true\n" + n + ",unload,true,false,false,undefined,hidden,true\n";
    };
    for (const std::string& part : {left("removed") + left("inner") + "removed\n", left("moved") + left("inner") + "moved\ngoes on\n" + left("page") + left("kept") + left("inner")})
        if (!has(got, part)) { CHECK(false); std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), part.c_str()); }
    CHECK(!has(got, "late") && srv.requests("GET /wrong").empty());
    for (const char* n : {"page", "kept", "moved", "removed"})
        for (const char* what : {"POST /hide/", "POST /hidden/"}) {
            for (int i = 0; i < 300 && srv.requests(std::string(what) + n).empty(); ++i) ::usleep(10000);
            CHECK(srv.requests(std::string(what) + n).size() == 1);
        }
}

// Scripts see a TypeError only, the console says why a request failed
void test_failed_fetch_cause() {
    std::string own, other;
    TestServer srv([&](const std::string& req) -> std::string {
        if (has(req, " /shut")) return "";
        if (has(req, " /short")) return "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nx";
        if (has(req, " /closed")) return http_ok("text");
        if (!has(req, " /page ")) return "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        return html("<script>const of = async (who, get) => { for (const u of ['" + own + "/shut/' + who, '" + own + "/short/' + who, '" + other + "/closed/' + who]) await get(u).catch(() => 0); };"
                    "const w = new Worker(URL.createObjectURL(new Blob(['onmessage = async e => { await fetch(e.data).catch(() => 0); postMessage(0); }'])));"
                    "(async () => { await of('page', u => fetch(u)); await of('worker', u => new Promise(r => { w.onmessage = r; w.postMessage(u); }));"
                    "for (let i = 0; i < 5; ++i) await fetch('" + own + "/shut/often').catch(() => 0); await fetch('/fine'); console.log('finished'); })();</script>");
    });
    own = srv.url("");
    other = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const std::string who : {"page", "worker"}) {
        CHECK(line_in(got, "[network] GET " + own + "/shut/" + who + " failed: Connection closed without an answer"));
        CHECK(line_in(got, "[network] GET " + own + "/short/" + who + " failed: Truncated HTTP response"));
        CHECK(line_in(got, "[network] GET " + other + "/closed/" + who + " failed: CORS blocked: Access-Control-Allow-Origin check failed (status 200)"));
    }
    CHECK(line_in(got, "[network] GET " + own + "/shut/often not sent: it failed four times in a row"));
    CHECK(srv.requests("GET /shut/often").size() == 4 && !has(got, "/fine"));
}

// The same for a link: a frame that leaves for about:blank by itself does not become part of the page
void test_blank_link_owner() {
    std::string frame_url;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 9, "GET /link") == 0) return html("<body style='margin:0'><a style='display:block;height:60px' href='about:blank'>go</a>");
        return html("<body style='margin:0'><iframe style='display:block;border:0;width:300px;height:100px' src='" + frame_url + "/link'></iframe><script>"
                    "const f = document.querySelector('iframe'); let n = 0;"
                    "const see = () => { try { return !!f.contentDocument.body; } catch (_) { return false; } };"
                    "f.onload = () => console.log('load ' + ++n + ' ' + see());</script>");
    });
    for (const char* host : {"localhost", "127.0.0.1"}) {
        const std::string own = std::strcmp(host, "localhost") == 0 ? "false" : "true";
        frame_url = srv.url("", host);
        Browser b(800, 600, true);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page")));
        CHECK(line_in(console_until(b, "\nload 1 " + own + "\n"), "load 1 " + own));
        b.render_software();
        click_at(b, 20, 20);
        CHECK(line_in(console_until(b, "\nload 2 "), "load 2 " + own));
    }
}

// credentials: 'omit' also keeps the cookies of the page's own site; a worker needs a script of its own origin
void test_fetch_omit_and_worker_origin() {
    std::string other;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 10, "GET /w.js ") == 0)
            return http_ok("postMessage('ran')", "Content-Type: text/javascript\r\nAccess-Control-Allow-Origin: *\r\n");
        if (req.compare(0, 10, "GET /page ") != 0) return http_ok("x");
        return html("<script>const start = u => new Promise(r => { const w = new Worker(u); w.onmessage = e => r(e.data); w.onerror = () => r('refused'); });"
                    "(async () => { await fetch('/omit', { credentials: 'omit' }); await fetch('/same', { credentials: 'same-origin' });"
                    "console.log('own ' + await start('/w.js')); console.log('foreign ' + await start('" + other + "/w.js'));"
                    "console.log('finished'); })();</script>", "Set-Cookie: a=1; Path=/\r\n");
    });
    other = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    CHECK(line_in(got, "own ran") && line_in(got, "foreign refused"));
    CHECK(!srv.requests("GET /omit ").empty() && header_of(srv.last("GET /omit "), "Cookie") == "(none)");
    CHECK(header_of(srv.last("GET /same "), "Cookie") == "a=1");
}

// The requests of a Worker follow the rules of the document that made it, with its own script as the referrer
void test_worker_requests() {
    std::string own, other;
    const std::string js = "Content-Type: text/javascript\r\n";
    const std::string open = "Access-Control-Allow-Origin: *\r\nX-Secret: s\r\nSet-Cookie: w=1\r\n";
    const std::string say = "const say = (n, p) => p.then(r => postMessage(n + ' ' + r), e => postMessage(n + ' ' + e.name)); const ended = (l) => Promise.all(l).then(() => postMessage('ended'));";
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(req.find(' ') + 1, std::strlen(path), path) == 0; };
        if (is("/open")) return http_ok("open", "Content-Type: text/plain\r\n" + open);
        if (is("/closed") || is("/dir/data")) return http_ok("text", "Content-Type: text/plain\r\nX-Secret: s\r\n");
        if (is("/away ")) return std::string("HTTP/1.1 302 Found\r\nLocation: ") + other + "/closed/away\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        if (is("/go ")) return std::string("HTTP/1.1 302 Found\r\nLocation: ") + other + "/open/go\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        if (is("/mine")) return http_ok("mine", "Content-Type: text/plain\r\nAccess-Control-Allow-Origin: " + header_of(req, "Origin") + "\r\nAccess-Control-Allow-Credentials: true\r\n");
        if (is("/lib.js")) return http_ok("const shared = 'const'; class Lib {}; var count = (self.count || 0) + 1;", js);
        if (is("/throws.js")) return http_ok("var before = 1; null.x;", js);
        if (is("/lib.txt")) return http_ok("self.wrong = 1;", "Content-Type: text/plain\r\n");
        if (is("/lib.none")) return http_ok("self.wrong = 1;");
        if (is("/text.js")) return http_ok("postMessage('ran');", "Content-Type: text/plain\r\n");
        if (is("/dir/w.js"))
            return http_ok(say + "const o = '" + other + "';"
                "const see = (u, i) => fetch(u, i).then(async r => [r.type, r.status, r.ok, r.redirected, (await r.text()).length, r.headers.get('content-type'), r.headers.get('x-secret'), r.headers.get('set-cookie')].join());"
                "ended([say('place', Promise.resolve(location.pathname)), say('relative', see('data')), say('open', see(o + '/open')), say('closed', see(o + '/closed')),"
                "say('opaque', see(o + '/closed/opaque', { mode: 'no-cors' })), say('same-origin', see(o + '/open/same', { mode: 'same-origin' })),"
                "say('omit', see('/closed/omit', { credentials: 'omit' })), say('include', see(o + '/open/include', { credentials: 'include' })),"
                "say('own same-origin', see('/closed/same', { credentials: 'same-origin' })), say('own include', see('/closed/include', { credentials: 'include' })), say('mine', see(o + '/mine', { credentials: 'include' })), say('go', see('/go')),"
                "say('away', see('/away')), say('manual', see('/away', { redirect: 'manual' })), say('stop', see('/away', { redirect: 'error' })),"
                "say('forged', see('/closed/forged', { headers: { Cookie: 'x=1', Origin: 'http://forged.test', Referer: 'http://forged.test/', 'X-Own': 'yes' } })),"
                "say('trace', see('/closed/trace', { method: 'TRACE' })), say('mode', see('/closed/mode', { mode: 'navigate' })), say('file', see('file:///etc/hostname')),"
                "say('post', see('/closed/post', { method: 'post', body: new Uint8Array([97, 0, 98]) })), say('body', see('/closed/body', { body: 'x' })),"
                "say('stopped', (async () => { const c = new AbortController(), p = see('/closed/stopped', { signal: c.signal }); c.abort(); return p; })())]);", js + "Referrer-Policy: unsafe-url\r\n");
        if (is("/import.js"))
            return http_ok("const at = (f) => { try { return f(); } catch (e) { return e.name; } };"
                "const got = [at(() => { importScripts('" + other + "/lib.js'); return shared + typeof Lib + count; }), at(() => importScripts('lib.js')), at(() => importScripts('/lib.txt')), at(() => importScripts('/lib.none')), at(() => importScripts('/gone.js')),"
                "at(() => importScripts('http://:x')), at(() => importScripts('" + other + "/lib.txt')), at(() => importScripts('/throws.js', '/lib.js')), before + ' ' + count, typeof wrong, at(() => importScripts())]; postMessage('import ' + got); postMessage('ended');", js);
        if (is("/frame ")) return html("<script>const w = new Worker('/frame.js'); w.onmessage = e => console.log('frame ' + e.data);</script>");
        if (is("/frame.js")) return http_ok(say + "ended([say('own', fetch('/closed/frame').then(r => r.type)), say('page', fetch('" + own + "/closed/page', { credentials: 'include' }).then(r => r.type)), say('mine', fetch('" + own + "/mine/page', { credentials: 'include' }).then(r => r.type))]);", js);
        if (is("/box ")) return html("<script>const log = (n, u) => { const w = new Worker(u); w.onmessage = e => console.log(n + ' ' + e.data); w.onerror = () => console.log(n + ' refused'); }; log('box net', '/frame.js');"
                                     "log('box', URL.createObjectURL(new Blob([\"" + say + "ended([say('own', fetch('" + own + "/closed/box', { credentials: 'include' }).then(r => r.type)), say('open', fetch('" + own + "/open/box').then(r => r.type))]);\"])));</script>");
        if (!is("/page ")) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return html("<iframe sandbox='allow-scripts' src='/box'></iframe><script>const log = (n, u) => new Promise(r => { const w = new Worker(u); w.onmessage = e => e.data === 'ended' ? r() : console.log(n + ' ' + e.data); w.onerror = () => { console.log(n + ' refused'); r(); }; });"
                    "const text = c => URL.createObjectURL(new Blob([\"" + say + "\" + c]));"
                    "(async () => { await log('net', '/dir/w.js'); await log('net', '/import.js'); await log('text', '/text.js'); await log('foreign', '" + other + "/import.js');"
                    "const some = \"ended([say('own', fetch('" + own + "/closed/KIND').then(r => r.type)), say('open', fetch('" + other + "/open/KIND').then(r => r.type)), say('relative', (async () => fetch('/closed'))())]);\";"
                    "await log('blob', text(some.replaceAll('KIND', 'blob'))); await log('data', 'data:text/javascript,' + encodeURIComponent(\"" + say + "\" + some.replaceAll('KIND', 'data')));"
                    "try { new Worker('http://:x'); } catch (e) { console.log('address ' + e.name); }"
                    "const f = document.createElement('iframe'); f.src = '" + other + "/frame'; document.body.append(f); await new Promise(r => f.onload = r); console.log('finished'); })();</script>",
                    "Set-Cookie: a=1; Path=/\r\n");
    });
    own = srv.url("");
    other = srv.url("", "localhost");
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page")));
        std::string got = console_until(b, "\nfinished\n");
        got = console_until(b, "\nframe ended\n");
        got = console_until(b, "\nbox ended\n");
        for (const char* line : {"net place /dir/w.js", "net relative basic,200,true,false,4,text/plain,s,", "net open cors,200,true,false,4,text/plain,,", "net closed TypeError",
                                 "net opaque opaque,0,false,false,0,,,", "net same-origin TypeError", "net omit basic,200,true,false,4,text/plain,s,", "net include TypeError",
                                 "net away TypeError", "net manual opaqueredirect,0,false,false,0,,,", "net stop TypeError", "net forged basic,200,true,false,4,text/plain,s,",
                                 "net trace TypeError", "net mode TypeError", "net file TypeError", "net post basic,200,true,false,4,text/plain,s,", "net body TypeError", "net stopped AbortError",
                                 "net import constfunction1,SyntaxError,NetworkError,NetworkError,NetworkError,SyntaxError,NetworkError,TypeError,1 1,undefined,", "text refused", "foreign refused",
                                 "blob own basic", "blob open cors", "blob relative TypeError", "data own TypeError", "data open cors", "data relative TypeError", "address SyntaxError",
                                 "net own same-origin basic,200,true,false,4,text/plain,s,", "net own include basic,200,true,false,4,text/plain,s,", "net mine cors,200,true,false,4,text/plain,,", "net go cors,200,true,true,4,text/plain,,",
                                 "frame own basic", "frame page TypeError", "frame mine cors", "box net refused", "box own TypeError", "box open cors"})
            CHECK(line_in(got, line));
        const auto sent = [&](const char* start, const char* name) { return header_of(srv.last(start), name); };
        const std::string worker = srv.url("/dir/w.js");
        CHECK(sent("GET /dir/data ", "Referer") == worker && sent("GET /dir/data ", "Cookie") == "a=1" && sent("GET /dir/data ", "Origin") == "(none)");
        CHECK(sent("GET /open ", "Referer") == worker && sent("GET /open ", "Origin") == own && sent("GET /open ", "Cookie") == "(none)");
        CHECK(sent("GET /closed/omit ", "Cookie") == "(none)" && sent("GET /closed/same ", "Cookie") == "a=1" && sent("GET /closed/include ", "Cookie") == "a=1");
        CHECK(sent("GET /open/go ", "Origin") == own && sent("GET /open/go ", "Cookie") == "(none)");
        CHECK(sent("GET /closed/box ", "Origin") == "null" && sent("GET /closed/box ", "Cookie") == "(none)" && sent("GET /closed/box ", "Referer") == "(none)");
        CHECK(sent("GET /mine/page ", "Origin") == other && sent("GET /mine/page ", "Cookie") == "(none)");
        CHECK(sent("GET /closed/forged ", "Cookie") == "a=1" && sent("GET /closed/forged ", "Origin") == "(none)" && sent("GET /closed/forged ", "Referer") == worker);
        CHECK(sent("GET /closed/forged ", "X-Own") == "yes");
        CHECK(srv.last("POST /closed/post ").ends_with(std::string("\r\n\r\na\0b", 7)) && sent("POST /closed/post ", "Origin") == own);
        CHECK(srv.requests("TRACE").empty() && srv.requests("GET /closed/mode").empty());
        CHECK(sent("GET /open/blob ", "Origin") == own && sent("GET /open/blob ", "Referer") == "(none)" && sent("GET /closed/blob ", "Cookie") == "a=1");
        CHECK(sent("GET /open/data ", "Origin") == "null" && sent("GET /open/data ", "Referer") == "(none)");
        CHECK(sent("GET /closed/data ", "Cookie") == "(none)");
        CHECK(sent("GET /closed/page ", "Origin") == other && sent("GET /closed/page ", "Cookie") == "(none)");
    }
}

// What a Worker in a frame of another site sends: the cookies, origin and address of the page are not its own
void test_foreign_worker_request() {
    std::string own, other;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        if (is("/login ")) return html("<p>x", "Set-Cookie: frame=1; Path=/\r\n");
        if (is("/w.js"))
            return http_ok("const go = (u) => fetch(u, { credentials: 'include' }).then(r => r.text()).then(t => 'read', e => e.name);"
                           "Promise.all([go('" + own + "/data/page'), go('/data/frame')]).then(l => postMessage(l.join()));", "Content-Type: text/javascript\r\n");
        if (is("/frame ")) return html("<script>const w = new Worker('/w.js'); w.onmessage = e => { console.log('worker ' + e.data); console.log('finished'); };</script>");
        if (is("/page ")) return html("<script>fetch('/data/own').then(() => { const f = document.createElement('iframe'); f.src = '" + other + "/frame'; document.body.append(f); });</script>", "Set-Cookie: page=1; Path=/\r\n");
        return http_ok("data", "Content-Type: text/plain\r\n");
    });
    own = srv.url("");
    other = srv.url("", "localhost");
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(other + "/login") && b.navigate(other + "/again") && b.navigate(own + "/page"));
        CHECK(line_in(console_until(b, "\nfinished\n"), "worker TypeError,read"));
        const auto sent = [&](const char* start, const std::string& want) {
            const std::string req = srv.last(start), got = header_of(req, "Cookie") + " | " + header_of(req, "Origin") + " | " + header_of(req, "Referer");
            if (got != want) std::fprintf(stderr, "  %s: %s\n", start, got.c_str());
            return got == want;
        };
        // Both sites have their cookie
        CHECK(header_of(srv.last("GET /again "), "Cookie") == "frame=1");
        CHECK(sent("GET /data/own ", "page=1 | (none) | " + own + "/page"));
        CHECK(sent("GET /data/page ", "(none) | " + other + " | " + other + "/"));
        CHECK(sent("GET /data/frame ", "(none) | (none) | " + other + "/w.js")); // SameSite=Lax by default, and the page is of another site
    }
}

// A Worker has the policy of its script; one without an address of its own has that of the document
void test_worker_policy() {
    std::string own, other;
    const std::string ask = "const t = (n, f) => { try { f(); return n; } catch (e) { return n + ' ' + e.name; } };"
                            "Promise.all(['/open', '%/open'].map((u, i) => fetch(i ? u.replace('%', 'OTHER') : 'OWN' + u).then(() => 'yes', () => 'no'))).then(l => postMessage([...l, t('import', () => importScripts('OWN/lib.js')), t('import', () => importScripts('OTHER/lib.js'))].join()));";
    const auto worker = [&] {
        std::string s = ask;
        for (const auto& [name, url] : {std::pair<std::string, const std::string&>{"OWN", own}, {"OTHER", other}})
            for (size_t p; (p = s.find(name)) != std::string::npos;) s.replace(p, name.size(), url);
        return s;
    };
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string js = "Content-Type: text/javascript\r\n";
        if (is("/open")) return http_ok("open", "Access-Control-Allow-Origin: *\r\n");
        if (is("/lib.js")) return http_ok("1;", js);
        if (is("/free.js")) return http_ok(worker(), js);
        if (is("/strict.js")) return http_ok(worker(), js + "Content-Security-Policy: connect-src " + other + "; script-src " + other + "\r\n");
        if (is("/away.js")) return std::string("HTTP/1.1 302 Found\r\nLocation: /none/w.js\r\nContent-Length: 0\r\n\r\n");
        if (is("/none/w.js")) return http_ok("postMessage('ran');", js);
        if (is("/plain ") || is("/frame ") || is("/page ") || is("/noblob ")) {
            std::string policy;
            if (is("/page ")) policy = "Content-Security-Policy: script-src 'self' 'unsafe-inline'; connect-src 'self'; worker-src 'self' blob:; frame-src *\r\n";
            if (is("/noblob ")) policy = "Content-Security-Policy: script-src 'self' 'unsafe-inline'; worker-src 'self'\r\n";
            const std::string frame = is("/page ") ? "<iframe src='" + other + "/frame'></iframe>" : "";
            return html("<script>const n = location.pathname.slice(1), log = (k, u) => new Promise(r => { const w = new Worker(u); w.onmessage = e => r(console.log(n + ' ' + k + ' ' + e.data)); w.onerror = () => r(console.log(n + ' ' + k + ' refused')); });"
                        "(async () => { for (const u of ['/free.js', '/strict.js', '/away.js']) await log(u, u); await log('blob', URL.createObjectURL(new Blob([\"" + worker() + "\"]))); await log('data', 'data:text/javascript,postMessage(1)');"
                        "console.log(n + ' fetch ' + await fetch('" + (is("/frame ") ? own : other) + "/open').then(() => 'yes', () => 'no')); console.log(n + ' ended'); })();</script>" + frame, policy);
        }
        return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    });
    own = srv.url("");
    other = srv.url("", "localhost");
    const std::string all = " yes,yes,import,import", strict = "/strict.js no,yes,import NetworkError,import";
    const auto run = [&](const char* page, const char* last, const std::vector<std::string>& lines) {
        Browser b(800, 600, true);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url(page)));
        std::string got = console_until(b, last);
        for (const std::string& line : lines) CHECK(line_in(got, line));
    };
    run("/plain", "\nplain ended\n", {"plain /free.js" + all, "plain " + strict, "plain /away.js ran", "plain blob" + all, "plain data 1", "plain fetch yes"});
    run("/page", "\npage ended\n", {"page /free.js" + all, "page " + strict, "page /away.js ran", "page blob yes,no,import,import NetworkError", "page data refused", "page fetch no"});
    run("/noblob", "\nnoblob ended\n", {"noblob /free.js" + all, "noblob blob refused", "noblob data refused", "noblob fetch yes"});
    run("/page", "\nframe ended\n", {"frame /free.js" + all, "frame blob" + all, "frame data 1", "frame fetch yes"});
}

// import() starts from the script or module whose code it is, also out of strings, and only the browser loads it
void test_import() {
    std::string other;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string js = "Content-Type: text/javascript\r\n";
        const std::string say = "const said = [], say = (n, f) => { try { said.push(Promise.resolve(f()).then(m => m.default, e => e.name).then(v => log(n + ' ' + v))); } catch (e) { log(n + ' throws ' + e.name); } };";
        const std::string forms = "say('plain', () => import('./m.js')); say('function', () => new Function('return import(\"./m.js\")')()); say('eval', () => (0, eval)('import(\"./m.js\")'));"
                                  "say('direct', () => eval('import(\"./m.js\")')); say('arrow', () => (() => import('./m.js'))()); say('data', () => import('data:text/javascript,export default 5'));"
                                  "say('blob', () => import(URL.createObjectURL(new Blob(['export default 6'], { type: 'text/javascript' })))); say('bare', () => import('m.js')); say('node', () => import('node:fs'));"
                                  "say('file', () => import('file:///etc/hostname')); say('gone', () => import('./gone.js')); say('foreign', () => import('" + other + "/closed.js')); say('empty', async () => ({ default: Object.keys(await import('/empty.js')).length }));"
                                  "said.push(new Promise(r => { const key = 't' + (globalThis.timers = (globalThis.timers || 0) + 1); globalThis[key] = m => r(log('timer ' + m.default)); setTimeout('import(\"./m.js\").then(' + key + ')', 0); }));";
        if (is("/dir/m.js")) return http_ok("export default 'dir';", js);
        if (is("/m.js")) return http_ok("export default 'root';", js);
        if (is("/base/m.js")) return http_ok("export default 'base';", js);
        if (is("/closed.js")) return http_ok("export default 'closed';", js);
        if (is("/empty.js")) return http_ok("", js);
        if (is("/dir/classic.js")) return http_ok("{ const log = t => console.log('classic ' + t);" + say + forms + "Promise.all(said).then(() => log('ended')); }", js);
        if (is("/dir/module.js")) return http_ok("import value, { order } from './late.js'; import './after.js'; const log = t => console.log('module ' + t); log('static ' + value + order);" + say + forms +
                                                     "say('meta', () => import(new URL('m.js', import.meta.url))); say('again', () => import('./late.js')); await Promise.all(said); log('ended');", js);
        if (is("/dir/late.js")) return http_ok("globalThis.ran = ['late']; export let order = ''; await new Promise(r => setTimeout(r, 30)); order = ' waited'; export default 'late';", js);
        if (is("/dir/after.js")) return http_ok("ran.push('after');", js);
        if (is("/dir/worker.js")) return http_ok("import value from './late.js'; import * as named from './named.js'; const log = t => postMessage(t); log('static ' + value); log('names ' + Object.keys(named).sort() + named.b);" + say + forms + "await Promise.all(said); log('ended');", js);
        if (is("/dir/plain.js")) return http_ok("const log = t => postMessage(t);" + say + forms + "Promise.all(said).then(() => log('ended'));", js);
        if (is("/dir/named.js")) return http_ok("export const a = 1; export let b = 2; export * from './late.js'; await 0; b = 3;", js);
        if (is("/dir/fails.js")) return http_ok("import './late.js'; throw new TypeError('later');", js);
        if (is("/dir/static.js")) return http_ok("import value from './m.js'; postMessage('ran');", js);
        if (is("/strict ")) return html("<script>const log = t => console.log(t); import('/m.js').then(() => log('own yes'), e => log('own ' + e.name)); import('" + other + "/m.js').then(() => log('other yes'), e => log('other ' + e.name));"
                                        "import('data:text/javascript,1').then(() => log('data yes'), e => log('data ' + e.name)).then(() => log('ended'));</script>", "Content-Security-Policy: script-src 'self' 'unsafe-inline'\r\n");
        if (!is("/page ")) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        return html("<base href='/base/'><body onclick=\"import('./m.js').then(m => console.log('handler ' + m.default))\"><script>{ const log = t => console.log('inline ' + t);" + say + forms +
                    "Promise.all(said).then(() => log('ended')); document.body.click(); }</script><script src='/dir/classic.js'></script><script type='module' src='/dir/module.js'></script>"
                    "<script>import value from './m.js'; console.log('static ran');</script><script>for (const [n, u, type] of [['worker', '/dir/worker.js', 'module'], ['plain', '/dir/plain.js', 'classic'], ['static', '/dir/static.js', 'classic'], ['fails', '/dir/fails.js', 'module']]) {"
                    "const w = new Worker(u, { type }); w.onmessage = e => console.log(n + ' ' + e.data); w.onerror = e => console.log(n + (n === 'fails' ? ' ' + e.message : ' refused')); }</script>");
    });
    other = srv.url("", "localhost");
    std::string got;
    const auto run = [&](const char* page, std::initializer_list<const char*> last) {
        Browser b(800, 600, true);
        if (!b.js_engine().available()) return false;
        CHECK(b.navigate(srv.url(page)));
        for (const char* line : last) got = console_until(b, line);
        return true;
    };
    if (!run("/page", {"\ninline ended\n", "\nclassic ended\n", "\nmodule ended\n", "\nworker ended\n", "\nplain ended\n", "\nstatic refused\n", "later\n"})) return;
    for (const std::string who : {"inline", "classic", "module", "worker", "plain"}) {
        const std::string at = who == "inline" ? " base" : " dir";
        for (const char* form : {"plain", "function", "eval", "direct", "arrow", "timer"}) CHECK(line_in(got, who + " " + form + at));
        for (const char* line : {"data 5", "blob 6", "bare TypeError", "node TypeError", "file TypeError", "gone TypeError", "foreign TypeError", "empty 0"}) CHECK(line_in(got, who + " " + line));
    }
    for (const char* line : {"handler base", "module static late waited", "module meta dir", "module again late", "worker static late", "worker names a,b,order3"}) CHECK(line_in(got, line));
    CHECK(!line_in(got, "static ran"));
    run("/strict", {"\nended\n"});
    CHECK(line_in(got, "own yes") && line_in(got, "other TypeError") && line_in(got, "data TypeError"));
}

// HTML 8.1.4.2: a module starts from its address after redirects, and needs the MIME type that the import asks for
void test_module_files() {
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string js = "Content-Type: text/javascript\r\n", json = "Content-Type: application/ld+json; charset=utf-8\r\n", plain = "Content-Type: text/plain\r\n";
        if (is("/entry.js") || is("/lib.js")) return "HTTP/1.1 302 Found\r\nLocation: /v2/" + req.substr(5, req.find(' ', 5) - 5) + "\r\nContent-Length: 0\r\n\r\n";
        if (is("/v2/entry.js")) return http_ok("import { at } from './dep.js'; const log = (n, p) => p.then(m => m.at || JSON.stringify(m.default), e => e.name).then(v => console.log(n + ' ' + v)); console.log('entry ' + new URL(import.meta.url).pathname + at);"
                                               "await log('lib', import('/lib.js')); console.log('once ' + (await import('/lib.js') === await import('/lib.js')) + runs); await log('json', import('/d.json', { with: { type: 'json' } })); await log('json as script', import('/d.json'));"
                                               "await log('script as json', import('/v2/dep.js', { with: { type: 'json' } })); await log('plain', import('/plain.js')); await log('no type', import(URL.createObjectURL(new Blob(['1'])))); await log('css', import('/c.css', { with: { type: 'css' } }).then(m => ({ at: m.default.cssRules[0].cssText })));"
                                               "const w = (n, u, type) => new Promise(r => { const k = new Worker(u, { type }); k.onmessage = e => r(console.log(n + ' ' + e.data)); k.onerror = () => r(console.log(n + ' refused')); });"
                                               "await w('worker', '/plain.js'); await w('module worker', '/plain.js', 'module'); await w('imports', '/w.js'); console.log('ended');", js);
        if (is("/v2/lib.js")) return http_ok("globalThis.runs = (globalThis.runs || 0) + 1; export * from './dep.js';", js);
        if (is("/v2/dep.js")) return http_ok("export const at = ' v2';", js);
        if (is("/d.json")) return http_ok("\xef\xbb\xbf{\"a\": [1, 2]}", json);
        if (is("/c.css")) return http_ok("p { color: red }", "Content-Type: text/css\r\n");
        if (is("/plain.js")) return http_ok("postMessage('ran');", plain);
        if (is("/w.js")) return http_ok("try { importScripts('/plain.js'); } catch (e) { postMessage(e.name); }", js);
        if (is("/page ")) return html("<script type=module src=/plain.js onerror=\"console.log('plain script refused')\"></script><script type=module src=/entry.js></script>");
        return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nended\n");
    for (const char* line : {"plain script refused", "entry /v2/entry.js v2", "lib  v2", "once true1", "json {\"a\":[1,2]}", "json as script TypeError", "script as json TypeError", "plain TypeError",
                             "no type TypeError", "css p { color: red; }", "worker refused", "module worker refused", "imports NetworkError", "ended"}) {
        CHECK(line_in(got, line));
        if (!line_in(got, line)) std::fprintf(stderr, "  no line: %s\n", line);
    }
}

// import() goes on while the files come; they come side by side, and each one once
void test_import_without_waiting() {
    std::mutex lock;
    std::map<std::string, int> asked;
    TestServer srv([&](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4), js = "Content-Type: text/javascript\r\n";
        {
            const std::lock_guard<std::mutex> hold(lock);
            ++asked[path];
        }
        if (path == "/page") return html("<script>const t = performance.now(), a = import('/a.js'), b = import('/a.js'), c = import('/c.js'); console.log('at once ' + (performance.now() - t < 150));"
                                         "Promise.all([a, b, c, import('/gone.js').catch(e => e.name)]).then(([a, b, c, d]) => { console.log([a === b, a.value, c.value, d].join()); console.log('ended'); });</script>");
        if (path == "/gone.js") return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (path == "/a.js") return http_ok("import { x } from './x.js'; import { y } from './y.js'; export const value = x + y;", js);
        if (path == "/c.js") return http_ok("import { x } from './x.js'; export const value = x * 10;", js);
        return http_ok("export const x = 1, y = 2;", js);
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nended\n");
    CHECK(line_in(got, "at once true"));
    CHECK(line_in(got, "true,3,10,TypeError"));
    for (const char* path : {"/a.js", "/c.js", "/x.js", "/y.js", "/gone.js"}) CHECK(asked[path] == 1);
}

// eval(), the constructors of functions and timers with a string need 'unsafe-eval'; functions do not
void test_eval_policy() {
    struct Case { const char* policy; bool allowed; bool wasm = false; };
    static const Case cases[] = {
        {"", true},
        {"img-src 'self'", true},
        {"default-src 'self' 'unsafe-inline' 'unsafe-eval'", true},
        {"script-src 'self' 'unsafe-inline'", false},
        {"default-src 'self' 'unsafe-inline'", false},
        {"script-src 'nonce-n' 'strict-dynamic' 'self' 'unsafe-inline'; worker-src 'self'", false}, // 'strict-dynamic' says nothing on eval
        {"script-src 'nonce-n' 'strict-dynamic' 'unsafe-eval'; worker-src 'self'", true},
        {"script-src 'self' 'unsafe-inline' 'wasm-unsafe-eval'", false, true}, // for WebAssembly only
        {"default-src 'self' 'unsafe-inline' 'unsafe-eval'; script-src 'self' 'unsafe-inline'", false},
        {"script-src 'self' 'unsafe-inline' 'unsafe-eval', script-src 'self' 'unsafe-inline'", false}, // every policy has to allow it
    };
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string forms = "const at = f => { try { return f(); } catch (e) { return e.name; } }; globalThis.late = 'no'; setTimeout('late = \"yes\"', 0);"
                                  "const all = () => [at(() => (0, eval)('1')), at(() => eval('2')), at(() => new Function('return 3')()), at(() => Object.getPrototypeOf(async () => 0).constructor('') && 4), at(() => eval({ a: 5 }).a), late, at(() => new WebAssembly.Module(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0])) && 'wasm')].join();";
        const std::string js = "Content-Type: text/javascript\r\n", csp = "Content-Security-Policy: ";
        if (is("/w.js")) return http_ok(forms + "setTimeout(() => postMessage(all()), 20);", js);
        if (is("/own.js")) return http_ok("onerror = () => true; " + forms + "setTimeout(() => postMessage(all()), 20);", js + csp + "script-src 'self'\r\n");
        if (!is("/page?")) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        const std::string policy = cases[std::strtoul(req.c_str() + 10, nullptr, 10)].policy;
        return html("<script nonce=n>" + forms + "const ask = u => new Promise(r => { const w = new Worker(u); w.onmessage = e => r(e.data); w.onerror = () => r('refused'); }); setTimeout(async () => { console.log('page ' + all());"
                    "console.log('worker ' + await ask('/w.js')); console.log('own ' + await ask('/own.js')); console.log('ended'); }, 20);</script>", policy.empty() ? "" : csp + policy + "\r\n");
    });
    const std::string yes = " 1,2,3,4,5,yes,wasm", no = " EvalError,EvalError,EvalError,EvalError,5,no,", none = no + "CompileError";
    for (size_t i = 0; i < std::size(cases); ++i) {
        Browser b(800, 600, true);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page?") + std::to_string(i)));
        const std::string got = console_until(b, "\nended\n");
        CHECK(line_in(got, "page" + (cases[i].allowed ? yes : cases[i].wasm ? no + "wasm" : none)) && line_in(got, "worker" + yes) && line_in(got, "own" + none));
    }
}

// The page goes on while its Worker waits, and nothing comes from a Worker that ended
void test_worker_waits() {
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string js = "Content-Type: text/javascript\r\n";
        if (is("/slow")) ::usleep(400000);
        if (is("/long.js")) ::usleep(2300000);
        if (is("/long.js")) return http_ok("var late = 'late';", js);
        if (is("/w.js")) return http_ok("onmessage = e => { postMessage(e.data); }; fetch('/slow').then(r => r.text()).then(t => { postMessage('slow ' + t); fetch('/slow/2').then(() => postMessage('second')); });", js);
        if (is("/import.js")) return http_ok("importScripts('/long.js'); postMessage(late);", js);
        if (is("/frame ")) return html("<script>const w = new Worker('/w.js'); w.onmessage = e => { parent.console.log('frame ' + e.data); parent.heard(); }; w.postMessage('up');</script>");
        if (is("/page "))
            return html("<iframe id=f src='/frame'></iframe><script>const w = new Worker('/w.js'), gone = new Worker('/w.js');"
                        "const log = (n, x) => x.onmessage = e => { console.log(n + ' ' + e.data); if (e.data === 'second') log('i', new Worker('/import.js')); if (n === 'i') console.log('finished'); }; log('w', w); gone.onmessage = e => { console.log('gone ' + e.data); gone.terminate(); };"
                        "w.postMessage('hello'); gone.postMessage('hello'); setTimeout(() => { console.log('page'); }, 0);"
                        "var heard = () => { f.remove(); console.log('removed'); };</script>");
        return http_ok("x");
    });
    Browser b(800, 600, false);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"w hello", "gone hello", "page", "w slow x", "w second", "i late", "removed", "frame up"}) CHECK(line_in(got, line));
    CHECK(got.find("\npage\n") < got.find("\nw slow x\n"));
    CHECK(got.find("\ngone slow") == std::string::npos && got.find("\nframe slow") == std::string::npos);
}

// Text with markup in it stays text: on the page, in a frame and as the answer to a form
void test_text_documents() {
    TestServer srv([](const std::string& req) {
        const std::string body = "{\"a\":\"<script>top.postMessage('ran', '*'); console.log('ran')</script>&amp;\"}";
        const auto sent = [&](const char* type) { return http_ok(body, std::string("Content-Type: ") + type + "\r\n"); };
        if (req.find(" /json ") != std::string::npos) return sent("application/json");
        if (req.find(" /text ") != std::string::npos) return sent("Text/Plain; charset=utf-8");
        return html("<iframe src=/json></iframe><iframe src=/text></iframe><form id=f method=post action=/json></form>"
                    "<script>onmessage = (e) => console.log(e.data); onload = () => console.log([...document.querySelectorAll('iframe')].map((f) => f.contentDocument.body.textContent.length + f.contentDocument.body.firstChild.localName).join());</script>");
    });
    const auto shows_text = [](Browser& b) {
        std::string res;
        return b.js_engine().eval("document.body.children.length + document.body.firstChild.localName + document.body.textContent", &res) &&
               res == "1pre{\"a\":\"<script>top.postMessage('ran', '*'); console.log('ran')</script>&amp;\"}";
    };
    Browser b(400, 300, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/text")) && shows_text(b));
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "pre\n");
    CHECK(line_in(got, "77pre,77pre") && got.find("ran") == std::string::npos);
    b.js_engine().eval("f.submit()");
    for (int i = 0; i < 200 && !shows_text(b); ++i) b.tick_frame(true, 0.016f);
    CHECK(shows_text(b));
}

// The value of a custom element with ElementInternals
void test_custom_control_is_sent() {
    std::string sent;
    TestServer srv([&](const std::string& req) {
        if (req.rfind("POST ", 0) == 0) sent = req.substr(req.find("\r\n\r\n") + 4);
        return html("<form id=f method=post><x-x name=c></x-x><x-x></x-x><x-x name=off disabled></x-x><input name=a value=1></form><script>customElements.define('x-x', class extends HTMLElement {"
                    "static formAssociated = true; constructor() { super(); this.i = this.attachInternals(); this.i.setFormValue('v w'); } });"
                    "const d = new FormData(); d.append('k', 'x'); d.append('k', 'y'); f.children[1].i.setFormValue(d);</script>");
    });
    Browser b(400, 300, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/")));
    b.js_engine().eval("f.submit()");
    b.flush_pending_navigation();
    CHECK(sent == "c=v+w&k=x&k=y&a=1" || sent == "c=v%20w&k=x&k=y&a=1");
}

// One rule for the page and for frames: the Content-Type decides, a missing one is guessed, and with nosniff never as HTML
void test_document_types() {
    static constexpr struct { const char* path; const char* headers; const char* body; const char* shown; } kCases[] = {
        {"/xml", "Content-Type: application/xml\r\n", "<a><script>1</script></a>", "pre"},
        {"/xhtml", "Content-Type: application/xhtml+xml\r\n", "<html><body><i>x</i></body></html>", "i"},
        {"/svg", "Content-Type: image/svg+xml\r\n", "<svg xmlns='http://www.w3.org/2000/svg'></svg>", "svg"},
        {"/gif", "Content-Type: image/gif\r\nContent-Security-Policy: default-src 'none'\r\n", "GIF89a", "img"},
        {"/untyped-gif", "", "GIF89a<i>", "img"},
        {"/untyped", "", " \n<!DOCTYPE HTML><i>x</i>", "i"},
        {"/untyped-text", "", "x <i>x</i>", "pre"},
        {"/unknown", "Content-Type: */*\r\n", "<p>x</p>", "p"},
        {"/broken", "Content-Type: text\r\n", "<html><i>x</i>", "i"},
        {"/nosniff", "X-Content-Type-Options: nosniff\r\n", "<html><i>x</i>", "pre"},
        {"/plain", "Content-Type: text/plain\r\nX-Content-Type-Options: nosniff\r\n", "<html><i>x</i>", "pre"},
        {"/html", "Content-Type: text/html; charset=utf-8\r\nX-Content-Type-Options: nosniff\r\n", "<i>x</i>", "i"},
    };
    TestServer srv([](const std::string& req) {
        for (const auto& c : kCases) if (req.find(" " + std::string(c.path) + " ") != std::string::npos) return http_ok(c.body, c.headers);
        const std::string svg = "<svg xmlns='http://www.w3.org/2000/svg' id='s'><script>document.title = 'ran'</script></svg>";
        if (req.find(" /svg-script ") != std::string::npos) return http_ok(svg, "Content-Type: image/svg+xml\r\n");
        if (req.find(" /svg-policy ") != std::string::npos) return http_ok(svg, "Content-Type: image/svg+xml\r\nContent-Security-Policy: script-src 'none'\r\n");
        std::string frames;
        for (const auto& c : kCases) frames += "<iframe src=" + std::string(c.path) + "></iframe>";
        return html(frames);
    });
    Browser b(400, 300, true);
    if (!b.js_engine().available()) return;
    const auto check = [&](const char* path, const std::string& document, const char* want) {
        std::string got;
        b.js_engine().eval(document + ".body.firstElementChild.localName", &got);
        if (got != want) std::fprintf(stderr, "  %s in %s: got %s, want %s\n", path, document.c_str(), got.c_str(), want);
        CHECK(got == want);
    };
    for (const auto& c : kCases) {
        b.navigate(srv.url(c.path));
        check(c.path, "document", c.shown);
    }
    std::string title; // an SVG image is a document of the server, with its policy
    CHECK(b.navigate(srv.url("/svg-policy")) && b.js_engine().eval("document.querySelector('svg').id + document.title", &title) && title == "s");
    CHECK(b.navigate(srv.url("/svg-script")) && b.js_engine().eval("document.querySelector('svg').id + document.title", &title) && title == "sran");
    CHECK(b.navigate(srv.url("/all")));
    for (int i = 0; i < 20; ++i) b.tick_frame(true, 0.016f);
    for (size_t i = 0; i < std::size(kCases); ++i) check(kCases[i].path, "frames[" + std::to_string(i) + "].document", kCases[i].shown);
}

// A frame that a script of a frame of another site inserts loads, gets a runtime, and its messages arrive
void test_inserted_frames() {
    std::string own, other;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string both = " sandbox='allow-scripts allow-same-origin'";
        if (is("/page ")) return html("<script>onmessage = e => { console.log(e.data); console.log('ended'); }; </script><iframe src='/middle'></iframe>");
        if (is("/middle ")) return html("<iframe" + both + " src='" + other + "/core'></iframe><script>addEventListener('message', e => parent.postMessage(e.data + ' middle', '*'));</script>");
        if (is("/core ")) return html("<body><script src='/core.js' defer></script>");
        if (is("/core.js ")) return http_ok("onmessage = e => parent.postMessage(e.data + ' core', '*'); setTimeout(() => { const f = document.createElement('iframe'); f.setAttribute('sandbox', 'allow-scripts allow-same-origin');"
                                            "f.style.display = 'none'; f.src = '" + own + "/asked'; document.body.appendChild(f); }, 20);", "Content-Type: text/javascript\r\n");
        if (is("/asked ")) return html("<script>parent.postMessage('asked ' + [location.pathname, parent === top, location.ancestorOrigins.length], '*')</script>");
        return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    });
    own = srv.url("");
    other = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    CHECK(line_in(console_until(b, "\nended\n"), "asked /asked,false,3 core middle"));
}

// Every frame has a load event, whatever becomes of its address; what is around it counts on all levels
void test_frame_addresses() {
    std::string own, other;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(4, std::strlen(path), path) == 0; };
        const std::string tell = "<script>top.postMessage(location.pathname + ' ' + [...location.ancestorOrigins].length, '*')</script>";
        if (is("/gone ")) {
            const std::string body = "not here" + tell;
            return "HTTP/1.1 404 Not Found\r\nContent-Type: text/html\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        }
        if (is("/nothing ")) return std::string("HTTP/1.1 204 No Content\r\n\r\n");
        if (is("/deny ")) return html("denied" + tell, "X-Frame-Options: DENY\r\n");
        if (is("/same ")) return html("same" + tell, "X-Frame-Options: SAMEORIGIN\r\n");
        if (is("/mid ")) return html(tell + "<iframe src='" + own + "/same'></iframe><iframe src='/inner' name=deep></iframe>");
        if (is("/near ")) return html(tell + "<iframe src='/same'></iframe><iframe src='/near#x'></iframe><iframe src='/page'></iframe>");
        if (is("/inner ")) return html(tell);
        if (is("/go ")) return html(tell);
        if (!is("/page ")) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        std::string frames;
        for (const std::string& src : {own + "/gone", std::string("http://127.0.0.1:1/dead"), own + "/deny", other + "/mid", own + "/near", own + "/nothing"})
            frames += "<iframe src='" + src + "' onload=\"note('load ' + new window.URL(src).pathname + ' ' + !!contentDocument)\"></iframe>";
        return html("<script>const note = t => console.log(t); onmessage = e => note(e.data);</script>" + frames +
                    "<a id=a href='/go' target=deep>x</a><script>onload = () => { note('page'); a.click(); setTimeout(() => note('ended'), 200); }</script>");
    });
    own = srv.url("");
    other = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    const auto start = std::chrono::steady_clock::now();
    CHECK(b.navigate(srv.url("/page")));
    std::string state;
    CHECK(b.js_engine().eval("document.readyState", &state) && state == "complete" && std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
    const std::string got = console_until(b, "\nended\n");
    for (const std::string& line : {std::string("load /gone true"), std::string("/gone 1"), std::string("load /dead false"), std::string("load /deny false"), std::string("/mid 1"), std::string("load /mid false"),
                                    std::string("/near 1"), std::string("/same 2"), std::string("load /near true"), std::string("/inner 2"), std::string("page"), std::string("/go 2")})
        CHECK(line_in(got, line));
    CHECK(got.find("\n/deny") == std::string::npos && got.find("\nload /nothing") == std::string::npos && got.find("\n/near 2") == std::string::npos);
    size_t same = 0; // the one in /near; that in /mid has another site around it
    for (size_t at = got.find("\n/same 2"); at != std::string::npos; at = got.find("\n/same 2", at + 1)) ++same;
    CHECK(same == 1);
}

// The document that is still loaded counts, not the attributes that the page changes around it
void test_frame_keeps_origin() {
    std::string other_url;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 11, "GET /frame ") == 0) return html("secret");
        if (req.compare(0, 9, "GET /own ") == 0)
            return html("own<script>const n = document.body.appendChild(document.createElement('iframe'));"
                        "const at = f => { try { return !!f(); } catch (_) { return false; } };"
                        "console.log('sees page ' + [at(() => parent.document.body), at(() => top.document.body), at(() => document.cookie),"
                        "at(() => parent.Array.pageFrame.contentDocument.body)]);</script>");
        return html("<iframe id=a src='" + other_url + "/frame'></iframe><iframe id=b src='/own' sandbox='allow-scripts'></iframe>"
                    "<iframe id=c src='/own'></iframe><script>"
                    "const [a, b, c] = ['a', 'b', 'c'].map(i => document.getElementById(i)), loaded = f => new Promise(r => f.onload = r);"
                    "Array.pageFrame = document.body.appendChild(document.createElement('iframe')); document.cookie = 'k=v';"
                    "const see = f => { try { return f.contentDocument.body.textContent.trim().slice(0, 6); } catch (_) { return 'refused'; } };"
                    "Promise.all([a, b, c].map(loaded)).then(async () => {"
                    "const next = loaded(a), got = [see(a), see(b)]; b.removeAttribute('sandbox'); got.push(see(b));"
                    "a.removeAttribute('src'); got.push(see(a)); a.srcdoc = 'mine'; got.push(see(a)); a.removeAttribute('srcdoc'); a.src = '/own'; got.push(see(a));"
                    "console.log('foreign ' + got); console.log('own ' + see(c).startsWith('own')); await next; console.log('after ' + see(a).startsWith('own'));"
                    "console.log('finished'); });</script>");
    });
    other_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"foreign refused,refused,refused,refused,refused,refused", "own true", "after true", "sees page false,false,false,false", "sees page true,true,true,true", "finished"}) CHECK(line_in(got, line));
}

// A click or a form in a frame navigates that frame, unless its target says otherwise and the sandbox lets it
void test_frame_navigation_targets() {
    std::string page_url, frame_url;
    const std::string link = "<body style='margin:0'><a style='display:block;height:60px' ";
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(0, std::strlen(path), path) == 0; };
        if (is("GET /self ")) return html(link + "href='next?by=self'>go</a>");
        if (is("GET /top ")) return html(link + "target=_top href='/next?by=top'>go</a>");
        if (is("GET /parent ")) return html(link + "target=_parent href='/next?by=parent'>go</a>");
        if (is("GET /base ")) return html("<base target=_top>" + link + "href='/next?by=base'>go</a>");
        if (is("GET /other ")) return html(link + "target=side href='/next?by=other'>go</a>");
        if (is("GET /form ")) return html("<form method=post action='" + page_url + "/posted'><input name=a value=1></form><script>document.forms[0].submit()</script>");
        if (is("GET /ownform ")) return html("<form method=post action='posted'></form><script>document.forms[0].submit()</script>");
        if (is("GET /button ")) return html("<body style='margin:0'><form action='/wrong' target=_top><button style='display:block;width:200px;height:60px' "
                                            "formaction='/posted' formmethod=post formtarget=_self>go</button></form>");
        if (is("GET /script ")) return html("<script>top.location = '/next?by=script'</script>");
        if (is("GET /next") || is("POST /posted ")) return html("<script>console.log('arrived')</script>");
        return html("page", "Set-Cookie: st=1; Path=/; SameSite=Strict\r\nSet-Cookie: lx=1; Path=/\r\n");
    });
    page_url = srv.url("");
    frame_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    // Loads a page with this frame, clicks into it and tells where the page is and what the frame asked for
    const auto run = [&](const std::string& path, const std::string& attrs, const std::string& want, const std::string& more = "") {
        CHECK(b.navigate(page_url + "/start"));
        const size_t before = srv.requests(want).size();
        CHECK(b.load_html("<body style='margin:0'><iframe id=f " + attrs + " style='display:block;border:0;width:300px;height:100px' src='" +
                          frame_url + path + "'></iframe>" + more, Url::parse(page_url + "/start")));
        b.render_software();
        click_at(b, 20, 20);
        for (int i = 0; i < 30; ++i) {
            b.tick_frame();
            ::usleep(2000);
        }
        const auto all = srv.requests(want);
        const std::string where = b.current_url().path == "/start" ? "stays " : "leaves ";
        if (all.size() == before) return where + "blocked";
        const std::string& q = all.back();
        return where + std::to_string(all.size() - before) + " " + header_of(q, "Sec-Fetch-Dest") + " " + header_of(q, "Origin") + " " +
               header_of(q, "Referer") + " " + header_of(q, "Cookie");
    };
    const std::string from = " " + frame_url;
    CHECK(run("/self", "", "GET /next?by=self ") == "stays 1 iframe (none)" + from + "/self (none)");
    CHECK(run("/self", "sandbox", "GET /next?by=self ") == "stays 1 iframe (none) (none) (none)");
    CHECK(run("/top", "", "GET /next?by=top ") == "leaves 1 document (none)" + from + "/top (none)");
    CHECK(run("/parent", "", "GET /next?by=parent ") == "leaves 1 document (none)" + from + "/parent (none)");
    CHECK(run("/base", "", "GET /next?by=base ") == "leaves 1 document (none)" + from + "/base (none)");
    for (const char* path : {"/top", "/parent", "/base"})
        CHECK(run(path, "sandbox='allow-scripts allow-same-origin'", "GET /next?by=" + std::string(path + 1) + " ") == "stays blocked");
    for (const char* flag : {"allow-top-navigation", "allow-top-navigation-by-user-activation"})
        CHECK(run("/top", "sandbox='" + std::string(flag) + "'", "GET /next?by=top ") == "leaves 1 document (none) (none) (none)");
    // Without a click only the full permission counts
    CHECK(run("/script", "sandbox='allow-scripts allow-top-navigation-by-user-activation'", "GET /next?by=script ") == "stays blocked");
    // The sandbox of the loaded document counts, not what the attribute says later
    CHECK(run("/top", "sandbox='allow-scripts'", "GET /next?by=top ", "<script>f.onload = () => f.removeAttribute('sandbox')</script>") == "stays blocked");
    CHECK(run("/top", "", "GET /next?by=top ", "<script>f.onload = () => f.setAttribute('sandbox', '')</script>") ==
          "leaves 1 document (none)" + from + "/top (none)");
    // A frame must not steer another frame of the page
    CHECK(run("/other", "sandbox", "GET /next?by=other ", "<iframe name=side src='/plain'></iframe>") == "stays blocked");
    // Forms: the origin of the frame, "null" when it is sandboxed, never the page's
    CHECK(run("/form", "", "POST /posted ") == "stays 1 iframe" + from + from + "/ (none)");
    CHECK(run("/form", "sandbox='allow-scripts allow-forms'", "POST /posted ") == "stays 1 iframe null (none) (none)");
    CHECK(run("/form", "sandbox='allow-scripts'", "POST /posted ") == "stays blocked");
    CHECK(run("/button", "", "POST /posted ") == "stays 1 iframe" + from + from + "/button (none)");
    CHECK(run("/ownform", "", "POST /posted ") == "stays 1 iframe" + from + from + "/ownform (none)");
}

// A redirect must not lead a request past the content security policy of the page
void test_csp_after_redirects() {
    TestServer other([](const std::string& req) {
        const bool js = req.find(".js ") != std::string::npos;
        return http_ok(js ? "console.log('script ' + document.currentScript.id)" : "answer",
                       std::string("Access-Control-Allow-Origin: *\r\nContent-Type: ") + (js ? "text/javascript" : "text/plain") + "\r\n");
    });
    const std::string o = other.url("", "localhost");
    TestServer page([&](const std::string& req) {
        if (const size_t p = req.find("/to?n="); p != std::string::npos && p < 8)
            return "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nConnection: close\r\nLocation: " + o + req.substr(p + 6, req.find(' ', p) - p - 6) + "\r\n\r\n";
        return html("<img src='/to?n=/i.svg'><link rel=stylesheet href='/to?n=/c.css'><iframe src='/to?n=/frame'></iframe>"
                    "<script id=plain src='/to?n=/plain.js'></script><script id=trusted nonce=k src='/to?n=/trusted.js'></script><script nonce=k>"
                    "const t = (n, u) => fetch(u).then(r => r.text()).then(x => console.log(n + ' ' + x), () => console.log(n + ' blocked'));"
                    "t('direct', '" + o + "/else').then(() => t('path', '/to?n=/else')).then(() => t('again', '/to?n=/else')).then(() => console.log('finished'));</script>",
                    "Content-Security-Policy: default-src 'self'; script-src 'self' 'nonce-k'; connect-src 'self' " + o + "/listed/\r\n");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(page.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"script trusted", "direct blocked", "path answer", "again answer", "finished"}) CHECK(line_in(got, line));
    for (const char* path : {"/i.svg", "/c.css", "/frame", "/plain.js"}) {
        CHECK(!page.requests(std::string("GET /to?n=") + path + " ").empty());
        CHECK(other.requests(std::string("GET ") + path + " ").empty());
    }
}

// CSP 3, HTML "policy container": a document has the policies of its header and its <meta> elements, one without an
// address of its own also those of its maker; all it asks for has to meet them
void test_frame_policies() {
    const std::vector<std::string> kinds = {"img", "background", "fontface", "fontscript", "sheet", "script", "module", "import", "media", "fetch", "xhr", "worker"};
    std::string self, away;
    // Everything from both servers, the other one first
    const auto content = [&](const std::string& name) {
        std::string s = "<style>@font-face{font-family:A;src:url(AWAY/fontface)}@font-face{font-family:S;src:url(SELF/fontface)}"
                        "#a{font-family:A;background:url(AWAY/background)}#s{font-family:S;background:url(SELF/background)}</style>"
                        "<link rel=stylesheet href=AWAY/sheet><link rel=stylesheet href=SELF/sheet><p id=a>A</p><p id=s>S</p>"
                        "<img src=AWAY/img><img src=SELF/img><audio id=am src=AWAY/media.mp4></audio><audio id=sm src=SELF/media.mp4></audio>"
                        "<script src=AWAY/script></script><script src=SELF/script></script><script type=module src=AWAY/module></script><script type=module src=SELF/module></script>"
                        "<script>for (const o of ['AWAY', 'SELF']) { const s = document.createElement('style'), p = document.createElement('p'), f = 'F' + o.length + o.indexOf('localhost');"
                        "s.textContent = '@font-face{font-family:' + f + ';src:url(' + o + '/fontscript)}'; p.style.fontFamily = f; p.textContent = 'A'; document.head.append(s); document.body.append(p);"
                        "const x = new XMLHttpRequest(); x.open('GET', o + '/xhr'); x.send(); fetch(o + '/fetch').catch(() => 0); import(o + '/import').catch(() => 0); }"
                        "for (const m of ['am', 'sm']) { try { const p = document.getElementById(m).play(); if (p) p.catch(() => 0); } catch (e) {} }"
                        "try { new Worker(URL.createObjectURL(new Blob(['fetch(\"AWAY/worker\").catch(() => 0).then(() => fetch(\"SELF/worker\"))']))); } catch (e) {}</script>";
        for (const auto& [from, to] : {std::pair<std::string, std::string>{"AWAY", away + "/r/" + name}, {"SELF", self + "/r/" + name}})
            for (size_t p; (p = s.find(from)) != std::string::npos;) s.replace(p, from.size(), to);
        return s;
    };
    const auto answer = [](const std::string& req) {
        const bool js = has(req.substr(0, req.find("\r\n")), "/script ") || has(req.substr(0, req.find("\r\n")), "/module ") || has(req.substr(0, req.find("\r\n")), "/import ");
        return http_ok(js ? "1;" : "", std::string("Access-Control-Allow-Origin: *\r\nContent-Type: ") + (js ? "text/javascript" : "text/css") + "\r\n");
    };
    const std::string rule = "default-src 'self' 'unsafe-inline' blob:", meta = "<meta http-equiv=Content-Security-Policy content=\"" + rule + "\">";
    const auto quoted = [](std::string s) { // in an attribute with single quotes
        for (size_t p = 0; (p = s.find_first_of("&'", p)) != std::string::npos; ++p) s.replace(p, 1, s[p] == '&' ? "&amp;" : "&#39;");
        return s;
    };
    const auto text = [](std::string s) { // in a script, between back quotes
        for (size_t p = 0; (p = s.find("</script")) != std::string::npos;) s.replace(p, 2, "<\\/");
        return "`" + s + "`";
    };
    TestServer other(answer);
    TestServer own([&](const std::string& req) {
        const size_t from = req.find('/') + 1;
        const std::string path = req.substr(from, req.find(' ', from) - from), name = path.substr(path.find('/') + 1);
        const bool strict = !has(name, "free"), inherit = has(name, "inherit");
        if (path.compare(0, 2, "r/") == 0) return answer(req);
        const std::string policy = "Content-Security-Policy: " + rule + "; frame-src * data:\r\n";
        const std::string own_meta = strict && !inherit ? meta : "", body = "<!doctype html><head>" + own_meta + "</head><body>" + content(name);
        if (path.compare(0, 6, "frame/") == 0)
            return http_ok(has(name, "header") ? content(name) : body, "Content-Type: text/html\r\n" + (strict && has(name, "header") ? policy : std::string{}));
        std::string frame = "<iframe src='/frame/" + name + "'></iframe>";
        if (has(name, "srcdoc")) frame = "<iframe srcdoc='" + quoted(body) + "'></iframe>";
        if (has(name, "data")) frame = "<script>const f = document.createElement('iframe'); f.src = 'data:text/html,' + encodeURIComponent(" + text(body) + "); document.body.append(f);</script>";
        if (has(name, "blank")) frame = "<iframe id=f></iframe><script>f.contentDocument.open(); f.contentDocument.write(" + text(body) + "); f.contentDocument.close();</script>";
        return html("<!doctype html><body>" + frame, strict && inherit ? policy : "");
    });
    self = own.url("");
    away = other.url("", "localhost");
    const auto run = [&](const std::string& name) {
        Browser b(800, 600, true);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(own.url("/page/" + name)));
        const auto missing = [&](TestServer& srv) {
            std::string out;
            for (const std::string& k : kinds) if (srv.requests("GET /r/" + name + "/" + k).empty()) out += " " + k;
            return out;
        };
        const bool strict = !has(name, "free");
        for (int i = 0; i < 150 && !(missing(own).empty() && (strict || missing(other).empty())); ++i) {
            b.tick_frame();
            b.update();
            ::usleep(10000);
        }
        std::string came;
        for (const std::string& k : kinds) if (!other.requests("GET /r/" + name + "/" + k).empty()) came += " " + k;
        const std::string left = missing(own), wrong = strict ? came : missing(other);
        if (!left.empty() || !wrong.empty()) std::printf("  frame %s: not from its own site:%s, %s:%s\n", name.c_str(), left.c_str(), strict ? "against the policy" : "not from the other", wrong.c_str());
        CHECK(left.empty() && wrong.empty());
    };
    for (const char* kind : {"header", "meta", "srcdoc", "blank", "data"}) {
        run(std::string("free-") + kind);
        run(kind);
        if (std::strcmp(kind, "header") != 0 && std::strcmp(kind, "meta") != 0) run(std::string("inherit-") + kind);
    }
}

// A <meta> counts from the moment it comes into the head, also by a script, and for good; scripts in the text need 'unsafe-inline'
void test_policy_elements() {
    TestServer srv([](const std::string& req) {
        const std::string put = "const who = location.pathname.slice(1), put = (where, v) => { const m = document.createElement('meta'); m.httpEquiv = 'Content-Security-Policy'; m.content = v; where.append(m); return m; };"
                                "const ask = n => fetch('/' + n).then(() => top.console.log(who + ' ' + n + ' yes'), () => top.console.log(who + ' ' + n + ' no'));"
                                "(async () => { await ask('first'); put(document.body, \"connect-src 'none'\"); await ask('body'); const m = put(document.head, \"connect-src 'none'\");"
                                "await ask('head'); m.remove(); await ask('removed'); top.console.log(who + ' ended'); })();";
        if (has(req, "GET /frame ")) return html("<!doctype html><body><script>" + put + "</script>");
        if (has(req, "GET /inline ")) return html("<!doctype html><body><script>top.console.log('inline ran')</script><script nonce=n>top.console.log('nonce ran')</script><script src=/file.js></script>", "Content-Security-Policy: script-src 'self' 'nonce-n'\r\n");
        if (has(req, "GET /file.js ")) return http_ok("top.console.log('file ran')", "Content-Type: text/javascript\r\n");
        if (has(req, "GET /page ")) return html("<!doctype html><body><iframe src=/inline></iframe><iframe src=/frame></iframe><script>onload = () => { " + put + "}</script>");
        if (has(req, "GET /none ")) return html("<!doctype html><body><script>const add = (name, src) => { const f = document.createElement('iframe'); f.onload = () => { try { console.log(name + ' ' + f.contentDocument.URL); } catch (e) {} };"
                                                "f.src = src; document.body.append(f); }; add('first', 'about:blank'); add('other', '/inner');"
                                                "setTimeout(() => console.log('none ended'), 300)</script>", "Content-Security-Policy: frame-src 'none'\r\n");
        if (has(req, "GET /written ")) return html("<!doctype html><body><iframe id=w></iframe><script nonce=n>const d = document.getElementById('w').contentDocument; d.open();"
                                                   "d.write('<script>top.console.log(\"written ran\")<\\/script><script nonce=n>top.console.log(\"written nonce ran\")<\\/script>'); d.close();"
                                                   "console.log('written ended')</script>", "Content-Security-Policy: script-src 'nonce-n'\r\n");
        return http_ok("x");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/none")));
    const std::string none = console_until(b, "\nnone ended\n");
    for (const char* line : {"first about:blank", "none ended"}) CHECK(line_in(none, line));
    CHECK(srv.requests("GET /inner").empty());
    CHECK(b.navigate(srv.url("/written")));
    const std::string written = console_until(b, "\nwritten ended\n");
    CHECK(line_in(written, "written nonce ran") && !line_in(written, "written ran"));
    CHECK(b.navigate(srv.url("/page")));
    console_until(b, "\nframe ended\n");
    const std::string got = console_until(b, "\npage ended\n");
    for (const char* line : {"nonce ran", "file ran", "frame first yes", "frame body yes", "frame head no", "frame removed no", "page first yes", "page body yes", "page head no", "page removed no"})
        CHECK(line_in(got, line));
    CHECK(!line_in(got, "inline ran"));
}

// One string for HTTP, the page, its frames and workers
void test_one_user_agent() {
    CHECK(accept_language("en-US,en") == "en-US,en;q=0.9" && accept_language("de") == "de" && accept_language("a,b,c,d,e,f,g,h,i,j,k").ends_with(",j;q=0.1,k;q=0.1"));
    TestServer srv([](const std::string&) {
        return http_ok("<iframe srcdoc=\"<script>parent.frameUa = navigator.userAgent</script>\"></iframe>", "Content-Type: text/html\r\n");
    });
    for (DeviceProfile prof : {DeviceProfile::Desktop, DeviceProfile::Tablet, DeviceProfile::Mobile}) {
        Browser b(800, 600, true, prof);
        CHECK(b.navigate(srv.url("/ua")));
        const std::string sent = srv.requests("GET /ua ").back();
        const size_t at = sent.find("\r\nUser-Agent: ") + 14;
        const std::string ua = sent.substr(at, sent.find("\r\n", at) - at);
        CHECK(has(ua, " Chrome/" BRWSR_CHROME_MAJOR ".0.0.0 ") && has(ua, " " BRWSR_NAME "/" BRWSR_VERSION) && has(ua, " Mobile ") == (prof == DeviceProfile::Mobile));
        CHECK(has(ua, "Android") == (prof != DeviceProfile::Desktop));
        if (!b.js_engine().available()) continue;
        b.js_engine().eval("var w = new Worker('data:text/javascript,postMessage(navigator.userAgent)');"
                           "w.onmessage = e => { window.workerUa = e.data; };");
        for (int i = 0; i < 20; ++i) b.tick_frame();
        std::string got;
        CHECK(b.js_engine().eval("navigator.userAgent", &got) && got == ua);
        CHECK(b.js_engine().eval("String(window.frameUa)", &got) && got == ua);
        CHECK(b.js_engine().eval("String(window.workerUa)", &got) && got == ua);
        CHECK(b.js_engine().eval("'Mozilla/' + navigator.appVersion", &got) && got == ua);
        CHECK(b.js_engine().eval("[navigator.userAgentData.mobile, navigator.userAgentData.platform].join()", &got) &&
              got == (prof == DeviceProfile::Desktop ? "false," BRWSR_UADATA_PLATFORM : prof == DeviceProfile::Tablet ? "false,Android" : "true,Android"));
        // What the rule of Chrome gives for 159; each BRWSR_CHROME_MAJOR has its own order and third brand
        const std::string brands = "[{\"brand\":\"" BRWSR_BRAND "\",\"version\":\"159\"},{\"brand\":\"Not/A)Brand\",\"version\":\"8\"},"
                                   "{\"brand\":\"Chromium\",\"version\":\"159\"}]";
        CHECK(has(sent, "\r\nAccept-Language: " + accept_language() + "\r\n"));
        CHECK(b.js_engine().eval("navigator.language + ' ' + navigator.languages", &got) && got == BRWSR_LANGUAGE " " BRWSR_LANGUAGES);
        CHECK(b.js_engine().eval("navigator.vendor", &got) && got == BRWSR_VENDOR);
        CHECK(b.js_engine().eval("JSON.stringify(navigator.userAgentData.brands)", &got) && got == brands);
        CHECK(b.js_engine().eval("Object.isFrozen(navigator.userAgentData.brands)", &got) && got == "true");
        b.js_engine().eval("navigator.userAgentData.getHighEntropyValues([]).then(v => { window.uaValues = JSON.stringify(v.brands); })");
        b.tick_frame();
        CHECK(b.js_engine().eval("String(window.uaValues)", &got) && got == brands);
    }
}

// Advertising is not asked, the services for the consent of the visitor are
void test_blocked_hosts() {
    TestServer srv([](const std::string&) { return html(""); });
    Browser b(800, 600, true);
    CHECK(b.navigate(srv.url("/page")));
    if (!b.js_engine().available()) return;
    const auto refused = [&](const std::string& host) {
        b.js_engine().eval("fetch('https://" + host + "/a.js', { mode: 'no-cors' }).catch(() => {})");
        for (const auto& line : b.console_messages()) if (has(line, "Blocked request of https://" + host + "/a.js: tracker")) return true;
        return false;
    };
    CHECK(refused("www.googletagmanager.com.invalid") && refused("static.criteo.invalid"));
    CHECK(!refused("sourcepoint.theguardian.invalid") && !refused("cdn.consentmanager.net.invalid"));
}

// Audio and video obey media-src like images obey img-src
void test_media_src() {
    TestServer other([](const std::string&) { return http_ok("x", "Content-Type: audio/wav\r\n"); });
    TestServer page([&](const std::string& req) {
        if (req.compare(0, 10, "GET /page ") != 0) return http_ok("x", "Content-Type: audio/wav\r\n");
        return html("<audio src='" + other.url("/foreign.wav", "localhost") + "'></audio>"
                    "<video src='" + other.url("/foreign.mp4", "localhost") + "'></video><audio src='/own.wav'></audio>",
                    "Content-Security-Policy: media-src 'self'\r\n");
    });
    Browser b(800, 600, true);
    CHECK(b.navigate(page.url("/page")));
    // Audio is fetched by a thread of its own; what the page allows comes last
    for (int i = 0; i < 500 && page.requests("GET /own.wav ").empty(); ++i) {
        b.tick_frame();
        ::usleep(10000);
    }
    CHECK(!page.requests("GET /own.wav ").empty());
    ::usleep(200000);
    CHECK(other.requests("GET ").empty());
}

// A closed shadow root is nowhere on its host; it and the host's class last as long as the root is in use
void test_closed_shadow_root() {
    TestServer srv([](const std::string&) {
        return html("<div id=o></div><div id=c></div><script>const o = document.getElementById('o'), c = document.getElementById('c');"
                    "const sro = o.attachShadow({ mode: 'open' }), src = c.attachShadow({ mode: 'closed' }); src.innerHTML = '<b>hidden</b>';"
                    "const seen = []; for (let x = c; x; x = Object.getPrototypeOf(x)) for (const k of Reflect.ownKeys(x)) {"
                    "let v; try { v = c[k]; } catch (_) {} if (v === src || v instanceof ShadowRoot) seen.push(String(k)); }"
                    "console.log('closed ' + [c.shadowRoot, c.__brwsr_shadowRoot, seen.length]);"
                    "console.log('open ' + [o.shadowRoot === sro, sro.host === o, src.host === c, (() => { try { o.attachShadow({ mode: 'open' }); } catch (e) { return e.name; } })()]);"
                    "c.__brwsr_shadowRoot = sro; console.log('set ' + (c.shadowRoot === null)); delete c.__brwsr_shadowRoot;"
                    "let ends = 0; class H extends HTMLElement { constructor() { super(); } hi() { return 'class'; } } customElements.define('h-h', H);"
                    "class I extends HTMLElement { connectedCallback() { ++ends; } disconnectedCallback() { ++ends; } } customElements.define('i-i', I);"
                    "src.appendChild(document.createElement('i-i')); c.remove(); console.log('inner ' + ends);"
                    "const root = document.createElement('h-h').attachShadow({ mode: 'closed' });"
                    "let n = 0; const churn = () => { for (let i = 0; i < 60000; ++i) ({ a: [i], b: {} }); if (++n < 20) setTimeout(churn, 1);"
                    "else { console.log('host ' + root.host.hi()); console.log('finished'); } }; churn();</script>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"closed ,,0", "open true,true,true,NotSupportedError", "set true", "inner 2", "host class"}) CHECK(line_in(got, line));
}

// A script that is taken out again in the task that put it in loads and runs all the same
void test_script_removed_at_once() {
    TestServer srv([](const std::string& req) {
        if (req.compare(0, 9, "GET /page") == 0)
            return html("<body><script>const add = (src, async) => { const s = document.createElement('script'); s.async = async; s.src = src; s.onload = () => console.log('load ' + src); s.onerror = () => console.log('error ' + src); document.body.append(s); s.remove(); };"
                        "add('/first', true); onload = () => setTimeout(() => { add('/one', true); add('/two', false); add('/none', true); }, 20);</script>");
        if (req.compare(0, 9, "GET /none") == 0) return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        const std::string js = "console.log('ran " + req.substr(4, req.find(' ', 4) - 4) + "');";
        return "HTTP/1.1 200 OK\r\nContent-Type: text/javascript\r\nContent-Length: " + std::to_string(js.size()) + "\r\n\r\n" + js;
    });
    Browser b(800, 600, false);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    std::string got = console_until(b, "\nload /one\n") + console_until(b, "\nload /two\n") + console_until(b, "\nerror /none\n");
    for (const char* line : {"ran /first", "load /first", "ran /one", "load /one", "ran /two", "load /two", "error /none"}) CHECK(line_in(got, line));
}

// Elements that were removed while they load get their events, although no script refers to them
void test_loading_elements_stay() {
    std::string wav("RIFF\x24\x1f\0\0WAVEfmt \x10\0\0\0\1\0\1\0\x40\x1f\0\0\x40\x1f\0\0\1\0\x08\0data\0\x1f\0\0", 44);
    wav.append(0x1f00, '\x80');
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 9, "GET /page") == 0)
            return html("<body><script>const add = (tag, src, name, on) => { let el = document.createElement(tag); if (tag === 'video') { document.body.insertAdjacentHTML('beforeend', '<video src=' + src + '></video>'); el = document.body.lastChild; } el.addEventListener(on, () => console.log(name)); if (tag === 'script') { el.async = true; el.src = src; document.body.append(el); } };"
                        "onload = () => setTimeout(() => { add('script', '/one', 'script', 'load'); add('script', '/none', 'no script', 'error'); add('video', '/sound', 'sound', 'loadedmetadata');"
                        "setTimeout(() => { document.body.textContent = ''; console.log('removed'); }, 100); }, 20);</script>");
        ::usleep(500000);
        if (req.compare(0, 8, "GET /one") == 0) return std::string("HTTP/1.1 200 OK\r\nContent-Type: text/javascript\r\nContent-Length: 10\r\n\r\nvar x = 1;");
        if (req.compare(0, 10, "GET /sound") == 0) return "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: " + std::to_string(wav.size()) + "\r\n\r\n" + wav;
        return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    });
    Browser b(800, 600, false); // only an interactive one loads scripts and media while the page runs
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    std::string got;
    const char* const lines[] = {"removed", "script", "no script", "sound"};
    for (int i = 0; i < 200 && !std::all_of(std::begin(lines), std::end(lines), [&](const char* l) { return got.find("\n" + std::string(l) + "\n") != std::string::npos; }); ++i) {
        b.js_engine().runtimes_are_separate(); // collects
        got = console_until(b, "\n");
    }
    for (const char* line : lines) CHECK(line_in(got, line));
    CHECK(got.find("\nremoved\n") < got.find("\nscript\n") && got.find("\nremoved\n") < got.find("\nsound\n"));
}

// Media that scripts put into a document as markup loads, in frames, too; the load goes on when the element leaves, its sound stops
void test_inserted_media() {
    std::string wav("RIFF\x24\x1f\0\0WAVEfmt \x10\0\0\0\1\0\1\0\x40\x1f\0\0\x40\x1f\0\0\1\0\x08\0data\0\x1f\0\0", 44);
    wav.append(0x1f00, '\x80');
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 9, "GET /page") == 0)
            return html("<body><div id=box></div><iframe id=f srcdoc='<p>x</p>'></iframe><script>const note = (el, name) => { for (const t of ['loadedmetadata', 'pause']) el.addEventListener(t, () => console.log(name + ' ' + t)); return el; };"
                        "onload = () => setTimeout(() => { box.innerHTML = '<video src=/a></video><audio preload=none src=/none></audio><video></video>'; note(box.firstChild, 'markup');"
                        "const late = note(box.lastChild, 'source'); setTimeout(() => { late.innerHTML = '<source src=/b>'; }, 30);"
                        "const d = document.getElementById('f').contentDocument; d.body.innerHTML = '<video src=/c></video>'; note(d.body.firstChild, 'frame');"
                        "const gone = note(box.appendChild(document.createElement('video')), 'gone'); gone.addEventListener('loadedmetadata', () => { gone.play(); gone.remove(); setTimeout(() => console.log('paused ' + gone.paused), 100); }); gone.src = '/d'; }, 20);</script>");
        return "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: " + std::to_string(wav.size()) + "\r\n\r\n" + wav;
    });
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page")));
        std::string got = console_until(b, "\npaused true\n");
        for (int i = 0; i < 100 && (!has(got, "source loaded") || !has(got, "markup loaded") || !has(got, "frame loaded")); ++i) {
            ::usleep(5000);
            got = console_until(b, "\n");
        }
        for (const char* line : {"markup loadedmetadata", "source loadedmetadata", "frame loadedmetadata", "gone loadedmetadata", "gone pause", "paused true"}) CHECK(line_in(got, line));
        CHECK(srv.requests("GET /none").empty());
    }
}

// Media that cannot be loaded sends one error event, for each source that was set
void test_media_errors() {
    TestServer srv([](const std::string& req) {
        if (req.compare(0, 9, "GET /page") == 0)
            return html("<body><video id=v src='/markup.mp4'></video><video id=s><source src='/child.webm'><source src='/second.webm'></video><script>const names = [];"
                        "for (const el of [v, s, ...s.children]) el.addEventListener('error', () => console.log((el.id || el.getAttribute('src')) + ' ' + (el.error ? el.error.code + ' ' + (el.error === el.error) + ' ' + (el.error instanceof MediaError) : el.error)));"
                        "const a = new Audio(), log = [], next = ['/broken.wav', '/broken.wav', '', 'http://blocked.test/x.wav']; a.src = '/gone.mp3'; log.push('later');"
                        "a.onerror = () => { log.push(a.error.code + a.currentSrc.replace(/.*[/]/, ' ')); const to = next.shift(); if (to) a.src = to; else if (to === '') a.load(); else { console.log(log.join('|')); setTimeout(() => console.log('finished'), 100); } };</script>",
                        "Content-Security-Policy: media-src 'self'\r\n");
        if (req.compare(0, 11, "GET /broken") == 0) return std::string("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: 4\r\n\r\nRIFF");
        return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    });
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page")));
        const std::string got = console_until(b, "\nfinished\n");
        for (const char* line : {"v 4 true true", "/child.webm undefined", "/second.webm undefined", "later|4 gone.mp3|4 broken.wav|4 broken.wav|4 broken.wav|4 x.wav"}) CHECK(line_in(got, line));
        CHECK(got.find("\ns ") == std::string::npos && got.find("v 4") == got.rfind("v 4") && got.find("/child.webm") == got.rfind("/child.webm"));
        CHECK(got.find("/child.webm") < got.find("/second.webm") && got.find("/second.webm") == got.rfind("/second.webm"));
    }
}

// play() without data waits for it, and its promise says how it went
void test_play_before_data() {
    std::string wav("RIFF\x24\x1f\0\0WAVEfmt \x10\0\0\0\1\0\1\0\x40\x1f\0\0\x40\x1f\0\0\1\0\x08\0data\0\x1f\0\0", 44);
    wav.append(0x1f00, '\x80');
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 9, "GET /page") == 0)
            return html("<body><video id=v src='/sound.mp4'></video><video id=l><source src='/gone.mp4'><source src='/sound.mp4'></video><video id=x><source src='/gone.mp4'></video><video id=y><source src='/gone.mp4'></video><script>let open = 11;  const say = (name, p) => p.then(() => console.log(name + ' plays'), (e) => console.log(name + ' ' + e.name)).then(() => { if (!--open) console.log('finished'); });"
                        "for (const n of ['play', 'waiting', 'playing', 'pause']) v.addEventListener(n, () => console.log('v ' + n));"
                        "say('v', v.play()); console.log('v ' + v.paused); v.pause(); say('v2', v.play());"
                        "const n = new Audio(); say('none', n.play()); console.log('none ' + n.paused); setTimeout(() => { n.src = '/sound.wav'; say('later', n.play()); }, 100);"
                        "const m = document.createElement('audio'), ms = new MediaSource(); m.src = URL.createObjectURL(ms); say('source', m.play());"
                        "ms.onsourceopen = () => fetch('/sound.wav').then((r) => r.arrayBuffer()).then((w) => { console.log('source ' + m.readyState); ms.addSourceBuffer('audio/wav').appendBuffer(w); });"
                        "const g = new Audio('/gone.wav'); say('gone', g.play()); const o = new Audio(); say('stopped', o.play()); o.pause(); say('again', o.play()); o.src = '/sound.wav'; say('list', l.play()); say('one more', x.play()); say('load', y.play());"
                        "x.firstChild.onerror = () => { x.play().then(() => console.log('also plays')); setTimeout(() => { console.log('x ' + x.networkState + ' ' + x.paused); const s = document.createElement('source'); s.src = '/sound.mp4'; x.append(s); }, 100); }; y.firstChild.onerror = () => { y.firstChild.onerror = null; y.load(); };</script>");
        if (req.compare(0, 10, "GET /sound") == 0) return "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: " + std::to_string(wav.size()) + "\r\n\r\n" + wav;
        return std::string("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    });
    for (const bool headless : {true, false}) {
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/page")));
        const std::string got = console_until(b, "\nfinished\n");
        for (const char* line : {"v false", "v play", "v pause", "v playing", "v2 plays", "none false", "none AbortError", "later plays", "source 0", "source plays", "gone NotSupportedError", "stopped AbortError", "again AbortError", "list plays", "x 3 false", "one more plays", "also plays", "load AbortError"}) {
            if (!line_in(got, line)) std::fprintf(stderr, "  no \"%s\" in%s\n", line, got.c_str());
            CHECK(line_in(got, line));
        }
        CHECK(!line_in(got, "none plays") && !line_in(got, "stopped plays"));
    }
}

// Answers reach the scripts of pages and Workers as they arrive; the values are those of
// Chromium, but for state 2 of XMLHttpRequest and the reason of abort(), which are those of the standards
constexpr const char* kStreamSteps = R"STREAM(
const go = (k, n = 1) => fetch('/go?' + k).then((r) => r.text()).then(() => n > 1 ? go(k, n - 1) : 0); // the server sends the next part
const sleep = (ms) => new Promise((r) => setTimeout(r, ms)), said = async (r) => (await r).text();
const name = (p) => p.then((v) => 'no error ' + v, (e) => e.name), str = (u) => new TextDecoder().decode(u);
async function steps(log, w) {
  const part = {
    async reader() {
      const r = await fetch('/drip?' + w + 'a'), rd = r.body.getReader(), out = [r.status, r.bodyUsed];
      for (let i = 0; i < 3; i++) { const p = rd.read(); go(w + 'a'); const s = await p; out.push(s.done ? 'done' : str(s.value)); }
      await rd.closed;
      return out + ' ' + r.bodyUsed;
    },
    async text() {
      const r = await fetch('/drip?' + w + 'b'), p = r.text(); go(w + 'b', 3);
      return await p + ' ' + r.bodyUsed + ' ' + r.body.locked + ' ' + await name(r.text());
    },
    async clone() {
      const r = await fetch('/drip?' + w + 'c'), c = r.clone(); go(w + 'c', 3);
      return (await Promise.all([r.text(), c.blob().then((b) => b.size)])).join();
    },
    async owned() { // the page may write into its bytes: nobody else has them
      const get = (k) => { const r = fetch('/drip?' + w + k); go(w + k, 3); return r; }, r = await get('o'), c = r.clone(), u = await r.bytes(); u[0] = 65;
      const v = await (await get('p')).bytes(), b = await (await get('q')).arrayBuffer();
      return str(u) + ' ' + await c.text() + ' ' + str(v) + v.buffer.byteLength + ' ' + b.constructor.name + str(new Uint8Array(b));
    },
    async byob() { // into a buffer of the page
      const r = await fetch('/drip?' + w + 'n'), rd = r.body.getReader({ mode: 'byob' }), out = []; let buffer = new ArrayBuffer(4); go(w + 'n', 3);
      for (let s; !(s = await rd.read(new Uint8Array(buffer, 1, 2))).done; buffer = s.value.buffer) out.push(str(s.value));
      return out.join('') + ' ' + buffer.detached + ' ' + r.bodyUsed;
    },
    async iterate() {
      const r = await fetch('/drip?' + w + 'i'); go(w + 'i', 3); let all = '';
      const rd = r.body.pipeThrough(new TextDecoderStream()).getReader();
      for (let s; !(s = await rd.read()).done;) all += s.value;
      return all;
    },
    async abort() {
      const ac = new AbortController(), r = await fetch('/drip?' + w + 'd', { signal: ac.signal }), rd = r.body.getReader();
      go(w + 'd'); const one = str((await rd.read()).value), p = name(rd.read()), closed = name(rd.closed);
      ac.abort();
      return one + ' ' + await p + ' ' + await closed + ' ' + await said(fetch('/gone?' + w + 'd'));
    },
    async unread() {
      const ac = new AbortController(), r = await fetch('/drip?' + w + 'e', { signal: ac.signal });
      ac.abort('why');
      return await r.text().catch((e) => e) + ' ' + await said(fetch('/gone?' + w + 'e'));
    },
    async cancel() {
      const r = await fetch('/drip?' + w + 'f'), rd = r.body.getReader(); go(w + 'f'); await rd.read();
      return await rd.cancel() + ' ' + (await rd.read()).done + ' ' + await said(fetch('/gone?' + w + 'f'));
    },
    async short() {
      const r = await fetch('/short?' + w);
      return r.status + ' ' + await name(r.text());
    },
    async late() { // all of it was there before anybody read
      const r = await fetch('/drip?' + w + 'g'); await go(w + 'g', 3); await sleep(50);
      const rd = r.body.getReader(); let all = '';
      for (let s; !(s = await rd.read()).done;) all += str(s.value);
      return all;
    },
    async tail() { // the last bytes and the end at once, while a read waits
      const rd = (await fetch('/tail?' + w + 'h')).body.getReader(), p = rd.read(); go(w + 'h');
      return str((await p).value) + ' ' + (await rd.read()).done;
    },
    async broken() {
      const rd = (await fetch('/short?' + w + 'r')).body.getReader(), first = str((await rd.read()).value);
      return first + ' ' + await name(rd.read()) + ' ' + await name(rd.closed);
    },
    async empty() { const r = await fetch('/empty'); return r.status + ' ' + (r.body === null) + ' [' + await r.text() + ']'; },
    async flood() {
      const r = await fetch('/flood?' + w); await sleep(400);
      const sent = await said(fetch('/sent?' + w)), rd = r.body.getReader(), first = (await rd.read()).value;
      await rd.cancel();
      return (sent > 0 && sent < 40e6) + ' ' + (first.length > 0 && first instanceof Uint8Array);
    },
    xhr(path = '/drip?' + w + 'x', type = '', stop = '', mime = '') {
      return new Promise((done) => {
        const x = new XMLHttpRequest(), out = [], k = path.split('?')[1]; x.open('GET', path); x.responseType = type; if (mime) x.overrideMimeType(mime);
        let state = 0;
        x.onreadystatechange = () => { if (state !== x.readyState) out.push((state = x.readyState) + ':' + (type ? x.response && x.response.byteLength : x.responseText)); };
        x.onprogress = (e) => { out.push('p' + e.loaded + '/' + e.total + e.lengthComputable); if (stop) x.abort(); else go(k); };
        for (const t of ['load', 'error', 'abort']) x['on' + t] = (e) => out.push(t + e.loaded);
        x.onloadend = () => done(out.join(' ')); x.send(); go(k);
      });
    },
    split() { return part.xhr('/split?' + w + 's'); },
    latin() { return part.xhr('/latin?' + w + 'l'); },
    retyped() { return part.xhr('/latin?' + w + 'm', '', '', 'text/html'); },
    bytes() { return part.xhr('/drip?' + w + 'y', 'arraybuffer'); },
    stopped() { return part.xhr('/drip?' + w + 'z', '', 'stop'); },
    cut() { return part.xhr('/short?' + w + 'q'); },
    events() {
      return new Promise((done) => {
        const k = w + 'v', es = new EventSource('/events?' + k), out = [es.readyState];
        const take = (e) => { out.push(e.type + '=' + e.data + '/' + e.lastEventId + (e.origin === location.origin)); if (e.data === 'end') { es.close(); out.push(es.readyState); done(out.join(' ')); } else go(k); };
        es.onopen = () => out.push('open' + es.readyState); es.onmessage = take; es.addEventListener('ping', take);
        es.onerror = () => out.push('error' + es.readyState);
      });
    },
    wrong() {
      return new Promise((done) => { const es = new EventSource('/empty'), out = []; es.onopen = () => out.push('open'); es.onerror = () => { out.push('error' + es.readyState); setTimeout(() => done(out.join(' ')), 50); }; });
    }
  };
  for (const k in part) log(w + k + ': ' + await part[k]());
}
)STREAM";

void test_streamed_answers() {
    struct State { int go = 0; bool gone = false; size_t sent = 0; };
    std::mutex mu;
    std::map<std::string, State> states;
    const auto key = [](const std::string& req) { return req.substr(req.find('?') + 1, req.find(" HTTP/") - req.find('?') - 1); };
    TestServer srv([&](const std::string& req) {
        if (has(req, "GET /steps.js ")) return http_ok(kStreamSteps, "Content-Type: text/javascript\r\n");
        if (has(req, "GET /work.js ")) return http_ok("importScripts('/steps.js'); steps(postMessage, 'w-').then(() => postMessage('finished'), (e) => postMessage(String(e)));", "Content-Type: text/javascript\r\n");
        if (has(req, "GET /empty ")) return http_ok("");
        if (has(req, "GET /page ")) return html("<script src=/steps.js></script><script>const held = fetch('/drip?held'); addEventListener('load', () => console.log('loaded'));"
                                                "steps((t) => console.log(t), '').catch((e) => console.log(String(e))).then(() => { const w = new Worker('/work.js'); w.onerror = (e) => console.log('bad ' + e.message); w.onmessage = (e) => console.log(e.data); });</script>");
        const std::lock_guard held(mu);
        if (has(req, "GET /go?")) ++states[key(req)].go;
        return http_ok(has(req, "GET /sent?") ? std::to_string(states[key(req)].sent) : std::string());
    }, [&](const std::string& req, const TestServer::Send& send) {
        const std::string k = key(req);
        const auto wait = [&](int n) { // until the page has asked for part n
            for (;; std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
                if (!send("")) return false;
                const std::lock_guard held(mu);
                if (states[k].go >= n) return true;
            }
        };
        const std::string chunked = "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nTransfer-Encoding: chunked\r\nContent-Type: ";
        if (has(req, "GET /drip?")) {
            const bool all = send(chunked + "text/plain\r\n\r\n") && wait(1) && send("3\r\none\r\n") && wait(2) && send("3\r\ntwo\r\n") && wait(3) && send("0\r\n\r\n");
            const std::lock_guard held(mu);
            states[k].gone = !all;
        } else if (has(req, "GET /tail?")) {
            send(chunked + "text/plain\r\n\r\n") && wait(1) && send("3\r\nend\r\n0\r\n\r\n");
        } else if (has(req, "GET /split?")) {
            send("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\n") && wait(1) && send("a\xe2\x82") && wait(2) && send("\xac!");
        } else if (has(req, "GET /latin?")) {
            send("HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=iso-8859-1\r\nContent-Length: 2\r\n\r\n") && wait(1) && send("\xe4") && wait(2) && send("\xf6");
        } else if (has(req, "GET /short?")) {
            send("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 100\r\n\r\npartial");
        } else if (has(req, "GET /flood?")) {
            for (bool on = send("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\n"); on; on = send(std::string(65536, 'x'))) {
                const std::lock_guard held(mu);
                states[k].sent += 65536;
            }
        } else if (has(req, "GET /events?")) {
            const size_t at = req.find("Last-Event-ID: ");
            const std::string head = chunked + "text/event-stream\r\nConnection: close\r\n\r\n", last = at == std::string::npos ? "" : req.substr(at + 15, req.find("\r\n", at) - at - 15);
            const auto chunk = [&](const std::string& s) { std::ostringstream n; n << std::hex << s.size(); return send(n.str() + "\r\n" + s + "\r\n"); };
            if (last.empty()) send(head) && chunk("retry: 50\n\n: nothing\nid: 7\xc3\xa4\ndata: a\ndata: b\n") && chunk("\n") && wait(1) && chunk("event: ping\r\ndata: c\r\n\r") && wait(2) && chunk("\ndata: lost") && send("0\r\n\r\n");
            else send(head) && chunk("data: " + last + "\n\ndata: end\n\n") && wait(100);
        } else if (has(req, "GET /gone?")) {
            bool gone = false;
            for (int i = 0; i < 5000 && !gone; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                const std::lock_guard held(mu);
                gone = states[k].gone;
            }
            send(http_ok(gone ? "gone" : "still there"));
        } else return false;
        return true;
    });
    for (const bool headless : {false, true}) {
        {
            const std::lock_guard held(mu);
            states.clear();
        }
        Browser b(800, 600, headless);
        if (!b.js_engine().available()) return;
        const auto start = std::chrono::steady_clock::now();
        CHECK(b.navigate(srv.url("/page")));
        if (!headless) CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5)); // one answer stays open all the time
        const std::string got = console_until(b, "\nfinished\n");
        for (const std::string w : {"", "w-"})
            for (const char* line : {"reader: 200,false,one,two,done true",
                                     "text: onetwo true true TypeError",
                                     "clone: onetwo,6",
                                     "owned: Anetwo onetwo onetwo6 ArrayBufferonetwo",
                                     "byob: onetwo true true",
                                     "iterate: onetwo",
                                     "abort: one AbortError AbortError gone",
                                     "unread: why gone",
                                     "cancel: undefined true gone",
                                     "short: 200 TypeError",
                                     "late: onetwo",
                                     "tail: end true",
                                     "broken: partial TypeError TypeError",
                                     "empty: 200 false []",
                                     "flood: true true",
                                     "xhr: 2: 3:one p3/0false p6/0false 4:onetwo load6",
                                     "split: 2: 3:a p3/5true p5/5true 4:a\xe2\x82\xac! load5",
                                     "latin: 2: 3:\xc3\xa4 p1/2true p2/2true 4:\xc3\xa4\xc3\xb6 load2",
                                     "retyped: 2: 3:\xc3\xa4 p1/2true p2/2true 4:\xc3\xa4\xc3\xb6 load2",
                                     "bytes: 2:null 3:null p3/0false p6/0false 4:6 load6",
                                     "stopped: 2: 3:one p3/0false 4: abort0",
                                     "cut: 2: 3:partial p7/100true 4: error0",
                                     "events: 0 open1 message=a\nb/7\xc3\xa4" "true ping=c/7\xc3\xa4" "true error0 open1 message=7\xc3\xa4/7\xc3\xa4" "true message=end/7\xc3\xa4" "true 2",
                                     "wrong: error2"})
                CHECK(line_in(got, w + line));
        CHECK(line_in(got, "loaded"));
    }
}

// preload=none: nothing is asked for until a script wants it; the values are those of Chromium
void test_preload_none() {
    std::string wav("RIFF\x24\x1f\0\0WAVEfmt \x10\0\0\0\1\0\1\0\x40\x1f\0\0\x40\x1f\0\0\1\0\x08\0data\0\x1f\0\0", 44);
    wav.append(0x1f00, '\x80');
    std::mutex lock;
    std::string asked;
    TestServer srv([&](const std::string& req) {
        if (req.compare(0, 10, "GET /sound") == 0) {
            const std::lock_guard held(lock);
            asked += req[req.find('?') + 1];
            return "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: " + std::to_string(wav.size()) + "\r\n\r\n" + wav;
        }
        if (req.compare(0, 10, "GET /held ") == 0)
            return html("<body><video autoplay muted preload=none src='/sound.mp4?a'></video><video id=n preload=none src='/sound.mp4?n'></video><script>const seen = []; for (const t of ['loadstart', 'suspend', 'error']) n.addEventListener(t, () => { seen.push(t); if (seen.length > 1) console.log('told ' + seen); });</script>");
        return html(R"HTML(<body><video id=n preload=none src='/sound.mp4?n'></video><video id=p preload=none src='/sound.mp4?p'></video><video id=q preload=none src='/sound.mp4?q'></video><video id=s preload=none><source src='/sound.mp4?s'></video>
            <video id=u preload=none src='/sound.mp4?u'></video><video id=a preload=none autoplay muted src='/sound.mp4?a'></video><video id=r preload=none src='/sound.mp4?r'></video><script>
            const made = document.createElement('video'), all = { n, p, q, s, u, r, made }; made.preload = 'none'; made.src = '/sound.mp4?d';
            const events = {}, state = () => Object.entries(all).map(([k, v]) => k + v.networkState + v.readyState + v.currentSrc.slice(-1)).join(' ');
            for (const k in all) { events[k] = []; for (const type of ['loadstart', 'suspend', 'canplay', 'error']) all[k].addEventListener(type, () => events[k].push(type)); }
            setTimeout(() => {
              console.log('held ' + state()); console.log('events ' + Object.values(events).map(e => e.join('+'))); console.log('ask');
              setTimeout(() => {
                p.play().then(() => console.log('p plays')); q.load(); s.preload = 'auto'; u.autoplay = true; r.removeAttribute('preload'); made.preload = 'metadata';
                setTimeout(() => { console.log('ready ' + Object.entries(all).filter(([, v]) => v.readyState).map(([k]) => k)); console.log('n ' + events.n);
                  made.preload = 'none'; made.src = '/sound.mp4?e'; setTimeout(() => { console.log('next ' + made.networkState + made.readyState + made.currentSrc.slice(-1));
                  const v = document.createElement('video'), d = [v.preload]; for (const t of ['bogus', '', 'NONE']) { v.setAttribute('preload', t); d.push(v.preload); } console.log('words ' + d); console.log('finished'); }, 200); }, 600);
              }, 100); }, 300);</script>)HTML");
    });
    {
        Browser b(800, 600, true); // the timers of the page run while it loads, and no media does then
        if (!b.js_engine().available()) return;
        CHECK(b.navigate(srv.url("/held")));
        const std::string got = console_until(b, "\ntold loadstart,suspend\n");
        CHECK(line_in(got, "told loadstart,suspend"));
        const std::lock_guard held(lock);
        CHECK(asked.find_first_not_of('a') == std::string::npos && !asked.empty());
        asked.clear();
    }
    Browser b(800, 600, false);
    CHECK(b.navigate(srv.url("/page")));
    std::string got = console_until(b, "\nask\n");
    {
        const std::lock_guard held(lock);
        CHECK(asked == "a");
    }
    got += console_until(b, "\nfinished\n");
    for (const char* line : {"held n10n p10p q10q s10s u10u r10r made10d", "events loadstart+suspend,loadstart+suspend,loadstart+suspend,loadstart+suspend,loadstart+suspend,loadstart+suspend,loadstart+suspend",
                             "p plays", "ready p,q,s,r,made", "n loadstart,suspend", "next 10e", "words metadata,metadata,auto,none"})
        CHECK(line_in(got, line));
    const std::lock_guard held(lock);
    std::sort(asked.begin(), asked.end());
    asked.erase(std::unique(asked.begin(), asked.end()), asked.end()); // a file may come in parts
    CHECK(asked == "adpqrs");
}

// The address of a collected wrapper may go to any new object: that one must not stand for the node
void test_node_identity_after_gc() {
    TestServer srv([](const std::string&) {
        return html(R"JS(<script>
const text = Object.getOwnPropertyDescriptor(Node.prototype, 'textContent').get, refs = [], plain = [];
const is = o => { try { return text.call(o) === 'node'; } catch (_) { return false; } };
// The parent keeps these nodes, but nobody keeps their wrappers
const home = document.createElement('div');
let live = document.createElement('p'), round = 0, wrong = 0; live.textContent = 'node';
const step = () => {
  for (let i = 0; i < 5000; ++i) {
    const e = document.createElement('i'); e.textContent = 'node'; e.style.color = 'red'; e.classList.add('x'); e.dataset.k = 'v';
    if (i % 2) home.appendChild(e); else if (i % 50 === 0) refs.push(new WeakRef(e));
  }
  for (let i = 0; i < 60000; ++i) ({ a: [i], b: {} });
  for (let i = 0; i < 20000; ++i) { const o = i % 2 ? {} : { x: i }; plain.push(o); }
  if (++round < 12) return setTimeout(step, 1);
  for (const o of plain) if (is(o)) ++wrong;
  console.log('collected ' + (refs.filter(r => !r.deref()).length > 0));
  console.log('wrong ' + wrong + ' live ' + is(live)); console.log('nodes ' + (home.childNodes.length === 30000 && is(home.lastChild)));
  console.log('finished');
};
step();
</script>)JS");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const char* line : {"collected true", "wrong 0 live true", "nodes true", "finished"}) CHECK(line_in(got, line));
}

// Subresources of a frame are requests of the frame, never of the page around it
void test_frame_requests() {
    std::string page_url, frame_url;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* path) { return req.compare(0, std::strlen(path), path) == 0; };
        if (is("GET /page ")) return html("<iframe src='" + frame_url + "/frame'></iframe><iframe sandbox='allow-scripts' src='" + page_url + "/box'></iframe>");
        if (is("GET /frame "))
            return html("<link rel=stylesheet href='" + page_url + "/f.css'><script src='" + page_url + "/f.js'></script><script src='/own.js'></script>");
        if (is("GET /box ")) return html("<script src='" + page_url + "/box.js'></script>");
        if (is("GET /f.css ")) return http_ok("b { color: red }", "Content-Type: text/css\r\n");
        if (has(req.substr(0, req.find('\r')), ".js "))
            return http_ok("console.log('ran " + req.substr(5, req.find(' ', 5) - 5) + "')", "Content-Type: text/javascript\r\n");
        return html("first", "Set-Cookie: st=1; Path=/; SameSite=Strict\r\nSet-Cookie: lx=1; Path=/\r\n");
    });
    page_url = srv.url("");
    frame_url = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(frame_url + "/first") && b.navigate(page_url + "/first") && b.navigate(page_url + "/page"));
    for (const char* line : {"\nran f.js\n", "\nran own.js\n", "\nran box.js\n"}) CHECK(has(console_until(b, line), line));
    const auto kind = [&](const std::string& path) {
        const std::string q = srv.last("GET " + path + " ");
        return header_of(q, "Sec-Fetch-Site") + " " + header_of(q, "Sec-Fetch-Dest") + " " + header_of(q, "Referer") + " " + header_of(q, "Cookie");
    };
    CHECK(kind("/f.js") == "cross-site script " + frame_url + "/ (none)");
    CHECK(kind("/f.css") == "cross-site style " + frame_url + "/ (none)");
    CHECK(kind("/own.js") == "same-origin script " + frame_url + "/frame (none)");
    CHECK(kind("/box.js") == "cross-site script (none) (none)");
}

#ifdef SIGPIPE
volatile std::sig_atomic_t g_sigpipes = 0;
#endif

void test_no_sigpipe() {
    TestServer srv([](const std::string&) { return std::string(); });
#ifdef SIGPIPE
    auto prev = std::signal(SIGPIPE, [](int) { g_sigpipes = g_sigpipes + 1; });
#endif
    HttpRequest req;
    req.url = Url::parse(srv.url("/abort"));
    req.method = "POST";
    req.body.assign(16u << 20, 'x');
    for (int i = 0; i < 4; ++i) {
        HttpClient c;
        CHECK(!c.send(req).ok());
    }
#ifdef SIGPIPE
    std::signal(SIGPIPE, prev);
    CHECK(g_sigpipes == 0);
#endif
}

void test_hsts() {
    // 1. RFC 6797 Strict-Transport-Security header parsing
    HstsDirective d;
    CHECK(parse_hsts_header("max-age=31536000", d) && d.valid && d.max_age == 31536000 && !d.include_subdomains);
    CHECK(parse_hsts_header("max-age=31536000; includeSubDomains; preload", d) && d.valid &&
          d.max_age == 31536000 && d.include_subdomains);
    CHECK(parse_hsts_header("MAX-AGE=\"86400\" ; INCLUDESUBDOMAINS ;", d) && d.valid &&
          d.max_age == 86400 && d.include_subdomains);
    CHECK(parse_hsts_header("max-age=0", d) && d.valid && d.max_age == 0 && !d.include_subdomains);
    CHECK(!parse_hsts_header("includeSubDomains", d));
    CHECK(!parse_hsts_header("max-age=10; max-age=20", d));
    CHECK(!parse_hsts_header("max-age=10; includeSubDomains; includeSubDomains", d));
    CHECK(!parse_hsts_header("max-age=10; includeSubDomains=true", d));
    CHECK(!parse_hsts_header("max-age=-1", d));
    CHECK(!parse_hsts_header("max-age=abc", d));
    CHECK(!parse_hsts_header("max-age=\"123", d));

    // 2. HstsStore matching, includeSubDomains, expiry, max-age=0 removal, IP exclusion, serialization
    HstsStore store;
    const int64_t t0 = 1700000000LL;
    // Ignored on plain HTTP and IP literals
    CHECK(!store.process_header(Url::parse("http://example.com/"), "max-age=3600", t0));
    CHECK(!store.process_header(Url::parse("https://127.0.0.1/"), "max-age=3600", t0));
    CHECK(!store.process_header(Url::parse("https://[::1]/"), "max-age=3600", t0));
    CHECK(store.size() == 0);

    // Exact host without includeSubDomains
    CHECK(store.process_header(Url::parse("https://example.com/"), "max-age=60", t0));
    CHECK(store.should_upgrade("example.com", t0));
    CHECK(store.should_upgrade("EXAMPLE.COM.", t0 + 59));
    CHECK(!store.should_upgrade("sub.example.com", t0));
    CHECK(!store.should_upgrade("example.com", t0 + 60)); // expired

    // Parent host with includeSubDomains
    CHECK(store.process_header(Url::parse("https://bank.example/"), "max-age=3600; includeSubDomains", t0));
    CHECK(store.should_upgrade("bank.example", t0));
    CHECK(store.should_upgrade("api.bank.example", t0));
    CHECK(store.should_upgrade("deep.api.bank.example", t0));
    CHECK(!store.should_upgrade("notbank.example", t0));

    Url u1 = Url::parse("http://api.bank.example:80/login?x=1");
    CHECK(store.upgrade_url(u1, t0));
    CHECK(u1.scheme == "https" && u1.port == 0 && u1.str() == "https://api.bank.example/login?x=1");

    Url u2 = Url::parse("http://api.bank.example:8080/v1");
    CHECK(store.upgrade_url(u2, t0));
    CHECK(u2.scheme == "https" && u2.port == 8080);

    // Serialize / deserialize round-trip
    const std::string dumped = store.serialize(t0);
    HstsStore restored;
    CHECK(restored.deserialize(dumped, t0) == 1);
    CHECK(restored.should_upgrade("api.bank.example", t0));
    HstsStore expired_restore;
    CHECK(expired_restore.deserialize(dumped, t0 + 4000) == 0);

    // max-age=0 removal
    CHECK(store.process_header(Url::parse("https://bank.example/"), "max-age=0", t0 + 10));
    CHECK(!store.should_upgrade("bank.example", t0 + 10));
    CHECK(!store.should_upgrade("api.bank.example", t0 + 10));

    // 3. HttpClient HSTS persistence + pre-send upgrade before Mixed Content check
    HttpClient c;
    CHECK(c.record_hsts(Url::parse("https://hsts.invalid/"), "max-age=3600; includeSubDomains"));
    CHECK(c.hsts_should_upgrade("sub.hsts.invalid"));
    TestDir td("hsts");
    const std::string hsts_file = td.path + "/hsts_store.tsv";
    CHECK(c.save_hsts(hsts_file));
    HttpClient c2;
    CHECK(c2.load_hsts(hsts_file));
    CHECK(c2.hsts_should_upgrade("sub.hsts.invalid"));

    // Without HSTS, http:// subresource from https:// is blocked as active mixed content immediately.
    HttpRequest mix_req;
    mix_req.url = Url::parse("http://sub.hsts.invalid:25/script.js");
    mix_req.policy.origin = "https://site.invalid";
    mix_req.policy.mode = RequestMode::NoCors;
    mix_req.policy.destination = RequestDestination::Script;
    // With HSTS in c2, http:// is upgraded to https:// before bad-port/mixed-content checks!
    const HttpResponse upgraded = c2.send(mix_req, 0);
    CHECK(upgraded.final_url.scheme == "https");
    CHECK(has(upgraded.error, "port")); // upgraded to https://, then stopped cleanly by bad-port 25 (no DNS/network!)
}

void test_framing_policy() {
    CHECK(parse_x_frame_options("DENY") == XFrameOptions::Deny);
    CHECK(parse_x_frame_options("sameorigin") == XFrameOptions::SameOrigin);
    CHECK(parse_x_frame_options("SAMEORIGIN, SAMEORIGIN") == XFrameOptions::SameOrigin);
    CHECK(parse_x_frame_options("SAMEORIGIN, DENY") == XFrameOptions::Deny);
    CHECK(parse_x_frame_options("ALLOWALL") == XFrameOptions::None);

    const Url frame = Url::parse("https://frame.example/embed");
    const std::unordered_map<std::string, std::string> deny_hdr{{"x-frame-options", "DENY"}};
    const std::unordered_map<std::string, std::string> same_hdr{{"x-frame-options", "SAMEORIGIN"}};

    // Top-level (empty ancestors) is always allowed
    CHECK(is_framing_allowed(deny_hdr, frame, {}));
    CHECK(!is_framing_allowed(deny_hdr, frame, {"https://frame.example"}));
    CHECK(is_framing_allowed(same_hdr, frame, {"https://frame.example"}));
    CHECK(!is_framing_allowed(same_hdr, frame, {"https://other.example"}));
    CHECK(!is_framing_allowed(same_hdr, frame, {"https://frame.example", "https://other.example"}));
    CHECK(!is_framing_allowed(same_hdr, frame, {"null"}));

    // CSP frame-ancestors evaluation & precedence over X-Frame-Options
    const std::unordered_map<std::string, std::string> csp_none{
        {"content-security-policy", "frame-ancestors 'none'"}};
    const std::unordered_map<std::string, std::string> csp_self{
        {"content-security-policy", "frame-ancestors 'self'"}};
    const std::unordered_map<std::string, std::string> csp_hosts{
        {"content-security-policy", "frame-ancestors https://*.trusted.example https://partner.example:8443"}};
    const std::unordered_map<std::string, std::string> csp_overrides_xfo{
        {"x-frame-options", "DENY"},
        {"content-security-policy", "frame-ancestors https://allowed.example"}};
    const std::unordered_map<std::string, std::string> csp_default_only{
        {"content-security-policy", "default-src 'none'"}};
    const std::unordered_map<std::string, std::string> csp_multi{
        {"content-security-policy", "frame-ancestors https://*.example, frame-ancestors https://a.example"}};

    CHECK(!is_framing_allowed(csp_none, frame, {"https://frame.example"}));
    CHECK(is_framing_allowed(csp_self, frame, {"https://frame.example"}));
    CHECK(!is_framing_allowed(csp_self, frame, {"http://frame.example"}));
    CHECK(!is_framing_allowed(csp_self, frame, {"null"}));
    CHECK(is_framing_allowed(csp_hosts, frame, {"https://app.trusted.example"}));
    CHECK(is_framing_allowed(csp_hosts, frame, {"https://partner.example:8443"}));
    CHECK(!is_framing_allowed(csp_hosts, frame, {"https://trusted.example"}));
    CHECK(!is_framing_allowed(csp_hosts, frame, {"http://app.trusted.example"}));
    CHECK(!is_framing_allowed(csp_hosts, frame, {"https://evil.example"}));
    // CSP frame-ancestors obsoletes X-Frame-Options: DENY
    CHECK(is_framing_allowed(csp_overrides_xfo, frame, {"https://allowed.example"}));
    CHECK(!is_framing_allowed(csp_overrides_xfo, frame, {"https://frame.example"}));
    // default-src never falls back for frame-ancestors
    CHECK(is_framing_allowed(csp_default_only, frame, {"https://other.example"}));
    // Multi-policy intersection
    CHECK(is_framing_allowed(csp_multi, frame, {"https://a.example"}));
    CHECK(!is_framing_allowed(csp_multi, frame, {"https://b.example"}));

    // Live Browser iframe enforcement test
    std::string page_origin, other_origin;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* p) { return req.compare(0, std::strlen(p), p) == 0; };
        if (is("GET /page ")) {
            return html("<iframe src='/deny'></iframe>"
                        "<iframe src='" + other_origin + "/same'></iframe>"
                        "<iframe src='/same'></iframe>"
                        "<iframe src='" + other_origin + "/csp_allow'></iframe>"
                        "<iframe src='/csp_none'></iframe>"
                        "<script>setTimeout(() => console.log('done'), 120);</script>");
        }
        if (is("GET /deny ")) return html("<script>console.log('ran deny')</script>", "X-Frame-Options: DENY\r\n");
        if (is("GET /same ")) return html("<script>console.log('ran same ' + location.hostname)</script>", "X-Frame-Options: SAMEORIGIN\r\n");
        if (is("GET /csp_allow ")) {
            return html("<script>console.log('ran csp_allow')</script>",
                        "X-Frame-Options: DENY\r\nContent-Security-Policy: frame-ancestors " + page_origin + "\r\n");
        }
        if (is("GET /csp_none ")) return html("<script>console.log('ran csp_none')</script>", "Content-Security-Policy: frame-ancestors 'none'\r\n");
        return http_ok("ok");
    });
    page_origin = srv.url("");
    other_origin = srv.url("", "localhost");
    Browser b(800, 600, true);
    if (b.js_engine().available()) {
        CHECK(b.navigate(page_origin + "/page"));
        for (const char* line : {"\nran same 127.0.0.1\n", "\nran csp_allow\n", "\ndone\n"}) {
            CHECK(has(console_until(b, line), line));
        }
        const std::string got = console_until(b, "\ndone\n");
        CHECK(!has(got, "\nran deny\n"));
        CHECK(!has(got, "\nran same localhost\n"));
        CHECK(!has(got, "\nran csp_none\n"));
    }
}

void test_nosniff_and_mime() {
    CHECK(has_nosniff({{"x-content-type-options", "nosniff"}}));
    CHECK(has_nosniff({{"X-Content-Type-Options", "NOSNIFF"}}));
    CHECK(has_nosniff({{"x-content-type-options", "other, nosniff"}}));
    CHECK(!has_nosniff({{"x-content-type-options", "sniff"}}));
    CHECK(!has_nosniff({}));

    CHECK(is_valid_script_mime("text/javascript"));
    CHECK(is_valid_script_mime("application/javascript; charset=utf-8"));
    CHECK(is_valid_script_mime("TEXT/ECMASCRIPT"));
    CHECK(!is_valid_script_mime("text/plain"));
    CHECK(!is_valid_script_mime("text/html"));
    CHECK(!is_valid_script_mime("application/json"));
    CHECK(!is_valid_script_mime(""));

    CHECK(is_valid_style_mime("text/css"));
    CHECK(is_valid_style_mime("TEXT/CSS; charset=utf-8"));
    CHECK(!is_valid_style_mime("text/plain"));

    CHECK(is_valid_image_mime("image/png"));
    CHECK(is_valid_image_mime("image/svg+xml; charset=utf-8"));
    CHECK(is_valid_image_mime("image/webp"));
    CHECK(!is_valid_image_mime("image/"));
    CHECK(!is_valid_image_mime("text/plain"));

    TestServer srv([](const std::string& req) {
        const auto is = [&](const char* p) { return req.compare(0, std::strlen(p), p) == 0; };
        if (is("GET /bad.js "))
            return http_ok("alert(1)", "Content-Type: text/plain\r\nX-Content-Type-Options: nosniff\r\nCache-Control: max-age=60\r\n");
        if (is("GET /ok.js "))
            return http_ok("var x=1;", "Content-Type: text/javascript; charset=utf-8\r\nX-Content-Type-Options: nosniff\r\n");
        if (is("GET /sniff.js "))
            return http_ok("var y=2;", "Content-Type: text/plain\r\n");
        if (is("GET /bad.css "))
            return http_ok("body{}", "Content-Type: text/html\r\nX-Content-Type-Options: nosniff\r\n");
        if (is("GET /ok.css "))
            return http_ok("body{}", "Content-Type: text/css\r\nX-Content-Type-Options: nosniff\r\n");
        return http_ok("ok");
    });

    HttpClient c;
    auto make_req = [&](const char* path, RequestDestination dest) {
        HttpRequest r;
        r.url = Url::parse(srv.url(path));
        r.policy.origin = srv.url("");
        r.policy.mode = RequestMode::NoCors;
        r.policy.destination = dest;
        return r;
    };

    // Cached under Empty succeeds, then Script/Worker on same URL still blocked by nosniff!
    CHECK(c.send(make_req("/bad.js", RequestDestination::Empty)).ok());
    const HttpResponse r_script = c.send(make_req("/bad.js", RequestDestination::Script));
    CHECK(!r_script.ok() && has(r_script.error, "nosniff"));
    const HttpResponse r_worker = c.send(make_req("/bad.js", RequestDestination::Worker));
    CHECK(!r_worker.ok() && has(r_worker.error, "nosniff"));
    CHECK(c.send(make_req("/ok.js", RequestDestination::Script)).ok());
    CHECK(c.send(make_req("/ok.js", RequestDestination::Worker)).ok());
    CHECK(c.send(make_req("/sniff.js", RequestDestination::Script)).ok());
    const HttpResponse r_css = c.send(make_req("/bad.css", RequestDestination::Style));
    CHECK(!r_css.ok() && has(r_css.error, "nosniff"));
    CHECK(c.send(make_req("/ok.css", RequestDestination::Style)).ok());

    // Batch fetch also enforces nosniff per-destination even when sharing the HTTP cache
    const auto batch = c.fetch_batch_shared(
        {make_req("/bad.js", RequestDestination::Empty), make_req("/bad.js", RequestDestination::Script)});
    CHECK(batch.size() == 2 && batch[0] && batch[0]->ok());
    CHECK(batch[1] && !batch[1]->ok() && has(batch[1]->error, "nosniff"));
}

void test_referrer_policy() {
    ReferrerPolicy rp{};
    CHECK(parse_referrer_policy("no-referrer", rp) && rp == ReferrerPolicy::NoReferrer);
    CHECK(parse_referrer_policy("no-referrer, strict-origin-when-cross-origin", rp) &&
          rp == ReferrerPolicy::StrictOriginWhenCrossOrigin);
    CHECK(parse_referrer_policy("origin, future-unknown-token", rp) && rp == ReferrerPolicy::Origin);
    CHECK(!parse_referrer_policy("unknown-only", rp) && rp == ReferrerPolicy::StrictOriginWhenCrossOrigin);
    CHECK(!parse_referrer_policy("", rp) && rp == ReferrerPolicy::StrictOriginWhenCrossOrigin);

    const std::string ref_https = "https://alice:secret@a.example/dir/page?q=1#frag";
    const std::string ref_clean = "https://a.example/dir/page?q=1";
    const std::string ref_orig  = "https://a.example/";
    const Url same_https  = Url::parse("https://a.example/other");
    const Url cross_https = Url::parse("https://b.example/other");
    const Url down_http   = Url::parse("http://b.example/other");

    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::NoReferrer).empty());
    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::NoReferrerWhenDowngrade) == ref_clean);
    CHECK(compute_referer(ref_https, cross_https, ReferrerPolicy::NoReferrerWhenDowngrade) == ref_clean);
    CHECK(compute_referer(ref_https, down_http, ReferrerPolicy::NoReferrerWhenDowngrade).empty());

    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::Origin) == ref_orig);
    CHECK(compute_referer(ref_https, down_http, ReferrerPolicy::Origin) == ref_orig);

    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::OriginWhenCrossOrigin) == ref_clean);
    CHECK(compute_referer(ref_https, cross_https, ReferrerPolicy::OriginWhenCrossOrigin) == ref_orig);
    CHECK(compute_referer(ref_https, down_http, ReferrerPolicy::OriginWhenCrossOrigin) == ref_orig);

    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::SameOrigin) == ref_clean);
    CHECK(compute_referer(ref_https, cross_https, ReferrerPolicy::SameOrigin).empty());

    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::StrictOrigin) == ref_orig);
    CHECK(compute_referer(ref_https, down_http, ReferrerPolicy::StrictOrigin).empty());

    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::StrictOriginWhenCrossOrigin) == ref_clean);
    CHECK(compute_referer(ref_https, cross_https, ReferrerPolicy::StrictOriginWhenCrossOrigin) == ref_orig);
    CHECK(compute_referer(ref_https, down_http, ReferrerPolicy::StrictOriginWhenCrossOrigin).empty());

    CHECK(compute_referer(ref_https, same_https, ReferrerPolicy::UnsafeUrl) == ref_clean);
    CHECK(compute_referer(ref_https, down_http, ReferrerPolicy::UnsafeUrl) == ref_clean);

    // Live HttpClient wire Referer verification (including redirect Referrer-Policy override)
    TestServer srv([](const std::string& req) {
        if (req.compare(0, 10, "GET /redir") == 0) {
            return http_ok("", "Location: /final\r\nReferrer-Policy: no-referrer\r\n", "302 Found");
        }
        return http_ok("ok");
    });
    HttpClient c;
    auto send_with_rp = [&](const char* path, ReferrerPolicy pol) {
        HttpRequest r;
        r.url = Url::parse(srv.url(path));
        r.policy.origin = srv.url("");
        r.policy.referrer = srv.url("/doc/secret?k=1#hash");
        r.policy.referrer_policy = pol;
        r.policy.mode = RequestMode::NoCors;
        r.policy.destination = RequestDestination::Empty;
        CHECK(c.send(r).ok());
        return header_of(srv.last(std::string("GET ") + path + " "), "Referer");
    };
    CHECK(send_with_rp("/a", ReferrerPolicy::NoReferrer) == "(none)");
    CHECK(send_with_rp("/b", ReferrerPolicy::Origin) == srv.url("/"));
    CHECK(send_with_rp("/c", ReferrerPolicy::SameOrigin) == srv.url("/doc/secret?k=1"));
    // Redirect sets Referrer-Policy: no-referrer for /final hop
    HttpRequest rred;
    rred.url = Url::parse(srv.url("/redir"));
    rred.policy.origin = srv.url("");
    rred.policy.referrer = srv.url("/doc/page");
    rred.policy.referrer_policy = ReferrerPolicy::UnsafeUrl;
    rred.policy.mode = RequestMode::NoCors;
    rred.policy.destination = RequestDestination::Empty;
    CHECK(c.send(rred).ok());
    CHECK(header_of(srv.last("GET /redir "), "Referer") == srv.url("/doc/page"));
    CHECK(header_of(srv.last("GET /final "), "Referer") == "(none)");

    // Browser Referrer-Policy header enforcement on subresource loads
    TestServer bsrv([](const std::string& req) {
        if (req.compare(0, 10, "GET /page ") == 0) {
            return html("<script src='/sub.js'></script>", "Referrer-Policy: no-referrer\r\n");
        }
        if (req.compare(0, 12, "GET /sub.js ") == 0) {
            return http_ok("console.log('sub_ran');", "Content-Type: text/javascript\r\n");
        }
        return http_ok("ok");
    });
    Browser b(800, 600, true);
    if (b.js_engine().available()) {
        CHECK(b.navigate(bsrv.url("/page")));
        CHECK(line_in(console_until(b, "sub_ran"), "sub_ran"));
        CHECK(header_of(bsrv.last("GET /sub.js "), "Referer") == "(none)");
    }
}

// Every document has a policy of its own: frames do not follow that of the page, and links follow that of their document
void test_referrer_policy_of_documents() {
    TestServer other([](const std::string& req) {
        return has(req, "GET /s") ? http_ok("", "Content-Type: text/javascript\r\n") : http_ok("body{}", "Content-Type: text/css\r\nAccess-Control-Allow-Origin: *\r\n");
    });
    TestServer srv([&](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4);
        const auto load = [&](const std::string& who) {
            return "<link rel=stylesheet href='" + other.url("/c-" + who) + "'><script src='" + other.url("/s-" + who) + "'></script>"
                   "<script>fetch('" + other.url("/f-" + who) + "');</script>";
        };
        if (path == "/page")
            return html("<iframe src='/plain?key'></iframe><iframe src='/quiet?key'></iframe><iframe src='/meta?key'></iframe><iframe srcdoc=\"" + load("srcdoc") +
                        "\"></iframe>" + load("page"), "Referrer-Policy: unsafe-url\r\n");
        if (path == "/quiet?key") return html(load("quiet"), "Referrer-Policy: no-referrer\r\n");
        if (path == "/meta?key") return html("<meta name=referrer content=nonsense><meta name=referrer content=unsafe-url>" + load("meta"), "Referrer-Policy: no-referrer\r\n");
        if (path == "/plain?key") return html(load("plain"));
        if (path == "/leave") return html("<script>location = '/left';</script>", "Referrer-Policy: no-referrer\r\n");
        return html("<p>x</p>");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    for (int i = 0; i < 100 && (other.last("GET /f-meta ").empty() || other.last("GET /f-srcdoc ").empty()); ++i) { b.tick_frame(); ::usleep(10000); }
    const std::pair<const char*, std::string> want[] = {{"page", srv.url("/page")}, {"srcdoc", srv.url("/page")}, {"plain", srv.url("/")},
                                                        {"quiet", "(none)"}, {"meta", srv.url("/meta?key")}};
    for (const auto& [who, referrer] : want)
        for (const char* kind : {"/c-", "/s-", "/f-"}) {
            const std::string req = other.last("GET " + std::string(kind) + who + " "), got = req.empty() ? "no request" : header_of(req, "Referer");
            CHECK(got == referrer);
            if (got != referrer) std::printf("%s%s: %s, not %s\n", kind, who, got.c_str(), referrer.c_str());
        }
    CHECK(b.navigate(srv.url("/leave")));
    for (int i = 0; i < 100 && srv.last("GET /left ").empty(); ++i) { b.tick_frame(); ::usleep(10000); }
    CHECK(header_of(srv.last("GET /left "), "Referer") == "(none)" && !srv.last("GET /left ").empty());
}

// srcdoc and about:blank have the content security policy of the page, sandboxed or not; what a frame loads itself has not
void test_csp_of_srcdoc() {
    TestServer srv([](const std::string& req) {
        const std::string path = req.substr(4, req.find(' ', 4) - 4);
        if (path.ends_with(".css")) return http_ok("p { width: 77px }", "Content-Type: text/css\r\n");
        if (path.find(".js") != std::string::npos) return http_ok("console.log('ran ' + '" + path + "');", "Content-Type: text/javascript\r\n");
        const auto body = [](const std::string& who) {
            return "<link rel=stylesheet href='/bad/" + who + ".css'><script src='/bad/" + who + ".js'></script><script src='/good/" + who + ".js'></script>"
                   "<script nonce=k src='/other/" + who + ".js'></script><script>console.log('inline " + who + "')</script><script nonce=k>console.log('nonce " + who + "')</script>";
        };
        if (path == "/own") return html(body("own"));
        const std::string host = "http://" + header_of(req, "Host");
        return html("<iframe srcdoc=\"" + body("doc") + "\"></iframe><iframe sandbox='allow-scripts' srcdoc=\"" + body("box") + "\"></iframe><iframe src='/own'></iframe>"
                    "<script nonce=k>onload = () => setTimeout(() => console.log('finished'), 100);</script>",
                    "Content-Security-Policy: script-src 'nonce-k' " + host + "/good/; style-src " + host + "/good/\r\n");
    });
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/page")));
    const std::string got = console_until(b, "\nfinished\n");
    for (const std::string who : {"doc", "box"}) {
        CHECK(line_in(got, "ran /good/" + who + ".js") && line_in(got, "ran /other/" + who + ".js") && line_in(got, "nonce " + who));
        CHECK(!has(got, "ran /bad/" + who) && !has(got, "\ninline " + who));
        CHECK(srv.last("GET /bad/" + who + ".js ").empty() && srv.last("GET /bad/" + who + ".css ").empty());
    }
    CHECK(line_in(got, "ran /bad/own.js") && line_in(got, "inline own") && !srv.last("GET /bad/own.css ").empty());
}

// HTML "document open steps", "about base URL" and "can have its URL rewritten", Web IDL of postMessage(); O is the origin. All lines are Chromium's
void test_addresses_of_frames() {
    TestServer srv([](const std::string& req) {
        if (req.starts_with("GET /m.mjs ")) return http_ok(R"JS(import {w} from "./m2.mjs"; export const v=3; top.modv=w+" "+(typeof document)+" "+(document===top.document)+" "+import.meta.url;)JS", "Content-Type: text/javascript\r\n");
        if (req.starts_with("GET /m2.mjs ")) return http_ok("export const w=7;", "Content-Type: text/javascript\r\n");
        if (req.starts_with("GET /fopen.html ")) return html(R"HTML(<!doctype html><script>const out=[];const mk=()=>{const f=document.createElement("iframe");document.documentElement.append(f);return f};
const show=(n,w)=>out.push(n+": "+[w.location.href,w.location.origin,w.origin,w.document.URL,w.document.documentURI,w.document.baseURI,w.document.referrer,w.location.ancestorOrigins&&w.location.ancestorOrigins[0],w.document.domain,w.location.protocol].join(" | ").replaceAll(location.origin,"O"));
let f=mk();show("blank",f.contentWindow);
f.contentDocument.open();show("open",f.contentWindow);f.contentDocument.write("<p>x<script>top.inframe=location.href<\/script>");f.contentDocument.close();show("closed",f.contentWindow);out.push("inframe "+String(window.inframe).replace(location.origin,"O"));
f=mk();f.contentDocument.write("<p>y");show("write",f.contentWindow);f.contentDocument.close();
f=mk();f.src="javascript:'<p>js'";show("javascript:",f.contentWindow);
f=mk();f.src="about:blank?q#h";show("about:blank?q",f.contentWindow);
const g=mk();g.srcdoc="<p>s";
history.replaceState(null,"","/fopen.html?a=1#frag");f=mk();f.contentDocument.open();show("with fragment",f.contentWindow);const hl=f.contentWindow.history.length;out.push("history "+(hl===history.length));
const h=mk();const d=h.contentDocument;let s=d.createElement("script");s.type="module";s.src="m.mjs";d.body.append(s);s=d.createElement("script");s.type="module";s.textContent="import {v} from '/m.mjs';top.inl=v";d.body.append(s);
setTimeout(()=>{show("srcdoc",g.contentWindow);g.contentDocument.open();show("srcdoc opened",g.contentWindow);out.push("modules "+String(window.modv).replaceAll(location.origin,"O")+" "+window.inl);document.open();out.push("self "+document.URL.replaceAll(location.origin,"O"));console.log(out.join("\n")+"\nfinished")},700)</script>)HTML");
        if (req.starts_with("GET /hist.html ")) return html(R"HTML(<!doctype html><base href="/dir/"><body><script>var out=[];
const mk=(a={})=>{const f=document.createElement("iframe");Object.assign(f,a);document.body.append(f);return f};
const t=(n,g)=>{try{out.push(n+": "+g())}catch(e){out.push(n+": "+e.name)}}, O=(s)=>String(s).replaceAll(location.origin,"O");
const f=mk({src:"/hist_in.html"}), b=mk(), late=mk({srcdoc:"<p>l"}), rel=mk({src:"hist_rel.html"});
history.replaceState(null,"","/other/page.html?q=1"); document.querySelector("base").href="/second/";
onload=()=>{ const w=f.contentWindow, d=w.document;
t("frame push",()=>{w.history.pushState({a:1},"","sub/x.html?y#z");return [O(w.location.href),O(d.URL),O(d.baseURI),JSON.stringify(w.history.state)]});
t("link",()=>{const a=d.createElement("a");a.href="k.html";return O(a.href)});
t("cross",()=>w.history.replaceState(null,"","http://other.test/"));
t("blank push",()=>b.contentWindow.history.pushState(null,"","/x"));
t("blank hash",()=>{b.contentWindow.history.pushState(null,"","#h");return b.contentWindow.location.href});
t("blank base",()=>O(b.contentDocument.baseURI)); t("late base",()=>O(late.contentDocument.baseURI)); t("rel",()=>O(rel.contentWindow.location.href));
t("transfer null",()=>postMessage(1,"*",null)); t("transfer 5",()=>postMessage(1,"*",5)); t("length",()=>[postMessage.length,w.postMessage.length,postMessage.name]);
t("same error",()=>w.postMessage()); t("frame sym",()=>w.postMessage(1,Symbol()));
console.log(out.join("\n")+"\nfinished"); }
</script>)HTML");
        if (req.starts_with("GET /pm.html ")) return html(R"HTML(<!doctype html><pre id=o></pre><script>
const out=[];const t=(n,f)=>{try{f();out.push(n+": ok")}catch(e){out.push(n+": "+e.name+" "+e.message)}};
t("null",()=>postMessage(1,null));t("undefined",()=>postMessage(1,undefined));t("'null'",()=>postMessage(1,"null"));t("{}",()=>postMessage(1,{}));t("null,[]",()=>postMessage(1,null,[]));t("undef,[]",()=>postMessage(1,undefined,[]));
t("{targetOrigin:null}",()=>postMessage(1,{targetOrigin:null}));t("5",()=>postMessage(1,5));t("fn",()=>postMessage(1,()=>1));t("none",()=>postMessage());t("new String",()=>postMessage(1,new String("*")));t("[]",()=>postMessage(1,[]));t("{} ,[]",()=>postMessage(1,{},[]));t("sym",()=>postMessage(1,Symbol()));t("relative",()=>postMessage(1,"/x"));t("/",()=>postMessage(1,"/"));
let n=0;addEventListener("message",e=>n++);
const f=document.createElement("iframe");document.body.append(f);const d=f.contentDocument;
t("frame null",()=>f.contentWindow.postMessage(1,null));
const s=d.createElement("script");s.type="module";s.src="m.mjs";d.body.append(s);
const s2=d.createElement("script");s2.type="module";s2.textContent="import {v} from '/m.mjs';top.inl=v";d.body.append(s2);
setTimeout(()=>{out.push("messages "+n,"module in frame "+window.modv+" inline "+window.inl);console.log(out.join("\n").replaceAll(location.origin,"O")+"\nfinished")},700)
</script>)HTML");
        return html("<p>in");
    });
    const std::vector<std::pair<const char*, std::vector<const char*>>> pages = {{"/fopen.html", {
        "blank: about:blank | null | O | about:blank | about:blank | O/fopen.html | O/fopen.html | O | 127.0.0.1 | about:",
        "open: O/fopen.html | O | O | O/fopen.html | O/fopen.html | O/fopen.html | O/fopen.html | O | 127.0.0.1 | http:",
        "closed: O/fopen.html | O | O | O/fopen.html | O/fopen.html | O/fopen.html | O/fopen.html | O | 127.0.0.1 | http:",
        "inframe O/fopen.html",
        "write: O/fopen.html | O | O | O/fopen.html | O/fopen.html | O/fopen.html | O/fopen.html | O | 127.0.0.1 | http:",
        "javascript:: about:blank | null | O | about:blank | about:blank | O/fopen.html | O/fopen.html | O | 127.0.0.1 | about:",
        "about:blank?q: about:blank | null | O | about:blank | about:blank | O/fopen.html | O/fopen.html | O | 127.0.0.1 | about:",
        "with fragment: O/fopen.html?a=1 | O | O | O/fopen.html?a=1 | O/fopen.html?a=1 | O/fopen.html?a=1 | O/fopen.html?a=1#frag | O | 127.0.0.1 | http:",
        "history true",
        "srcdoc: about:srcdoc | null | O | about:srcdoc | about:srcdoc | O/fopen.html | O/ | O | 127.0.0.1 | about:",
        "srcdoc opened: O/fopen.html?a=1 | O | O | O/fopen.html?a=1 | O/fopen.html?a=1 | O/fopen.html?a=1 | O/ | O | 127.0.0.1 | http:",
        "modules 7 object false O/m.mjs 3",
        "self O/fopen.html?a=1#frag",
    }}, {"/hist.html", {
        "frame push: O/sub/x.html?y#z,O/sub/x.html?y#z,O/sub/x.html?y#z,{\"a\":1}",
        "link: O/sub/k.html",
        "cross: SecurityError",
        "blank push: SecurityError",
        "blank hash: SecurityError",
        "blank base: O/dir/",
        "late base: O/dir/",
        "rel: O/dir/hist_rel.html",
        "transfer null: TypeError",
        "transfer 5: TypeError",
        "length: 1,1,postMessage",
        "same error: TypeError",
        "frame sym: TypeError",
    }}, {"/pm.html", {
        "null: ok",
        "undefined: ok",
        "'null': SyntaxError Failed to execute 'postMessage' on 'Window': Invalid target origin 'null' in a call to 'postMessage'.",
        "{}: ok",
        "null,[]: SyntaxError Failed to execute 'postMessage' on 'Window': Invalid target origin 'null' in a call to 'postMessage'.",
        "undef,[]: SyntaxError Failed to execute 'postMessage' on 'Window': Invalid target origin 'undefined' in a call to 'postMessage'.",
        "{targetOrigin:null}: SyntaxError Failed to execute 'postMessage' on 'Window': Invalid target origin 'null' in a call to 'postMessage'.",
        "5: SyntaxError Failed to execute 'postMessage' on 'Window': Invalid target origin '5' in a call to 'postMessage'.",
        "fn: ok",
        "none: TypeError Failed to execute 'postMessage' on 'Window': 1 argument required, but only 0 present.",
        "new String: ok",
        "[]: ok",
        "{} ,[]: SyntaxError Failed to execute 'postMessage' on 'Window': Invalid target origin '[object Object]' in a call to 'postMessage'.",
        "sym: TypeError Failed to execute 'postMessage' on 'Window': Cannot convert a Symbol value to a string",
        "relative: SyntaxError Failed to execute 'postMessage' on 'Window': Invalid target origin '/x' in a call to 'postMessage'.",
        "/: ok",
        "frame null: ok",
        "messages 7",
        "module in frame 7 object false O/m.mjs inline 3",
    }}};
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(srv.url("/")));
    for (const auto& [page, lines] : pages) {
        CHECK(b.navigate(srv.url(page)));
        const std::string got = console_until(b, "\nfinished\n");
        for (const char* line : lines) CHECK(line_in(got, line));
    }
}

void test_mixed_content_and_bad_ports() {
    // WHATWG Fetch bad-port list
    for (uint16_t p : {uint16_t(1), uint16_t(21), uint16_t(22), uint16_t(23), uint16_t(25),
                       uint16_t(110), uint16_t(143), uint16_t(587), uint16_t(993), uint16_t(6000),
                       uint16_t(6665), uint16_t(6666), uint16_t(6667), uint16_t(6668), uint16_t(6669),
                       uint16_t(6697), uint16_t(10080)}) {
        CHECK(is_bad_port(p, "http"));
        CHECK(is_bad_port(p, "https"));
        CHECK(is_bad_port(p, "ws"));
    }
    CHECK(!is_bad_port(21, "ftp"));
    for (uint16_t p : {uint16_t(80), uint16_t(443), uint16_t(3000), uint16_t(8080), uint16_t(8443), uint16_t(45000)}) {
        CHECK(!is_bad_port(p, "http"));
    }

    // HttpClient & WebSocketClient bad-port enforcement
    HttpClient c;
    const HttpResponse r25 = c.fetch("http://127.0.0.1:25/");
    CHECK(!r25.ok() && has(r25.error, "port"));
    const HttpResponse r22 = c.fetch("http://127.0.0.1:22/");
    CHECK(!r22.ok() && has(r22.error, "port"));
    const HttpResponse r_irc = c.fetch("http://127.0.0.1:6667/");
    CHECK(!r_irc.ok() && has(r_irc.error, "port"));

    WebSocketClient ws;
    CHECK(!ws.connect(Url::parse("ws://127.0.0.1:25/"), "http://127.0.0.1:8080"));
    CHECK(!ws.connect(Url::parse("ws://127.0.0.1:22/"), "http://127.0.0.1:8080"));

    // Active Mixed Content blocking & loopback exemptions
    const Url https_page = Url::parse("https://site.example/app");
    const Url http_page  = Url::parse("http://site.example/app");
    const Url http_cdn   = Url::parse("http://cdn.example/res");
    const Url https_cdn  = Url::parse("https://cdn.example/res");

    for (RequestDestination d : {RequestDestination::Script, RequestDestination::Style, RequestDestination::Iframe,
                                 RequestDestination::Worker, RequestDestination::Font, RequestDestination::Empty}) {
        CHECK(is_mixed_content_blocked(https_page, http_cdn, d));
        CHECK(!is_mixed_content_blocked(https_page, https_cdn, d));
        CHECK(!is_mixed_content_blocked(http_page, http_cdn, d));
    }
    // Top-level navigation and passive media are not blocked as active mixed content
    for (RequestDestination d : {RequestDestination::Document, RequestDestination::Image,
                                 RequestDestination::Audio, RequestDestination::Video}) {
        CHECK(!is_mixed_content_blocked(https_page, http_cdn, d));
    }
    // Loopback exemptions (127.0.0.1, localhost, *.localhost, [::1])
    for (const char* local_u : {"http://127.0.0.1:8080/a.js", "http://localhost:3000/a.js",
                                "http://dev.localhost/a.js", "http://[::1]:8080/a.js"}) {
        CHECK(!is_mixed_content_blocked(https_page, Url::parse(local_u), RequestDestination::Script));
    }

    // HttpClient active mixed content blocking + CSP upgrade-insecure-requests exemption
    HttpRequest mreq;
    mreq.url = Url::parse("http://cdn.invalid/app.js");
    mreq.policy.origin = "https://site.invalid";
    mreq.policy.mode = RequestMode::NoCors;
    mreq.policy.destination = RequestDestination::Script;
    const HttpResponse mres = c.send(mreq, 0);
    CHECK(!mres.ok() && has(mres.error, "mixed content"));
    // A sandboxed frame has an opaque origin, and the page around it still counts
    mreq.policy.origin = "null";
    mreq.policy.embedder = "https://site.invalid";
    CHECK(has(c.send(mreq, 0).error, "mixed content"));
    HttpRequest lreq = mreq;
    lreq.url = Url::parse("http://127.0.0.1:8099/app.js"); // not a port that is refused before
    CHECK(has(c.send(lreq, 0).error, "Private Network"));
    CHECK(has(c.fetch_batch_shared({lreq}, 1).at(0)->error, "Private Network"));
    lreq.policy.embedder = "http://localhost:8080";
    CHECK(!has(c.send(lreq, 0).error, "Private Network"));
    mreq.policy.origin = "https://site.invalid";
    mreq.policy.embedder.clear();

    // With CSP upgrade-insecure-requests, http:// upgrades to https:// before mixed content check
    HttpRequest ureq = mreq;
    ureq.url = Url::parse("http://cdn.invalid:25/app.js");
    ureq.policy.csp.policy = std::make_shared<const CspPolicy>(CspPolicy::parse("upgrade-insecure-requests"));
    const HttpResponse ures = c.send(ureq, 0);
    CHECK(ures.final_url.scheme == "https");
    CHECK(has(ures.error, "port")); // upgraded to https://, passed mixed-content, caught by bad-port 25
}

// What a public page may not load, its sandboxed frame may not load either
void test_private_network_from_sandbox() {
    TestServer srv([](const std::string&) { return http_ok("console.log('local script ran')", "Content-Type: text/javascript\r\n"); });
    const auto load = [&](const Url& page) {
        Browser b(800, 600, true);
        CHECK(b.load_html("<iframe sandbox='allow-scripts' srcdoc=\"<link rel=stylesheet href='" + srv.url("/s.css") + "'><script src='" + srv.url("/s.js") +
                          "'></script>\"></iframe>", page));
        for (int i = 0; i < 20; ++i) b.tick_frame();
    };
    load(Url::parse("https://site.invalid/page"));
    CHECK(srv.last("GET /s.js ").empty() && srv.last("GET /s.css ").empty());
    load(Url::parse(srv.url("/page")));
    CHECK(!srv.last("GET /s.js ").empty() && !srv.last("GET /s.css ").empty());
}

void test_corp_coop_coep() {
    CHECK(parse_corp_header("same-origin") == CorpPolicy::SameOrigin);
    CHECK(parse_corp_header("same-site") == CorpPolicy::SameSite);
    CHECK(parse_corp_header("cross-origin") == CorpPolicy::CrossOrigin);
    CHECK(parse_corp_header("invalid") == CorpPolicy::None);

    const std::unordered_map<std::string, std::string> corp_so{{"cross-origin-resource-policy", "same-origin"}};
    const std::unordered_map<std::string, std::string> corp_ss{{"cross-origin-resource-policy", "same-site"}};
    const std::unordered_map<std::string, std::string> corp_co{{"cross-origin-resource-policy", "cross-origin"}};

    const Url res_https = Url::parse("https://b.example.com/img.png");
    const Url res_http  = Url::parse("http://b.example.com/img.png");
    // Same-origin allowed
    CHECK(is_corp_allowed(corp_so, "https://b.example.com", res_https, RequestMode::NoCors));
    // Cross-origin same-site
    CHECK(!is_corp_allowed(corp_so, "https://a.example.com", res_https, RequestMode::NoCors));
    CHECK(is_corp_allowed(corp_ss, "https://a.example.com", res_https, RequestMode::NoCors));
    CHECK(is_corp_allowed(corp_co, "https://a.example.com", res_https, RequestMode::NoCors));
    // HTTPS initiator -> HTTP same-site blocked by same-site CORP
    CHECK(!is_corp_allowed(corp_ss, "https://a.example.com", res_http, RequestMode::NoCors));
    // Cross-site
    CHECK(!is_corp_allowed(corp_so, "https://other.org", res_https, RequestMode::NoCors));
    CHECK(!is_corp_allowed(corp_ss, "https://other.org", res_https, RequestMode::NoCors));
    CHECK(is_corp_allowed(corp_co, "https://other.org", res_https, RequestMode::NoCors));
    // Opaque initiator
    CHECK(!is_corp_allowed(corp_so, "null", res_https, RequestMode::NoCors));
    CHECK(!is_corp_allowed(corp_ss, "null", res_https, RequestMode::NoCors));
    CHECK(is_corp_allowed(corp_co, "null", res_https, RequestMode::NoCors));
    // CORS mode is governed by ACAO, not CORP
    CHECK(is_corp_allowed(corp_so, "https://other.org", res_https, RequestMode::Cors));

    // Live HttpClient per-hop CORP enforcement (127.0.0.1 vs localhost = cross-site)
    std::string local_host_url;
    TestServer srv([&](const std::string& req) {
        const auto is = [&](const char* p) { return req.compare(0, std::strlen(p), p) == 0; };
        if (is("GET /so ")) return http_ok("secret", "Cross-Origin-Resource-Policy: same-origin\r\n");
        if (is("GET /ss ")) return http_ok("site", "Cross-Origin-Resource-Policy: same-site\r\n");
        if (is("GET /co ")) return http_ok("public", "Cross-Origin-Resource-Policy: cross-origin\r\n");
        if (is("GET /hop ")) return http_ok("", "Location: " + local_host_url + "/so\r\n", "302 Found");
        return http_ok("ok");
    });
    local_host_url = srv.url("", "localhost");

    HttpClient c;
    auto fetch_nc = [&](const std::string& target, const std::string& origin) {
        HttpRequest r;
        r.url = Url::parse(target);
        r.policy.origin = origin;
        r.policy.mode = RequestMode::NoCors;
        r.policy.destination = RequestDestination::Image;
        return c.send(r);
    };
    const std::string orig_ip = srv.url("");
    CHECK(fetch_nc(srv.url("/so"), orig_ip).ok());
    const HttpResponse b_so = fetch_nc(local_host_url + "/so", orig_ip);
    CHECK(!b_so.ok() && has(b_so.error, "Cross-Origin-Resource-Policy"));
    const HttpResponse b_ss = fetch_nc(local_host_url + "/ss", orig_ip);
    CHECK(!b_ss.ok() && has(b_ss.error, "Cross-Origin-Resource-Policy"));
    CHECK(fetch_nc(local_host_url + "/co", orig_ip).ok());
    // Cross-origin redirect target with CORP: same-origin is blocked
    const HttpResponse b_hop = fetch_nc(srv.url("/hop"), orig_ip);
    CHECK(!b_hop.ok() && has(b_hop.error, "Cross-Origin-Resource-Policy"));

    // COOP / COEP parsing & cross-origin isolation
    CHECK(parse_coop_header("same-origin") == CoopPolicy::SameOrigin);
    CHECK(parse_coop_header("same-origin; report-to=\"default\"") == CoopPolicy::SameOrigin);
    CHECK(parse_coop_header("same-origin-allow-popups") == CoopPolicy::SameOriginAllowPopups);
    CHECK(parse_coop_header("unsafe-none") == CoopPolicy::UnsafeNone);
    CHECK(parse_coop_header("bogus") == CoopPolicy::UnsafeNone);

    CHECK(parse_coep_header("require-corp") == CoepPolicy::RequireCorp);
    CHECK(parse_coep_header("require-corp; report-to=\"coep\"") == CoepPolicy::RequireCorp);
    CHECK(parse_coep_header("credentialless") == CoepPolicy::Credentialless);
    CHECK(parse_coep_header("unsafe-none") == CoepPolicy::UnsafeNone);

    CHECK(is_cross_origin_isolated(CoopPolicy::SameOrigin, CoepPolicy::RequireCorp));
    CHECK(is_cross_origin_isolated(CoopPolicy::SameOrigin, CoepPolicy::Credentialless));
    CHECK(!is_cross_origin_isolated(CoopPolicy::SameOriginAllowPopups, CoepPolicy::RequireCorp));
    CHECK(!is_cross_origin_isolated(CoopPolicy::SameOrigin, CoepPolicy::UnsafeNone));
    CHECK(!is_cross_origin_isolated(CoopPolicy::UnsafeNone, CoepPolicy::RequireCorp));
    CHECK(is_cross_origin_isolated({
        {"Cross-Origin-Opener-Policy", "same-origin; report-to=\"g\""},
        {"Cross-Origin-Embedder-Policy", "require-corp"},
    }));
    CHECK(!is_cross_origin_isolated({
        {"Cross-Origin-Opener-Policy", "same-origin-allow-popups"},
        {"Cross-Origin-Embedder-Policy", "require-corp"},
    }));
}

void test_p384_ecdsa() {
    auto from_hex = [](const char* hex, uint8_t* out, size_t n) {
        auto hv = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
            if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
            return static_cast<uint8_t>(c - 'A' + 10);
        };
        for (size_t i = 0; i < n; ++i) {
            out[i] = static_cast<uint8_t>((hv(hex[i * 2]) << 4) | hv(hex[i * 2 + 1]));
        }
    };

    // RFC 6979 Appendix A.2.6 (ECDSA, P-384 / secp384r1, message = "sample")
    uint8_t pub_xy[96]{};
    from_hex("ec3a4e415b4e19a4568618029f427fa5da9a8bc4ae92e02e06aae5286b300c64def8f0ea9055866064a254515480bc13",
             pub_xy, 48);
    from_hex("8015d9b72d7d57244ea8ef9ac0c621896708a59367f9dfb9f54ca84b3f1c9db1288b231c3ae0d4fe7344fd2533264720",
             pub_xy + 48, 48);

    // SHA-384("sample") vector
    uint8_t h384[48]{}, r384[48]{}, s384[48]{};
    from_hex("9a9083505bc92276aec4be312696ef7bf3bf603f4bbd381196a029f340585312313bca4a9b5b890efee42c77b1ee25fe", h384, 48);
    from_hex("94edbb92a5ecb8aad4736e56c691916b3f88140666ce9fa73d64c4ea95ad133c81a648152e44acf96e36dd1e80fabe46", r384, 48);
    from_hex("99ef4aeb15f178cea1fe40db2603138f130e740a19624526203b6351d0a3a94fa329c145786e679e7b82c71a38628ac8", s384, 48);
    CHECK(ecdsa_p384_verify(pub_xy, h384, r384, s384));

    // SHA-256("sample") right-aligned in 48-byte big-endian integer (FIPS 186-4 §6.4)
    uint8_t h256[48]{}, r256[48]{}, s256[48]{};
    from_hex("af2bdbe1aa9b6ec1e2ade1d694f41fc71a831d0268e9891562113d8a62add1bf", h256 + 16, 32);
    from_hex("21b13d1e013c7fa1392d03c5f99af8b30c570c6f98d4ea8e354b63a21d3daa33bde1e888e63355d92fa2b3c36d8fb2cd", r256, 48);
    from_hex("f3aa443fb107745bf4bd77cb3891674632068a10ca67e3d45db2266fa7d1feebefdc63eccd1ac42ec0cb8668a4fa0ab0", s256, 48);
    CHECK(ecdsa_p384_verify(pub_xy, h256, r256, s256));

    // SHA-512("sample") truncated to leftmost 48 bytes (FIPS 186-4 §6.4)
    uint8_t h512[48]{}, r512[48]{}, s512[48]{};
    from_hex("39a5e04aaff7455d9850c605364f514c11324ce64016960d23d5dc57d3ffd8f49a739468ab8049bf18eef820cdb1ad6c", h512, 48);
    from_hex("ed0959d5880ab2d869ae7f6c2915c6d60f96507f9cb3e047c0046861da4a799cfe30f35cc900056d7c99cd7882433709", r512, 48);
    from_hex("512c8cceee3890a84058ce1e22dbc2198f42323ce8aca9135329f03c068e5112dc7cc3ef3446defceb01a45c2667fdd5", s512, 48);
    CHECK(ecdsa_p384_verify(pub_xy, h512, r512, s512));

    // Negative tests: r == 0, s == 0, r == n, s == n, r > n, s > n
    uint8_t zero[48]{};
    uint8_t order_n[48]{};
    from_hex("ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973", order_n, 48);
    uint8_t over_n[48]{};
    std::memcpy(over_n, order_n, 48);
    over_n[47] += 1u;

    CHECK(!ecdsa_p384_verify(pub_xy, h384, zero, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, r384, zero));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, order_n, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, r384, order_n));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, over_n, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, r384, over_n));

    // Negative tests: flipped bit in hash, r, s
    uint8_t bad_h[48]{}, bad_r[48]{}, bad_s[48]{};
    std::memcpy(bad_h, h384, 48); bad_h[47] ^= 0x01u;
    std::memcpy(bad_r, r384, 48); bad_r[0]  ^= 0x80u;
    std::memcpy(bad_s, s384, 48); bad_s[23] ^= 0x10u;
    CHECK(!ecdsa_p384_verify(pub_xy, bad_h, r384, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, bad_r, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, r384, bad_s));

    // Negative tests: off-curve public key, (0, 0), x >= p, null pointers
    uint8_t bad_pub[96]{};
    std::memcpy(bad_pub, pub_xy, 96);
    bad_pub[95] ^= 0x01u;
    CHECK(!ecdsa_p384_verify(bad_pub, h384, r384, s384));

    uint8_t zero_pub[96]{};
    CHECK(!ecdsa_p384_verify(zero_pub, h384, r384, s384));

    uint8_t prime_pub[96]{};
    from_hex("fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000ffffffff", prime_pub, 48);
    std::memcpy(prime_pub + 48, pub_xy + 48, 48);
    CHECK(!ecdsa_p384_verify(prime_pub, h384, r384, s384));

    CHECK(!ecdsa_p384_verify(nullptr, h384, r384, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, nullptr, r384, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, nullptr, s384));
    CHECK(!ecdsa_p384_verify(pub_xy, h384, r384, nullptr));

#ifdef BRWSR_HAS_OPENSSL
    // End-to-end native X.509 verification with a P-384 root CA signing P-384 leaves
    // using SHA-384, SHA-256, and SHA-512 (verifies DER SPKI parsing + native ecdsa_p384_verify).
    auto make_cert_der = [](EVP_PKEY* subj_key, EVP_PKEY* issuer_key, const char* subj_cn,
                            const char* issuer_cn, bool is_ca, const char* san_dns, const EVP_MD* md) {
        X509* c = X509_new();
        X509_set_version(c, X509_VERSION_3);
        ASN1_INTEGER_set(X509_get_serialNumber(c), is_ca ? 1 : 2);
        X509_gmtime_adj(X509_getm_notBefore(c), -3600);
        X509_gmtime_adj(X509_getm_notAfter(c), 86400);
        X509_set_pubkey(c, subj_key);
        X509_NAME* sn = X509_NAME_new();
        X509_NAME_add_entry_by_txt(sn, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(subj_cn), -1, -1, 0);
        X509_set_subject_name(c, sn);
        X509_NAME_free(sn);
        X509_NAME* in = X509_NAME_new();
        X509_NAME_add_entry_by_txt(in, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(issuer_cn), -1, -1, 0);
        X509_set_issuer_name(c, in);
        X509_NAME_free(in);
        auto add_ext = [&](int nid, const char* val) {
            X509V3_CTX ctx;
            X509V3_set_ctx_nodb(&ctx);
            X509V3_set_ctx(&ctx, c, c, nullptr, nullptr, 0);
            X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, val);
            if (ext) {
                X509_add_ext(c, ext, -1);
                X509_EXTENSION_free(ext);
            }
        };
        if (is_ca) add_ext(NID_basic_constraints, "critical,CA:TRUE");
        if (san_dns) add_ext(NID_subject_alt_name, san_dns);
        X509_sign(c, issuer_key, md);
        int len = i2d_X509(c, nullptr);
        std::vector<uint8_t> der(len > 0 ? static_cast<size_t>(len) : 0u);
        unsigned char* p = der.data();
        if (len > 0) i2d_X509(c, &p);
        X509_free(c);
        return der;
    };

    EVP_PKEY* ca_key = EVP_EC_gen("P-384");
    EVP_PKEY* leaf_key = EVP_EC_gen("P-384");
    CHECK(ca_key != nullptr && leaf_key != nullptr);
    if (ca_key && leaf_key) {
        std::vector<uint8_t> root_der = make_cert_der(ca_key, ca_key, "Test P384 Root", "Test P384 Root", true, nullptr, EVP_sha384());
        const std::vector<std::vector<uint8_t>> roots{root_der};
        for (const EVP_MD* md : {EVP_sha384(), EVP_sha256(), EVP_sha512()}) {
            std::vector<uint8_t> leaf_der = make_cert_der(leaf_key, ca_key, "p384.example", "Test P384 Root", false, "DNS:p384.example", md);
            std::string err;
            CHECK(verify_x509_chain({leaf_der}, "p384.example", 0, err, &roots));
            // Flip last byte of signature -> must reject
            leaf_der.back() ^= 0x01u;
            err.clear();
            CHECK(!verify_x509_chain({leaf_der}, "p384.example", 0, err, &roots));
        }
    }
    if (ca_key) EVP_PKEY_free(ca_key);
    if (leaf_key) EVP_PKEY_free(leaf_key);
#endif
}


// To write to a peer that closed is an error, not the end of the browser
void test_closed_peer() {
    const auto before = std::signal(SIGPIPE, SIG_DFL);
    int ends[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0);
    ::close(ends[1]);
    CHECK(sockets::send(ends[0], "x", 1, 0) == -1 && errno == EPIPE);
    ::close(ends[0]);
    std::signal(SIGPIPE, before);
}
} // namespace

void set_up_net_tests() {
#ifdef BRWSR_HAS_OPENSSL
    trusted_cert();
#endif
}

// Servers that keep silent have no limit in the background, and hold up neither other servers nor those who do have one
void test_silent_servers() {
    std::atomic<bool> open{false};
    std::atomic<int> waiting{0};
    const TestServer::Live silent = [&](const std::string& req, const TestServer::Send& send) {
        if (!has(req, "GET /quiet")) return false;
        ++waiting;
        while (!open && send("")) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        --waiting;
        send(http_ok("late", "Content-Type: image/svg+xml\r\n"));
        return true;
    };
    const auto answer = [](const std::string& req) { return has(req, "GET /page") ? http_ok("<img src=/quiet>", "Content-Type: text/html\r\n") : http_ok("now"); };
    std::vector<std::unique_ptr<TestServer>> servers;
    for (int i = 0; i < 12; ++i) servers.push_back(std::make_unique<TestServer>(answer, silent));
    TestServer& first = *servers[0];
    const auto until = [](const auto& done) {
        for (int i = 0; i < 5000; ++i) {
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    HttpClient c;
    std::vector<CompletedFetch> done;
    for (const auto& s : servers)
        for (int i = 0; i < 8; ++i) c.fetch_async_shared(Url::parse(s->url("/quiet" + std::to_string(i))));
    CHECK(until([&] { return waiting == 12 * 6; })); // six to each
    TestServer other(answer);
    const uint64_t id = c.fetch_async_shared(Url::parse(other.url("/")));
    CHECK(until([&] { return c.poll_completed(done) > 0; }) && done.size() == 1 && done[0].id == id && done[0].request.idle_limit_ms == kNoIdleLimit);
    CHECK(waiting == 12 * 6);

    // One that may not wait for so long asks for the same
    HttpRequest same;
    same.url = Url::parse(first.url("/quiet0"));
    std::atomic<bool> gone{false};
    std::thread opens([&] {
        until([&] { return gone.load(); });
        open = true;
    });
    const auto got = c.fetch_batch_shared({same}, 1, {}, 200);
    CHECK(!got[0] || !got[0]->error.empty());
    gone = true;
    opens.join();
    done.clear();
    CHECK(until([&] { c.poll_completed(done); return done.size() == 12 * 8; }) && !c.has_pending_async());
    CHECK(std::all_of(done.begin(), done.end(), [](const CompletedFetch& f) { return f.effective_response().body_text() == "late"; }));

    // The page rests while it waits for a picture, and is told when it comes
    open = false;
    std::atomic<int> told{0};
    Browser b(300, 200, false);
    b.set_async_wakeup_callback([&] { ++told; });
    b.navigate(first.url("/page"));
    CHECK(until([&] { b.tick_frame(false, 0.016f); b.render_software(); return waiting == 1 && !b.has_active_work(); }));
    const int before = told;
    open = true;
    CHECK(until([&] { return told > before; }) && b.has_active_work());
    b.set_async_wakeup_callback(nullptr);
}

void run_net_tests() {
    test_closed_peer();
    test_p384_ecdsa();
    test_public_suffixes();
    test_cookie_domains();
    test_cookie_limits();
    test_no_sigpipe();
    test_response_framing();
    test_sloppy_compression();
    test_content_decoder();
    test_answers_in_parts();
#ifdef BRWSR_HAS_OPENSSL
    test_http2_responses();
#endif
    test_request_headers();
    test_cors();
    test_cors_redirects();
    test_prefetched_once();
    test_cors_and_cache();
    test_post_on_used_connection();
    test_parallel_requests();
    test_silent_servers();
    test_shared_in_flight();
    test_same_site();
    test_csp_and_sri();
    test_cors_preflight_expose_and_redirects();
    test_csp_browser_report_only_and_strict_dynamic();
    test_local_secure_cookies();
    test_js_cookie_bridge();
    test_script_cookies_stay_home();
    test_style_text_needs_cors();
    test_frame_origin();
    test_frame_access_by_caller();
    test_nested_frames();
    test_text_documents();
    test_custom_control_is_sent();
    test_document_types();
    test_inserted_frames();
    test_frame_addresses();
    test_frame_keeps_origin();
    test_no_internal_names();
    test_broadcast_channel_origins();
    test_frame_with_many_scripts();
    test_post_message_origins();
    test_sandboxed_frame_navigation();
    test_storage_origins();
    test_storage_of_tabs();
    test_idb_origins();
    test_node_identity();
    test_expando_survives_gc();
    test_frame_requests();
    test_node_identity_after_gc();
    test_media_errors();
    test_play_before_data();
    test_preload_none();
    test_streamed_answers();
    test_script_removed_at_once();
    test_loading_elements_stay();
    test_inserted_media();
    test_closed_shadow_root();
    test_blocked_hosts();
    test_media_src();
    test_ready_states();
    test_load_event_waits();
    test_image_events();
    test_load_event_waits_for_frames();
    test_image_decode();
    test_hanging_image();
    test_many_frames();
    test_page_requests();
    test_page_navigations();
    test_forms_of_addresses();
    test_location_assignment();
    test_frame_navigation_targets();
    test_blank_navigation_owner();
    test_frame_location();
    test_open_named_window();
    test_blob_frames();
    test_blank_link_owner();
    test_page_fetch();
    test_resource_entries();
    test_render_blocking();
    test_beacons();
    test_error_places();
    test_leaving_documents();
    test_failed_fetch_cause();
    test_fetch_omit_and_worker_origin();
    test_worker_requests();
    test_foreign_worker_request();
    test_worker_policy();
    test_import();
    test_module_files();
    test_import_without_waiting();
    test_eval_policy();
    test_worker_waits();
    test_csp_after_redirects();
    test_frame_policies();
    test_policy_elements();
    test_one_user_agent();
    test_hsts();
    test_framing_policy();
    test_nosniff_and_mime();
    test_referrer_policy();
    test_referrer_policy_of_documents();
    test_csp_of_srcdoc();
    test_mixed_content_and_bad_ports();
    test_addresses_of_frames();
    test_private_network_from_sandbox();
    test_corp_coop_coep();
    std::printf("net tests: %d passed, %d failed\n", g_net_pass, g_net_fail);
    std::fflush(stdout);
}
