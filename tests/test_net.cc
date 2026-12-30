// Network policy regression tests: public suffixes, cookies, CORS, HTTP framing, CSP/SRI
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/http.h"
#include "net/public_suffix.h"

#include <cstdio>
#include <string>

int g_net_pass = 0, g_net_fail = 0;

namespace {

using namespace brwsr;

#define CHECK(cond) do { \
    if (cond) { ++g_net_pass; } \
    else { ++g_net_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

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

} // namespace

void run_net_tests() {
    test_public_suffixes();
    test_cookie_domains();
}
