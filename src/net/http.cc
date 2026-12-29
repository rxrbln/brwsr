// HTTP/1.1, file://, data:, and about: resource loader with krnl decompressors & parallel batching
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/http.h"
#include "core/str.h"
#include "net/brotli.h"
#include "net/http2.h"
#include "net/tls.h"

#include "abi/endian.h"
#include "common/decompress.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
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

// RFC 9110 §8.4: decode single or comma-separated stacked Content-Encoding tokens in reverse order.
void decompress_body(std::string_view content_encoding, std::vector<uint8_t>& body) {
    if (content_encoding.empty() || body.empty()) return;
    std::vector<std::string> tokens;
    size_t pos = 0;
    while (pos < content_encoding.size()) {
        size_t comma = content_encoding.find(',', pos);
        if (comma == std::string_view::npos) comma = content_encoding.size();
        std::string tok = ascii_lower(trim_view(content_encoding.substr(pos, comma - pos)));
        if (!tok.empty() && tok != "identity") tokens.push_back(std::move(tok));
        pos = comma + 1;
    }
    for (auto it = tokens.rbegin(); it != tokens.rend(); ++it) {
        std::vector<uint8_t> uncomp;
        bool ok = false;
        if (*it == "br") {
            ok = decompress_brotli(body.data(), body.size(), uncomp);
        } else if (*it == "gzip" || *it == "x-gzip") {
            ok = gunzip(body.data(), body.size(), uncomp);
        } else if (*it == "deflate") {
            ok = inflate_auto(body.data(), body.size(), uncomp);
        } else if (*it == "zstd") {
            ok = decode_zstd(body.data(), body.size(), uncomp);
        }
        if (!ok) break;
        body = std::move(uncomp);
    }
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

int64_t monotonic_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

void set_sock_timeout_ms(int fd, int ms) {
    if (fd < 0) return;
#if defined(SO_RCVTIMEO) && defined(SO_SNDTIMEO)
    int clamped = ms < 1 ? 1 : ms;
    struct timeval tv{};
    tv.tv_sec = clamped / 1000;
    tv.tv_usec = (clamped % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#else
    (void)ms;
#endif
}

int connect_tcp(const std::string& host, uint16_t port, std::string& error, int timeout_ms = 5000) {
#ifdef BRWSR_KRNL
    (void)timeout_ms;
    struct hostent* he = ::gethostbyname(host.c_str());
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
        error = "DNS resolution failed for " + host;
        return -1;
    }
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        error = "TCP socket creation failed";
        return -1;
    }
    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = abi::cpu_to_be16(port);
    std::memcpy(&sa.sin_addr, he->h_addr_list[0], 4);
    if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)) != 0) {
        ::close(fd);
        error = "TCP connect failed to " + host + ":" + std::to_string(port);
        return -1;
    }
    return fd;
#else
    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    std::string port_s = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        error = "DNS resolution failed for " + host;
        return -1;
    }
    const int64_t deadline_ms = monotonic_ms() + timeout_ms;
    int fd = -1;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        int rem_ms = static_cast<int>(deadline_ms - monotonic_ms());
        if (rem_ms <= 0) break;
        int attempt_ms = p->ai_next ? std::min(rem_ms, 2000) : rem_ms;

        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;

        set_sock_timeout_ms(fd, timeout_ms);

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
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) error = "TCP connect failed to " + host + ":" + port_s;
    return fd;
#endif
}

} // namespace

struct HttpClient::ConnPool {
    struct Entry {
        std::string origin_key;
        int fd = -1;
        std::unique_ptr<TlsStream> tls;
        int64_t last_used_ms = 0;
    };

    static constexpr size_t kMaxTotal = 16;
    static constexpr size_t kMaxPerOrigin = 4;
    static constexpr int64_t kIdleTtlMs = 25000;

    std::vector<Entry> conns;
#ifndef BRWSR_KRNL
    std::mutex mu;
#endif

    static void close_entry(Entry& e) {
        if (e.tls) { e.tls->close(); e.tls.reset(); }
        if (e.fd >= 0) { ::close(e.fd); e.fd = -1; }
    }

    ~ConnPool() {
        for (auto& e : conns) close_entry(e);
        conns.clear();
    }

    bool acquire(const std::string& origin, int& out_fd, std::unique_ptr<TlsStream>& out_tls) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        const int64_t now = monotonic_ms();
        // Evict expired idle entries
        for (size_t i = 0; i < conns.size();) {
            if ((now - conns[i].last_used_ms) > kIdleTtlMs || conns[i].fd < 0) {
                close_entry(conns[i]);
                conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
        // Prefer most recently used connection for this origin
        for (size_t i = conns.size(); i-- > 0;) {
            if (conns[i].origin_key != origin) continue;
            Entry e = std::move(conns[i]);
            conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
#ifndef BRWSR_KRNL
            struct pollfd pfd{e.fd, POLLIN | POLLERR | POLLHUP, 0};
            int pr = ::poll(&pfd, 1, 0);
            if (pr != 0) {
                // Socket has unexpected readable data, EOF (FIN), or error; discard
                close_entry(e);
                continue;
            }
#endif
            out_fd = e.fd;
            out_tls = std::move(e.tls);
            e.fd = -1;
            return true;
        }
        return false;
    }

    void release(const std::string& origin, int fd, std::unique_ptr<TlsStream> tls) {
        if (fd < 0) {
            if (tls) tls->close();
            return;
        }
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        size_t per_origin = 0;
        for (const auto& e : conns) {
            if (e.origin_key == origin) ++per_origin;
        }
        if (per_origin >= kMaxPerOrigin) {
            for (size_t i = 0; i < conns.size(); ++i) {
                if (conns[i].origin_key == origin) {
                    close_entry(conns[i]);
                    conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
                    break;
                }
            }
        }
        while (conns.size() >= kMaxTotal) {
            close_entry(conns.front());
            conns.erase(conns.begin());
        }
        Entry e;
        e.origin_key = origin;
        e.fd = fd;
        e.tls = std::move(tls);
        e.last_used_ms = monotonic_ms();
        conns.push_back(std::move(e));
    }
};

HttpClient::HttpClient() : _pool(std::make_unique<ConnPool>()) {}

HttpClient::~HttpClient() {
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        _async_stop = true;
        _async_queue.clear();
    }
    _async_cv.notify_all();
    for (auto& th : _async_workers) {
        if (th.joinable()) th.join();
    }
    _async_workers.clear();
#endif
    _pool.reset();
}

void HttpClient::clear_cache() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
    _cache.clear();
}

#ifndef BRWSR_KRNL
void HttpClient::ensure_async_workers_locked() {
    if (!_async_workers.empty()) return;
    constexpr int kAsyncWorkers = 4;
    _async_workers.reserve(kAsyncWorkers);
    for (int i = 0; i < kAsyncWorkers; ++i) {
        _async_workers.emplace_back([this]() { async_worker_loop(); });
    }
}

void HttpClient::async_worker_loop() {
    for (;;) {
        PendingAsync job;
        {
            std::unique_lock<std::mutex> lk(_async_mu);
            _async_cv.wait(lk, [this]() { return _async_stop || !_async_queue.empty(); });
            if (_async_stop && _async_queue.empty()) return;
            job = std::move(_async_queue.front());
            _async_queue.pop_front();
        }
        HttpResponse resp = send(job.req, job.max_redirects);
        {
            std::lock_guard<std::mutex> lk(_async_mu);
            if (!_async_stop) {
                _async_done.push_back(CompletedFetch{job.id, std::move(job.req), std::move(resp)});
            }
        }
        _async_inflight.fetch_sub(1, std::memory_order_release);
    }
}
#endif

uint64_t HttpClient::enqueue_async(const HttpRequest& req, int max_redirects) {
#ifndef BRWSR_KRNL
    const uint64_t id = _next_async_id.fetch_add(1, std::memory_order_relaxed);
    _async_inflight.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        ensure_async_workers_locked();
        _async_queue.push_back(PendingAsync{id, req, max_redirects});
    }
    _async_cv.notify_one();
    return id;
#else
    const uint64_t id = _next_async_id++;
    HttpResponse resp = send(req, max_redirects);
    _async_done.push_back(CompletedFetch{id, req, std::move(resp)});
    return id;
#endif
}

uint64_t HttpClient::fetch_async(const Url& url, int max_redirects, bool xhr) {
    HttpRequest req;
    req.url = url;
    req.method = "GET";
    req.xhr = xhr;
    return enqueue_async(req, max_redirects);
}

size_t HttpClient::poll_completed(std::vector<CompletedFetch>& out) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_async_mu);
#endif
    const size_t n = _async_done.size();
    if (n == 0) return 0;
    out.reserve(out.size() + n);
    for (auto& item : _async_done) out.push_back(std::move(item));
    _async_done.clear();
    return n;
}

bool HttpClient::has_pending_async() const {
#ifndef BRWSR_KRNL
    if (_async_inflight.load(std::memory_order_acquire) > 0) return true;
    std::lock_guard<std::mutex> lk(_async_mu);
    return !_async_done.empty();
#else
    return !_async_done.empty();
#endif
}

void HttpClient::cancel_pending_async() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_async_mu);
    const size_t dropped = _async_queue.size();
    _async_queue.clear();
    _async_done.clear();
    if (dropped > 0) _async_inflight.fetch_sub(dropped, std::memory_order_acq_rel);
#else
    _async_queue.clear();
    _async_done.clear();
#endif
}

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
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        auto it = _cache.find(key);
        if (it != _cache.end()) return it->second;
    }

    HttpResponse r = fetch_uncached(url, max_redirects, xhr);
    if (r.ok() && url.scheme != "about" && r.body.size() < (8u << 20)) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        _cache[key] = r;
    }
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

HttpResponse HttpClient::follow_redirect(const Url& from_url, int status, std::string_view location,
                                         int redirects_left, bool xhr, std::string_view method,
                                         const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                         std::string_view req_body) {
    Url next = Url::resolve(from_url, location);
    if (!next.valid) return HttpResponse{};

    // RFC 9110 §15.4.8 (307) & §15.4.9 (308): preserve exact method and request body.
    // RFC 9110 §15.4.4 (303): change to GET unless HEAD, dropping body.
    // RFC 9110 §15.4.2/3 (301/302): change POST to GET, dropping body; preserve other methods.
    std::string next_meth(method.empty() ? std::string_view("GET") : method);
    bool drop_body = false;
    if (status == 307 || status == 308) {
        drop_body = false;
    } else if (status == 303) {
        if (!ascii_ieq(next_meth, "HEAD")) next_meth = "GET";
        drop_body = true;
    } else if (status == 301 || status == 302) {
        if (ascii_ieq(next_meth, "POST")) {
            next_meth = "GET";
            drop_body = true;
        }
    }

    const bool cross_origin = !ascii_ieq(from_url.scheme, next.scheme) ||
                              !ascii_ieq(from_url.host, next.host) ||
                              from_url.effective_port() != next.effective_port();

    std::vector<std::pair<std::string, std::string>> filtered_hdrs;
    const std::vector<std::pair<std::string, std::string>>* fwd_hdrs = extra_headers;
    if (extra_headers && (drop_body || cross_origin)) {
        filtered_hdrs.reserve(extra_headers->size());
        for (const auto& kv : *extra_headers) {
            std::string lk = ascii_lower(kv.first);
            if (drop_body && (lk == "content-type" || lk == "content-length" || lk == "content-encoding")) continue;
            if (cross_origin && (lk == "authorization" || lk == "cookie")) continue;
            filtered_hdrs.push_back(kv);
        }
        fwd_hdrs = &filtered_hdrs;
    }

    return fetch_uncached(next, redirects_left - 1, xhr, next_meth, fwd_hdrs,
                          drop_body ? std::string_view{} : req_body);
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
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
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
    }
    if (todo.empty()) return out;

#ifndef BRWSR_KRNL
    int nthreads = std::min(std::max(1, max_concurrency), static_cast<int>(todo.size()));
    if (nthreads > 1) {
        std::atomic<size_t> next_idx{0};
        std::mutex out_mu;
        auto worker = [&]() {
            for (;;) {
                size_t i = next_idx.fetch_add(1);
                if (i >= todo.size()) break;
                HttpResponse r = fetch_uncached(todo[i], 6, xhr);
                std::string key = todo[i].str();
                std::string ckey = xhr ? ("xhr:" + key) : key;
                if (r.ok() && r.body.size() < (8u << 20)) {
                    std::lock_guard<std::mutex> clk(_cache_mu);
                    _cache[ckey] = r;
                }
                std::lock_guard<std::mutex> lk(out_mu);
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
        if (r.ok() && r.body.size() < (8u << 20)) {
#ifndef BRWSR_KRNL
            std::lock_guard<std::mutex> clk(_cache_mu);
#endif
            _cache[ckey] = r;
        }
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

    const int64_t req_deadline_ms = monotonic_ms() + 12000;
    auto remaining_ms = [&]() -> int {
        return static_cast<int>(req_deadline_ms - monotonic_ms());
    };

    const bool use_tls = (url.scheme == "https");
    const uint16_t port = url.effective_port();
    const std::string origin_key = url.scheme + "://" + ascii_lower(url.host) + ":" + std::to_string(port);
    std::string authority = url.host;
    if ((!use_tls && port != 80) || (use_tls && port != 443)) {
        authority += ":" + std::to_string(port);
    }

    std::string meth = method.empty() ? std::string("GET") : std::string(method);
    const bool idempotent = ascii_ieq(meth, "GET") || ascii_ieq(meth, "HEAD");

    int fd = -1;
    std::unique_ptr<TlsStream> tls;
    bool reused_conn = false;

    auto open_fresh = [&]() -> bool {
        if (tls) { tls->close(); tls.reset(); }
        if (fd >= 0) { ::close(fd); fd = -1; }
        reused_conn = false;
        r.error.clear();
        fd = connect_tcp(url.host, port, r.error, 5000);
        if (fd < 0) return false;
        if (use_tls) {
            int rem = remaining_ms();
            if (rem <= 0) { r.error = "HTTP request timed out"; ::close(fd); fd = -1; return false; }
            set_sock_timeout_ms(fd, std::min(rem, 5000));
            tls = std::make_unique<TlsStream>();
            if (!tls->connect(fd, url.host, r.error, true)) {
                tls.reset();
                ::close(fd);
                fd = -1;
                return false;
            }
        }
        return true;
    };

    if (_pool && _pool->acquire(origin_key, fd, tls)) {
        reused_conn = true;
        int rem = remaining_ms();
        if (rem > 0) set_sock_timeout_ms(fd, std::min(rem, 5000));
    } else if (!open_fresh()) {
        return r;
    }

    if (use_tls && tls && tls->negotiated_alpn() == "h2") {
        H2HeaderList h2hdrs;
        h2hdrs.emplace_back(":method", meth);
        h2hdrs.emplace_back(":scheme", "https");
        h2hdrs.emplace_back(":authority", authority);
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
        h2hdrs.emplace_back("accept-encoding", "gzip, deflate, zstd, br");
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
#ifndef BRWSR_KRNL
                std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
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
                return tls->read(dst, n);
            },
            [&](const uint8_t* src, size_t n) -> bool {
                size_t sent = 0;
                while (sent < n) {
                    int rem = remaining_ms();
                    if (rem <= 0) return false;
                    if (rem < 5000) set_sock_timeout_ms(fd, rem);
                    ssize_t w = tls->write(src + sent, n - sent);
                    if (w <= 0) return false;
                    sent += static_cast<size_t>(w);
                }
                return true;
            });
        tls->close();
        tls.reset();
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
#ifndef BRWSR_KRNL
                    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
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
                    return follow_redirect(url, r.status, it->second, redirects_left, xhr, meth, extra_headers, req_body);
                }
            }
        }
        auto ct = r.headers.find("content-type");
        if (ct != r.headers.end()) r.content_type = ct->second;
        std::vector<uint8_t> decoded = std::move(h2res.body);
        auto ce = r.headers.find("content-encoding");
        if (ce != r.headers.end()) {
            decompress_body(ce->second, decoded);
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
                      "Host: " + authority + "\r\n";
    if (!has_ua) req += "User-Agent: " + _user_agent + "\r\n";
    if (!has_accept) {
        req += xhr
            ? "Accept: application/json, text/plain, */*\r\n"
            : "Accept: text/html,application/xhtml+xml,text/css,image/jxl,image/webp,image/png,image/jpeg,image/gif,image/svg+xml,*/*;q=0.8\r\n";
    }
    req += "Accept-Language: en-US,en;q=0.9\r\n"
           "Accept-Encoding: gzip, deflate, zstd, br\r\n";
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
#ifndef BRWSR_KRNL
            std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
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
    if (!req_body.empty() || meth == "POST" || meth == "PUT" || meth == "PATCH") {
        if (!has_ct) req += "Content-Type: text/plain;charset=UTF-8\r\n";
        req += "Content-Length: " + std::to_string(req_body.size()) + "\r\n";
    }
    req += "Connection: keep-alive\r\n\r\n";
    if (!req_body.empty()) req.append(req_body.data(), req_body.size());

    std::vector<uint8_t> raw;
    size_t hdr_end = std::string::npos;
    bool hdrs_inspected = false;
    bool bodyless_resp = false;
    bool is_chunked_resp = false;
    bool has_content_len = false;
    bool server_close = false;
    bool saw_eof = false;
    size_t expected_content_len = 0;

    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t sent = 0;
        bool send_ok = true;
        while (sent < req.size()) {
            ssize_t w = (use_tls && tls)
                ? tls->write(reinterpret_cast<const uint8_t*>(req.data() + sent), req.size() - sent)
                : ::send(fd, req.data() + sent, req.size() - sent, 0);
            if (w <= 0) {
                send_ok = false;
                break;
            }
            sent += static_cast<size_t>(w);
        }
        if (!send_ok) {
            if (reused_conn && idempotent && attempt == 0 && open_fresh()) continue;
            r.error = "HTTP send failed";
            if (tls) { tls->close(); tls.reset(); }
            if (fd >= 0) ::close(fd);
            return r;
        }

        raw.clear();
        uint8_t buf[16384];
        hdr_end = std::string::npos;
        hdrs_inspected = false;
        bodyless_resp = false;
        is_chunked_resp = false;
        has_content_len = false;
        server_close = false;
        saw_eof = false;
        expected_content_len = 0;
        size_t hdr_scan_from = 0;

        for (;;) {
            int rem = remaining_ms();
            if (rem <= 0) { saw_eof = true; break; }
            if (rem < 5000) set_sock_timeout_ms(fd, rem);
            ssize_t n = (use_tls && tls) ? tls->read(buf, sizeof(buf)) : ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) { saw_eof = true; break; }
            raw.insert(raw.end(), buf, buf + n);
            if (raw.size() > (24u << 20)) { saw_eof = true; break; }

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
                    } else if (k == "connection" && ascii_lower(v).find("close") != std::string::npos) {
                        server_close = true;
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

        // Transparently retry once if a pooled keep-alive socket closed cleanly before any response bytes
        if (raw.empty() && reused_conn && idempotent && attempt == 0 && open_fresh()) {
            continue;
        }
        break;
    }

    const bool can_keep_alive =
        _pool && !server_close && !saw_eof && hdr_end != std::string::npos &&
        (bodyless_resp || is_chunked_resp ||
         (has_content_len && (raw.size() - (hdr_end + 4)) == expected_content_len));
    if (can_keep_alive) {
        _pool->release(origin_key, fd, std::move(tls));
        fd = -1;
    } else {
        if (tls) { tls->close(); tls.reset(); }
        if (fd >= 0) { ::close(fd); fd = -1; }
    }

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
#ifndef BRWSR_KRNL
                    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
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
                return follow_redirect(url, r.status, it->second, redirects_left, xhr, meth, extra_headers, req_body);
            }
        }
    }

    auto ct = r.headers.find("content-type");
    if (ct != r.headers.end()) r.content_type = ct->second;

    const uint8_t* body_ptr = raw.data() + hdr_end + 4;
    size_t body_len = raw.size() - (hdr_end + 4);
    if (bodyless_resp) body_len = 0;
    else if (!is_chunked_resp && has_content_len && body_len > expected_content_len)
        body_len = expected_content_len;

    std::vector<uint8_t> decoded;
    if (is_chunked_resp) {
        decode_chunked(body_ptr, body_len, decoded);
    } else {
        decoded.assign(body_ptr, body_ptr + body_len);
    }

    auto ce = r.headers.find("content-encoding");
    if (ce != r.headers.end()) {
        decompress_body(ce->second, decoded);
    }

    r.body = std::move(decoded);
    return r;
}

} // namespace brwsr
