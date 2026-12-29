// HTTP/1.1, file://, data:, and about: resource loader with krnl decompressors & parallel batching
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/http.h"
#include "core/str.h"
#include "net/http2.h"
#include "net/tls.h"

#include "abi/endian.h"
#include "common/decompress.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef BRWSR_KRNL
#include <atomic>
#include <mutex>
#include <thread>
#endif

namespace brwsr {

namespace {

bool decode_base64(std::string_view in, std::vector<uint8_t>& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || is_ascii_space(c)) continue;
        int v = val(c);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return true;
}

bool gunzip(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    if (len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8) return false;
    uint8_t flg = src[3];
    size_t pos = 10;
    if (flg & 0x04) {
        if (pos + 2 > len) return false;
        pos += 2 + abi::rd_le16(src + pos);
    }
    if (flg & 0x08) { while (pos < len && src[pos] != 0) ++pos; ++pos; }
    if (flg & 0x10) { while (pos < len && src[pos] != 0) ++pos; ++pos; }
    if (flg & 0x02) pos += 2;
    if (pos + 8 > len) return false;

    uint32_t isize = abi::rd_le32(src + len - 4);
    size_t cap = isize > 0 && isize < (64u << 20) ? isize : (len * 4 + 4096);
    for (int attempt = 0; attempt < 5; ++attempt) {
        out.resize(cap);
        size_t actual = 0;
        if (usr::inflate_raw(src + pos, len - pos - 8, out.data(), out.size(), &actual)) {
            out.resize(actual);
            return true;
        }
        if (cap >= (64u << 20)) break;
        cap *= 2;
    }
    return false;
}

bool inflate_auto(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    size_t cap = len * 4 + 4096;
    for (int attempt = 0; attempt < 5; ++attempt) {
        out.resize(cap);
        size_t actual = 0;
        if (usr::inflate_zlib(src, len, out.data(), out.size(), &actual) ||
            usr::inflate_raw(src, len, out.data(), out.size(), &actual)) {
            out.resize(actual);
            return true;
        }
        if (cap >= (64u << 20)) break;
        cap *= 2;
    }
    return false;
}

bool decode_zstd(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    size_t cap = len * 4 + 4096;
    for (int attempt = 0; attempt < 5; ++attempt) {
        out.resize(cap);
        size_t actual = 0;
        if (usr::decompress_zstd(src, len, out.data(), out.size(), &actual)) {
            out.resize(actual);
            return true;
        }
        if (cap >= (64u << 20)) break;
        cap *= 2;
    }
    return false;
}

bool decode_chunked(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    size_t pos = 0;
    while (pos < len) {
        size_t line_end = pos;
        while (line_end + 1 < len && !(src[line_end] == '\r' && src[line_end + 1] == '\n')) ++line_end;
        if (line_end + 1 >= len) break;
        size_t chunk_sz = 0;
        bool any = false;
        for (size_t i = pos; i < line_end && src[i] != ';'; ++i) {
            int hv = hex_val(static_cast<char>(src[i]));
            if (hv >= 0) { chunk_sz = (chunk_sz << 4) | static_cast<size_t>(hv); any = true; }
        }
        pos = line_end + 2;
        if (!any || chunk_sz == 0) break;
        if (pos + chunk_sz > len) chunk_sz = len - pos;
        out.insert(out.end(), src + pos, src + pos + chunk_sz);
        pos += chunk_sz;
        if (pos + 2 <= len && src[pos] == '\r' && src[pos + 1] == '\n') pos += 2;
    }
    return true;
}

std::string guess_mime(std::string_view path) {
    auto ends = [&](std::string_view ext) {
        return path.size() >= ext.size() && ascii_ieq(path.substr(path.size() - ext.size()), ext);
    };
    if (ends(".html") || ends(".htm")) return "text/html; charset=utf-8";
    if (ends(".css")) return "text/css; charset=utf-8";
    if (ends(".js") || ends(".mjs")) return "application/javascript; charset=utf-8";
    if (ends(".png")) return "image/png";
    if (ends(".jpg") || ends(".jpeg")) return "image/jpeg";
    if (ends(".jxl")) return "image/jxl";
    if (ends(".webp")) return "image/webp";
    if (ends(".gif")) return "image/gif";
    if (ends(".ico")) return "image/x-icon";
    if (ends(".bmp")) return "image/bmp";
    if (ends(".ppm")) return "image/x-portable-pixmap";
    if (ends(".svg")) return "image/svg+xml";
    if (ends(".json")) return "application/json";
    return "text/plain; charset=utf-8";
}

bool is_chunked_complete(const uint8_t* src, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        size_t line_end = pos;
        while (line_end + 1 < len && !(src[line_end] == '\r' && src[line_end + 1] == '\n')) ++line_end;
        if (line_end + 1 >= len) return false;
        size_t chunk_sz = 0;
        bool any = false;
        for (size_t i = pos; i < line_end && src[i] != ';'; ++i) {
            int hv = hex_val(static_cast<char>(src[i]));
            if (hv >= 0) { chunk_sz = (chunk_sz << 4) | static_cast<size_t>(hv); any = true; }
        }
        if (!any) return false;
        pos = line_end + 2;
        if (chunk_sz == 0) {
            if (pos + 2 <= len && src[pos] == '\r' && src[pos + 1] == '\n') return true;
            for (size_t i = pos; i + 3 < len; ++i) {
                if (src[i] == '\r' && src[i + 1] == '\n' && src[i + 2] == '\r' && src[i + 3] == '\n')
                    return true;
            }
            return false;
        }
        if (chunk_sz > len - pos) return false;
        pos += chunk_sz;
        if (pos + 2 > len) return false;
        pos += 2;
    }
    return false;
}

void set_sock_timeout_ms(int fd, int ms) {
    if (fd < 0) return;
    int clamped = ms < 1 ? 1 : ms;
    struct timeval tv{};
    tv.tv_sec = clamped / 1000;
    tv.tv_usec = (clamped % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

int connect_tcp(const std::string& host, uint16_t port, std::string& error, int timeout_ms = 5000) {
    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    std::string port_s = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        error = "DNS resolution failed for " + host;
        return -1;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int fd = -1;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        auto rem_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count());
        if (rem_ms <= 0) break;
        int attempt_ms = p->ai_next ? std::min(rem_ms, 2000) : rem_ms;

        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;

        set_sock_timeout_ms(fd, timeout_ms);

#ifndef BRWSR_KRNL
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int cr = ::connect(fd, p->ai_addr, p->ai_addrlen);
        bool connected = (cr == 0);
        if (!connected && errno == EINPROGRESS) {
            struct pollfd pfd{fd, POLLOUT, 0};
            if (::poll(&pfd, 1, attempt_ms) > 0 && (pfd.revents & POLLOUT)) {
                int so_err = 0;
                socklen_t sl = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err == 0)
                    connected = true;
            }
        }
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags);
        if (connected) break;
#else
        if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
#endif
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) error = "TCP connect failed to " + host + ":" + port_s;
    return fd;
}

} // namespace

HttpResponse HttpClient::fetch(std::string_view url_str, int max_redirects) {
    return fetch(Url::parse(url_str), max_redirects, false);
}

HttpResponse HttpClient::fetch(const Url& url, int max_redirects, bool xhr) {
    if (!url.valid) {
        HttpResponse r;
        r.error = "Invalid URL";
        return r;
    }
    std::string key = xhr ? ("xhr:" + url.str()) : url.str();
    auto it = _cache.find(key);
    if (it != _cache.end()) return it->second;

    HttpResponse r = fetch_uncached(url, max_redirects, xhr);
    if (r.ok() && url.scheme != "about" && r.body.size() < (8u << 20))
        _cache[key] = r;
    return r;
}

HttpResponse HttpClient::send(const HttpRequest& req, int max_redirects) {
    if (!req.url.valid) {
        HttpResponse r;
        r.error = "Invalid URL";
        return r;
    }
    std::string meth = req.method.empty() ? std::string("GET") : req.method;
    for (char& c : meth) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
    if (meth == "GET" && req.headers.empty() && req.body.empty()) {
        return fetch(req.url, max_redirects, req.xhr);
    }
    return fetch_uncached(req.url, max_redirects, req.xhr, meth, &req.headers, req.body);
}

HttpResponse HttpClient::fetch_uncached(const Url& url, int max_redirects, bool xhr,
                                        std::string_view method,
                                        const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                        std::string_view req_body) {
    if (url.scheme == "about") return fetch_about(url);
    if (url.scheme == "data") return fetch_data(url);
    if (url.scheme == "file") return fetch_file(url);
    if (url.scheme == "http" || url.scheme == "https")
        return fetch_http(url, max_redirects, xhr, method, extra_headers, req_body);

    HttpResponse r;
    r.final_url = url;
    r.error = "Unsupported URL scheme: " + url.scheme;
    return r;
}

std::unordered_map<std::string, HttpResponse> HttpClient::fetch_batch(const std::vector<Url>& urls, int max_concurrency, bool xhr) {
    std::unordered_map<std::string, HttpResponse> out;
    std::vector<Url> todo;
    for (const auto& u : urls) {
        if (!u.valid) continue;
        std::string key = u.str();
        std::string ckey = xhr ? ("xhr:" + key) : key;
        if (out.find(key) != out.end()) continue;
        auto cit = _cache.find(ckey);
        if (cit != _cache.end()) {
            out[key] = cit->second;
            continue;
        }
        out.emplace(key, HttpResponse{});
        todo.push_back(u);
    }
    if (todo.empty()) return out;

#ifndef BRWSR_KRNL
    int nthreads = std::min(std::max(1, max_concurrency), static_cast<int>(todo.size()));
    if (nthreads > 1) {
        std::atomic<size_t> next_idx{0};
        std::mutex mu;
        auto worker = [&]() {
            for (;;) {
                size_t i = next_idx.fetch_add(1);
                if (i >= todo.size()) break;
                HttpResponse r = fetch_uncached(todo[i], 6, xhr);
                std::string key = todo[i].str();
                std::string ckey = xhr ? ("xhr:" + key) : key;
                std::lock_guard<std::mutex> lk(mu);
                if (r.ok() && r.body.size() < (8u << 20)) _cache[ckey] = r;
                out[key] = std::move(r);
            }
        };
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads));
        for (int t = 0; t < nthreads; ++t) pool.emplace_back(worker);
        for (auto& th : pool) th.join();
        return out;
    }
#else
    (void)max_concurrency;
#endif
    for (const auto& u : todo) {
        HttpResponse r = fetch_uncached(u, 6, xhr);
        std::string key = u.str();
        std::string ckey = xhr ? ("xhr:" + key) : key;
        if (r.ok() && r.body.size() < (8u << 20)) _cache[ckey] = r;
        out[key] = std::move(r);
    }
    return out;
}

HttpResponse HttpClient::fetch_about(const Url& url) {
    HttpResponse r;
    r.status = 200;
    r.final_url = url;
    r.content_type = "text/html; charset=utf-8";
    std::string html;
    if (url.path == "blank") {
        html = "<!doctype html><html><head><title>about:blank</title></head><body></body></html>";
    } else {
        html =
            "<!doctype html><html><head><title>brwsr</title><style>"
            "body{margin:0;padding:32px;font-family:sans-serif;background:#0f172a;color:#e2e8f0;}"
            ".hero{max-width:760px;margin:0 auto;padding:28px;background:#1e293b;border-radius:14px;border:1px solid #334155;}"
            "h1{margin:0 0 8px 0;font-size:32px;color:#38bdf8;}"
            "p{line-height:1.5;color:#cbd5e1;}"
            ".grid{display:grid;grid-template-columns:1fr 1fr 1fr;gap:14px;margin-top:20px;}"
            ".card{padding:16px;background:#0f172a;border:1px solid #334155;border-radius:10px;}"
            ".card h3{margin:0 0 6px 0;color:#7dd3fc;font-size:16px;}"
            ".badge{display:inline-block;padding:4px 10px;border-radius:999px;background:#0369a1;color:#fff;font-size:12px;}"
            "#js-status{margin-top:16px;padding:10px 14px;background:#064e3b;border-radius:8px;color:#a7f3d0;}"
            "</style></head><body>"
            "<div class=\"hero\">"
            "<span class=\"badge\">brwsr 0.1</span>"
            "<h1>brwsr — Minimal Modern Web Browser</h1>"
            "<p>Built in C++20 for Linux and krnl with HTML5, CSS3 Flexbox &amp; Grid, GPU OpenGL + Software rendering, and embedded rivr ES6+ SSA JIT.</p>"
            "<div class=\"grid\">"
            "<div class=\"card\"><h3>Layout</h3><p>Block, Inline, Flexbox, Grid, Tables, and Positioning.</p></div>"
            "<div class=\"card\"><h3>Graphics</h3><p>OpenGL batched compositor with deterministic software fallback.</p></div>"
            "<div class=\"card\"><h3>Scripting</h3><p>rivr SSA JIT engine with live DOM bindings.</p></div>"
            "</div>"
            "<div id=\"js-status\">JavaScript initializing...</div>"
            "</div>"
            "<script>"
            "var el = document.getElementById('js-status');"
            "if (el) { el.textContent = 'rivr ES6+ JIT active — DOM ready (2 + 2 = ' + (2 + 2) + ')'; }"
            "</script>"
            "</body></html>";
    }
    r.body.assign(html.begin(), html.end());
    return r;
}

HttpResponse HttpClient::fetch_data(const Url& url) {
    HttpResponse r;
    r.final_url = url;
    size_t comma = url.path.find(',');
    if (comma == std::string::npos) {
        r.error = "Malformed data: URL";
        return r;
    }
    std::string_view meta = std::string_view(url.path).substr(0, comma);
    std::string_view data = std::string_view(url.path).substr(comma + 1);
    bool is_b64 = meta.size() >= 7 && ascii_ieq(meta.substr(meta.size() - 7), ";base64");
    if (is_b64) meta.remove_suffix(7);
    r.content_type = meta.empty() ? "text/plain; charset=utf-8" : std::string(meta);
    if (is_b64) {
        decode_base64(data, r.body);
    } else {
        std::string dec = Url::percent_decode(data);
        r.body.assign(dec.begin(), dec.end());
    }
    r.status = 200;
    return r;
}

HttpResponse HttpClient::fetch_file(const Url& url) {
    HttpResponse r;
    r.final_url = url;
    std::string fpath = Url::percent_decode(url.path);
    FILE* fp = std::fopen(fpath.c_str(), "rb");
    if (!fp) {
        r.status = 404;
        r.error = "Cannot open file: " + fpath;
        return r;
    }
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz > 0) {
        r.body.resize(static_cast<size_t>(sz));
        size_t got = std::fread(r.body.data(), 1, r.body.size(), fp);
        r.body.resize(got);
    }
    std::fclose(fp);
    r.status = 200;
    r.content_type = guess_mime(fpath);
    return r;
}

HttpResponse HttpClient::fetch_http(const Url& url, int redirects_left, bool xhr,
                                    std::string_view method,
                                    const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                    std::string_view req_body) {
    HttpResponse r;
    r.final_url = url;

    const auto req_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(12000);
    auto remaining_ms = [&]() -> int {
        return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            req_deadline - std::chrono::steady_clock::now()).count());
    };

    int fd = connect_tcp(url.host, url.effective_port(), r.error, 5000);
    if (fd < 0) return r;

    const bool use_tls = (url.scheme == "https");
    TlsStream tls;
    if (use_tls) {
        int rem = remaining_ms();
        if (rem <= 0) { r.error = "HTTP request timed out"; ::close(fd); return r; }
        set_sock_timeout_ms(fd, std::min(rem, 5000));
        if (!tls.connect(fd, url.host, r.error, true)) {
            ::close(fd);
            return r;
        }
    }

    std::string meth = method.empty() ? std::string("GET") : std::string(method);
    if (use_tls && tls.negotiated_alpn() == "h2") {
        H2HeaderList h2hdrs;
        h2hdrs.emplace_back(":method", meth);
        h2hdrs.emplace_back(":scheme", "https");
        h2hdrs.emplace_back(":authority", url.host);
        h2hdrs.emplace_back(":path", url.request_target());
        bool has_accept = false, has_ct = false, has_cookie = false, has_ua = false, has_xrw = false;
        if (extra_headers) {
            for (const auto& kv : *extra_headers) {
                std::string lk = ascii_lower(kv.first);
                if (lk == "host" || lk == "content-length" || lk == "connection" || lk == "accept-encoding" || lk == "transfer-encoding") continue;
                if (lk == "accept") has_accept = true;
                else if (lk == "content-type") has_ct = true;
                else if (lk == "cookie") has_cookie = true;
                else if (lk == "user-agent") has_ua = true;
                else if (lk == "x-requested-with") has_xrw = true;
                h2hdrs.emplace_back(std::move(lk), kv.second);
            }
        }
        if (!has_ua) h2hdrs.emplace_back("user-agent", _user_agent);
        if (!has_accept) {
            h2hdrs.emplace_back("accept", xhr
                ? "application/json, text/plain, */*"
                : "text/html,application/xhtml+xml,text/css,image/jxl,image/webp,image/png,image/jpeg,image/gif,image/svg+xml,*/*;q=0.8");
        }
        h2hdrs.emplace_back("accept-language", "en-US,en;q=0.9");
        h2hdrs.emplace_back("accept-encoding", "gzip, deflate, zstd");
        if (xhr) {
            if (!has_xrw) h2hdrs.emplace_back("x-requested-with", "XMLHttpRequest");
            h2hdrs.emplace_back("sec-fetch-dest", "empty");
            h2hdrs.emplace_back("sec-fetch-mode", "cors");
            h2hdrs.emplace_back("sec-fetch-site", "same-origin");
        } else {
            h2hdrs.emplace_back("sec-fetch-dest", "document");
            h2hdrs.emplace_back("sec-fetch-mode", "navigate");
            h2hdrs.emplace_back("sec-fetch-site", "none");
            h2hdrs.emplace_back("upgrade-insecure-requests", "1");
        }
        if (!has_cookie) {
            std::string cookie_hdr;
            {
                std::lock_guard<std::mutex> lk(_cookie_mu);
                auto cit = _cookies.find(ascii_lower(url.host));
                if (cit != _cookies.end()) {
                    for (const auto& kv : cit->second) {
                        if (!cookie_hdr.empty()) cookie_hdr += "; ";
                        cookie_hdr += kv.first + "=" + kv.second;
                    }
                }
            }
            if (!cookie_hdr.empty()) h2hdrs.emplace_back("cookie", std::move(cookie_hdr));
        }
        if (!req_body.empty() && !has_ct) h2hdrs.emplace_back("content-type", "text/plain;charset=UTF-8");

        auto h2res = h2_perform_request(
            h2hdrs,
            reinterpret_cast<const uint8_t*>(req_body.data()), req_body.size(),
            [&](uint8_t* dst, size_t n) -> ssize_t {
                int rem = remaining_ms();
                if (rem <= 0) return -1;
                if (rem < 5000) set_sock_timeout_ms(fd, rem);
                return tls.read(dst, n);
            },
            [&](const uint8_t* src, size_t n) -> bool {
                size_t sent = 0;
                while (sent < n) {
                    int rem = remaining_ms();
                    if (rem <= 0) return false;
                    if (rem < 5000) set_sock_timeout_ms(fd, rem);
                    ssize_t w = tls.write(src + sent, n - sent);
                    if (w <= 0) return false;
                    sent += static_cast<size_t>(w);
                }
                return true;
            });
        tls.close();
        ::close(fd);
        if (!h2res.error.empty()) { r.error = std::move(h2res.error); return r; }
        r.status = h2res.status;
        for (const auto& kv : h2res.headers) {
            std::string key = ascii_lower(kv.first);
            if (key == "set-cookie") {
                std::string_view pair = trim_view(std::string_view(kv.second).substr(0, kv.second.find(';')));
                size_t eq = pair.find('=');
                if (eq != std::string_view::npos && eq > 0) {
                    std::string ck = trim(pair.substr(0, eq));
                    std::string cv = trim(pair.substr(eq + 1));
                    std::lock_guard<std::mutex> lk(_cookie_mu);
                    _cookies[ascii_lower(url.host)][std::move(ck)] = std::move(cv);
                }
            }
            r.headers[key] = kv.second;
        }
        if ((r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308) &&
            redirects_left > 0) {
            auto it = r.headers.find("location");
            if (it != r.headers.end() && !it->second.empty()) {
                Url next = Url::resolve(url, it->second);
                if (next.valid) {
                    bool keep_body = (r.status == 307 || r.status == 308);
                    return fetch_uncached(next, redirects_left - 1, xhr,
                                          keep_body ? meth : std::string_view("GET"),
                                          extra_headers, keep_body ? req_body : std::string_view{});
                }
            }
        }
        auto ct = r.headers.find("content-type");
        if (ct != r.headers.end()) r.content_type = ct->second;
        std::vector<uint8_t> decoded = std::move(h2res.body);
        auto ce = r.headers.find("content-encoding");
        if (ce != r.headers.end()) {
            std::string enc = ascii_lower(ce->second);
            std::vector<uint8_t> uncomp;
            if (enc.find("gzip") != std::string::npos && gunzip(decoded.data(), decoded.size(), uncomp)) {
                decoded = std::move(uncomp);
            } else if (enc.find("deflate") != std::string::npos && inflate_auto(decoded.data(), decoded.size(), uncomp)) {
                decoded = std::move(uncomp);
            } else if (enc.find("zstd") != std::string::npos && decode_zstd(decoded.data(), decoded.size(), uncomp)) {
                decoded = std::move(uncomp);
            }
        }
        r.body = std::move(decoded);
        return r;
    }
    bool has_accept = false, has_ct = false, has_cookie = false, has_ua = false;
    std::string custom_hdrs;
    if (extra_headers) {
        for (const auto& kv : *extra_headers) {
            std::string lk = ascii_lower(kv.first);
            if (lk == "host" || lk == "content-length" || lk == "connection" || lk == "accept-encoding") continue;
            if (lk == "accept") has_accept = true;
            else if (lk == "content-type") has_ct = true;
            else if (lk == "cookie") has_cookie = true;
            else if (lk == "user-agent") has_ua = true;
            custom_hdrs += kv.first + ": " + kv.second + "\r\n";
        }
    }

    std::string req = meth + " " + url.request_target() + " HTTP/1.1\r\n"
                      "Host: " + url.host + "\r\n";
    if (!has_ua) req += "User-Agent: " + _user_agent + "\r\n";
    if (!has_accept) {
        req += xhr
            ? "Accept: application/json, text/plain, */*\r\n"
            : "Accept: text/html,application/xhtml+xml,text/css,image/jxl,image/webp,image/png,image/jpeg,image/gif,image/svg+xml,*/*;q=0.8\r\n";
    }
    req += "Accept-Language: en-US,en;q=0.9\r\n"
           "Accept-Encoding: gzip, deflate, zstd\r\n";
    if (xhr) {
        req += "X-Requested-With: XMLHttpRequest\r\n"
               "Sec-Fetch-Dest: empty\r\n"
               "Sec-Fetch-Mode: cors\r\n"
               "Sec-Fetch-Site: same-origin\r\n";
    } else {
        req += "Sec-Fetch-Dest: document\r\n"
               "Sec-Fetch-Mode: navigate\r\n"
               "Sec-Fetch-Site: none\r\n"
               "Upgrade-Insecure-Requests: 1\r\n";
    }
    if (!has_cookie) {
        std::string cookie_hdr;
        {
            std::lock_guard<std::mutex> lk(_cookie_mu);
            auto cit = _cookies.find(ascii_lower(url.host));
            if (cit != _cookies.end()) {
                for (const auto& kv : cit->second) {
                    if (!cookie_hdr.empty()) cookie_hdr += "; ";
                    cookie_hdr += kv.first + "=" + kv.second;
                }
            }
        }
        if (!cookie_hdr.empty()) req += "Cookie: " + cookie_hdr + "\r\n";
    }
    req += custom_hdrs;
    if (!req_body.empty() || meth == "POST" || meth == "PUT") {
        if (!has_ct) req += "Content-Type: text/plain;charset=UTF-8\r\n";
        req += "Content-Length: " + std::to_string(req_body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    if (!req_body.empty()) req.append(req_body.data(), req_body.size());

    size_t sent = 0;
    while (sent < req.size()) {
        ssize_t w = use_tls
            ? tls.write(reinterpret_cast<const uint8_t*>(req.data() + sent), req.size() - sent)
            : ::send(fd, req.data() + sent, req.size() - sent, 0);
        if (w <= 0) {
            r.error = "HTTP send failed";
            if (use_tls) tls.close();
            ::close(fd);
            return r;
        }
        sent += static_cast<size_t>(w);
    }

    std::vector<uint8_t> raw;
    uint8_t buf[16384];
    size_t hdr_end = std::string::npos;
    bool hdrs_inspected = false;
    bool bodyless_resp = false;
    bool is_chunked_resp = false;
    bool has_content_len = false;
    size_t expected_content_len = 0;
    size_t hdr_scan_from = 0;

    for (;;) {
        int rem = remaining_ms();
        if (rem <= 0) break;
        if (rem < 5000) set_sock_timeout_ms(fd, rem);
        ssize_t n = use_tls ? tls.read(buf, sizeof(buf)) : ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.insert(raw.end(), buf, buf + n);
        if (raw.size() > (24u << 20)) break;

        if (hdr_end == std::string::npos && raw.size() >= 4) {
            size_t start = hdr_scan_from > 3 ? (hdr_scan_from - 3) : 0;
            for (size_t i = start; i + 3 < raw.size(); ++i) {
                if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
                    hdr_end = i;
                    break;
                }
            }
            hdr_scan_from = raw.size();
        }
        if (hdr_end != std::string::npos && !hdrs_inspected) {
            hdrs_inspected = true;
            std::string_view ht(reinterpret_cast<const char*>(raw.data()), hdr_end);
            int st_code = 0;
            size_t ls = 0;
            bool fl = true;
            while (ls < ht.size()) {
                size_t eol = ht.find("\r\n", ls);
                if (eol == std::string_view::npos) eol = ht.size();
                std::string_view ln = ht.substr(ls, eol - ls);
                ls = (eol + 2 <= ht.size()) ? (eol + 2) : ht.size();
                if (fl) {
                    fl = false;
                    size_t sp1 = ln.find(' ');
                    if (sp1 != std::string_view::npos) {
                        size_t sp2 = ln.find(' ', sp1 + 1);
                        parse_int(sp2 == std::string_view::npos ? ln.substr(sp1 + 1) : ln.substr(sp1 + 1, sp2 - sp1 - 1), st_code);
                    }
                    continue;
                }
                size_t col = ln.find(':');
                if (col == std::string_view::npos) continue;
                std::string k = ascii_lower(trim_view(ln.substr(0, col)));
                std::string_view v = trim_view(ln.substr(col + 1));
                if (k == "transfer-encoding" && ascii_lower(v).find("chunked") != std::string::npos) {
                    is_chunked_resp = true;
                } else if (k == "content-length") {
                    int cl_int = -1;
                    if (parse_int(v, cl_int) && cl_int >= 0) {
                        has_content_len = true;
                        expected_content_len = static_cast<size_t>(cl_int);
                    }
                }
            }
            // RFC 9112 §6.3: HEAD, 1xx, 204, and 304 responses never carry a message body
            if (ascii_ieq(meth, "HEAD") || (st_code >= 100 && st_code < 200) || st_code == 204 || st_code == 304)
                bodyless_resp = true;
        }
        if (hdrs_inspected) {
            const size_t body_got = raw.size() - (hdr_end + 4);
            if (bodyless_resp) break;
            if (is_chunked_resp) {
                if (is_chunked_complete(raw.data() + hdr_end + 4, body_got)) break;
            } else if (has_content_len && body_got >= expected_content_len) {
                break;
            }
        }
    }
    if (use_tls) tls.close();
    ::close(fd);

    if (hdr_end == std::string::npos) {
        r.error = "Malformed HTTP response";
        return r;
    }

    std::string_view hdr_text(reinterpret_cast<const char*>(raw.data()), hdr_end);
    size_t line_start = 0;
    bool first_line = true;
    while (line_start < hdr_text.size()) {
        size_t eol = hdr_text.find("\r\n", line_start);
        if (eol == std::string_view::npos) eol = hdr_text.size();
        std::string_view line = hdr_text.substr(line_start, eol - line_start);
        line_start = (eol + 2 <= hdr_text.size()) ? (eol + 2) : hdr_text.size();
        if (first_line) {
            first_line = false;
            size_t sp1 = line.find(' ');
            if (sp1 != std::string_view::npos) {
                size_t sp2 = line.find(' ', sp1 + 1);
                std::string_view code = (sp2 == std::string_view::npos)
                    ? line.substr(sp1 + 1)
                    : line.substr(sp1 + 1, sp2 - sp1 - 1);
                parse_int(code, r.status);
            }
            continue;
        }
        size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string key = ascii_lower(trim_view(line.substr(0, colon)));
            std::string val = trim(line.substr(colon + 1));
            if (key == "set-cookie") {
                std::string_view pair = trim_view(std::string_view(val).substr(0, val.find(';')));
                size_t eq = pair.find('=');
                if (eq != std::string_view::npos && eq > 0) {
                    std::string ck = trim(pair.substr(0, eq));
                    std::string cv = trim(pair.substr(eq + 1));
                    std::lock_guard<std::mutex> lk(_cookie_mu);
                    _cookies[ascii_lower(url.host)][std::move(ck)] = std::move(cv);
                }
            }
            r.headers[key] = val;
        }
    }

    if ((r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308) &&
        redirects_left > 0) {
        auto it = r.headers.find("location");
        if (it != r.headers.end() && !it->second.empty()) {
            Url next = Url::resolve(url, it->second);
            if (next.valid) {
                bool keep_body = (r.status == 307 || r.status == 308);
                return fetch_uncached(next, redirects_left - 1, xhr,
                                      keep_body ? meth : std::string_view("GET"),
                                      extra_headers, keep_body ? req_body : std::string_view{});
            }
        }
    }

    auto ct = r.headers.find("content-type");
    if (ct != r.headers.end()) r.content_type = ct->second;

    const uint8_t* body_ptr = raw.data() + hdr_end + 4;
    size_t body_len = raw.size() - (hdr_end + 4);
    std::vector<uint8_t> decoded;

    auto te = r.headers.find("transfer-encoding");
    if (te != r.headers.end() && ascii_lower(te->second).find("chunked") != std::string::npos) {
        decode_chunked(body_ptr, body_len, decoded);
    } else {
        decoded.assign(body_ptr, body_ptr + body_len);
    }

    auto ce = r.headers.find("content-encoding");
    if (ce != r.headers.end()) {
        std::string enc = ascii_lower(ce->second);
        std::vector<uint8_t> uncomp;
        if (enc.find("gzip") != std::string::npos && gunzip(decoded.data(), decoded.size(), uncomp)) {
            decoded = std::move(uncomp);
        } else if (enc.find("deflate") != std::string::npos && inflate_auto(decoded.data(), decoded.size(), uncomp)) {
            decoded = std::move(uncomp);
        } else if (enc.find("zstd") != std::string::npos && decode_zstd(decoded.data(), decoded.size(), uncomp)) {
            decoded = std::move(uncomp);
        }
    }

    r.body = std::move(decoded);
    return r;
}

} // namespace brwsr
