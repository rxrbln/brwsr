// Network policy regression tests: public suffixes, cookies, CORS, HTTP framing, CSP/SRI
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "test_dir.h"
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
            if (c >= 0) _conns.emplace_back([this, c]() { serve(c); });
        }
    }
    void serve(int c) {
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
        ::close(c);
    }

    Handler _handler;
    int _fd = -1;
    uint16_t _port = 0;
    std::atomic<bool> _stop{false};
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
    test_csp_and_sri();
    std::printf("net tests: %d passed, %d failed\n", g_net_pass, g_net_fail);
    std::fflush(stdout);
}
