// Network policy regression tests: public suffixes, cookies, CORS, HTTP framing, CSP/SRI
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "test_dir.h"
#include "browser/browser.h"
#include "net/http.h"
#include "net/public_suffix.h"
#include "net/security.h"

#include <arpa/inet.h>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <functional>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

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

    explicit TestServer(Handler handler) : _handler(std::move(handler)) {
        _fd = ::socket(AF_INET, SOCK_STREAM, 0);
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
        ::close(_fd);
    }

    std::string url(const std::string& path, const char* host = "127.0.0.1") const {
        return "http://" + std::string(host) + ":" + std::to_string(_port) + path;
    }
    int connections() const { return _accepted; }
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
            pollfd p{_fd, POLLIN, 0};
            if (::poll(&p, 1, 20) <= 0) continue;
            const int c = ::accept(_fd, nullptr, nullptr);
            if (c < 0) continue;
            ++_accepted;
            _conns.emplace_back([this, c]() {
                while (serve(c)) {}
                ::close(c);
            });
        }
    }
    // True if the response asked (X-Keep) to leave the connection open for another request
    bool serve(int c) {
        bool keep = false;
        std::string req;
        char buf[16384];
        size_t want = std::string::npos;
        while (!_stop && req.size() < want) {
            pollfd p{c, POLLIN, 0};
            if (::poll(&p, 1, 20) <= 0) continue;
            const ssize_t n = ::recv(c, buf, sizeof(buf), 0);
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
            const std::string resp = _handler(req);
            keep = resp.find("X-Keep: 1\r\n") != std::string::npos;
            for (size_t off = 0; off < resp.size();) {
                const ssize_t n = ::send(c, resp.data() + off, resp.size() - off, MSG_NOSIGNAL);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
        }
        if (req.compare(0, 11, "POST /abort") == 0) {
            // FIN before RST: the uploading client then gets EPIPE rather than ECONNRESET
            ::shutdown(c, SHUT_WR);
            ::usleep(50000);
        }
        return keep;
    }

    Handler _handler;
    int _fd = -1;
    uint16_t _port = 0;
    std::atomic<bool> _stop{false};
    std::atomic<int> _accepted{0};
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
    std::string seen;
    b.js_engine().eval("var x = new XMLHttpRequest(); x.open('GET', '/short', false);"
                       "try { x.send(); } catch (e) {} String(x.status) + x.responseText", &seen);
    CHECK(seen == "0");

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

    // HTTP/2 uses the same validated list, in lower case and without connection-level fields
    const auto h2 = HttpClient::to_h2_headers(c.build_request_headers(req.url, "POST", &req.headers, 3, true, true, true, false),
                                              req.url, "POST", true, HttpPriority::Normal);
    size_t good = 0;
    for (const auto& kv : h2) {
        CHECK(kv.first == "x-good" || (kv.first != "injected" && kv.first != "x-bad" && kv.first != "bad name" &&
                                       kv.first != "host" && kv.first != "transfer-encoding" &&
                                       kv.first != "content-length" && kv.first != "x-requested-with"));
        if (kv.first == "x-good" || (kv.first == "accept" && kv.second == "x/y") || kv.first == ":authority") ++good;
    }
    CHECK(good == 3 && h2[0].first == ":method" && h2[0].second == "POST");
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
}

volatile std::sig_atomic_t g_sigpipes = 0;

void test_no_sigpipe() {
    TestServer srv([](const std::string&) { return std::string(); });
    auto prev = std::signal(SIGPIPE, [](int) { g_sigpipes = g_sigpipes + 1; });
    HttpRequest req;
    req.url = Url::parse(srv.url("/abort"));
    req.method = "POST";
    req.body.assign(16u << 20, 'x');
    for (int i = 0; i < 4; ++i) {
        HttpClient c;
        CHECK(!c.send(req).ok());
    }
    std::signal(SIGPIPE, prev);
    CHECK(g_sigpipes == 0);
}

} // namespace

void run_net_tests() {
    test_public_suffixes();
    test_cookie_domains();
    test_cookie_limits();
    test_no_sigpipe();
    test_response_framing();
    test_sloppy_compression();
    test_request_headers();
    test_csp_and_sri();
    std::printf("net tests: %d passed, %d failed\n", g_net_pass, g_net_fail);
    std::fflush(stdout);
}
