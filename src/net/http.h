// HTTP/1.1, file://, data:, and about: resource loader with persistent cache, RFC 6265bis cookies & CORS
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"
#include "net/quic.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef BRWSR_KRNL
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

namespace brwsr {

// Parse RFC 7231 / RFC 6265 HTTP-date (IMF-fixdate, RFC 850, ANSI asctime) into Unix epoch seconds.
bool parse_http_date(std::string_view date_str, int64_t& out_epoch);

enum class CookieSameSite : uint8_t {
    Lax = 0,
    Strict = 1,
    None = 2,
};

struct HttpRequest {
    Url url;
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool xhr = false;
};

struct HttpResponse {
    int status = 0;
    Url final_url;
    std::unordered_map<std::string, std::string> headers;
    std::vector<uint8_t> body;
    std::string content_type;
    std::string error;

    bool ok() const { return status >= 200 && status < 300 && error.empty(); }
    std::string body_text() const {
        return std::string(reinterpret_cast<const char*>(body.data()), body.size());
    }
};

struct CompletedFetch {
    uint64_t id = 0;
    HttpRequest request;
    HttpResponse response;
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    HttpResponse fetch(const Url& url, int max_redirects = 8, bool xhr = false);
    HttpResponse fetch(std::string_view url_str, int max_redirects = 8);
    HttpResponse send(const HttpRequest& req, int max_redirects = 8);

    // Fetch Standard CORS request with automatic OPTIONS preflight for non-simple cross-origin requests.
    HttpResponse send_cors(const HttpRequest& req, std::string_view page_origin,
                           bool credentials = false, int max_redirects = 8);

    // Parallel batch fetch for subresources (deduplicated + cached).
    std::unordered_map<std::string, HttpResponse> fetch_batch(const std::vector<Url>& urls, int max_concurrency = 8, bool xhr = false);

    // Non-blocking background fetch queue (thread-pool on Linux, immediate fallback on krnl).
    uint64_t enqueue_async(const HttpRequest& req, int max_redirects = 8);
    uint64_t fetch_async(const HttpRequest& req, int max_redirects = 8) { return enqueue_async(req, max_redirects); }
    uint64_t fetch_async(const Url& url, int max_redirects = 8, bool xhr = false);
    size_t poll_completed(std::vector<CompletedFetch>& out);
    bool has_pending_async() const;
    void cancel_pending_async();

    // Persistent disk HTTP cache configuration (SHA-256 hashed filenames, conditional revalidation).
    static std::string default_cache_dir();
    void set_cache_dir(std::string dir);
    const std::string& cache_dir() const { return _cache_dir; }
    void clear_cache();

    void set_user_agent(std::string ua) { _user_agent = std::move(ua); }
    const std::string& user_agent() const { return _user_agent; }

    // RFC 6265bis Cookie Jar with __Secure-/__Host- prefixes, SameSite, expiry, and persistence.
    void store_set_cookie(const Url& url, std::string_view set_cookie_header);
    std::string build_cookie_header(const Url& url, bool for_js = false,
                                    bool is_same_site = true, bool is_top_level_nav = true);
    bool save_cookies(const std::string& path) const;
    bool load_cookies(const std::string& path);
    void clear_cookies();
    size_t cookie_count() const;

    // Discovered HTTP/3 Alt-Svc endpoint lookup for an origin (falls back cleanly to HTTP/2 / HTTP/1.1).
    bool get_alt_svc_h3(const Url& url, AltSvcEndpoint& out) const;

private:
    struct ConnPool;
    struct PendingAsync {
        uint64_t id = 0;
        HttpRequest req;
        int max_redirects = 8;
    };
    struct CacheEntry {
        std::shared_ptr<const HttpResponse> response;
        int64_t stored_epoch = 0;
        int64_t expires_epoch = 0; // 0 = no explicit lifetime, >0 = unix epoch expiry, -1 = stale
        bool must_revalidate = false;
    };
    struct StoredCookie {
        std::string name;
        std::string value;
        std::string domain;
        std::string path = "/";
        int64_t expires_epoch = 0;
        CookieSameSite same_site = CookieSameSite::Lax;
        bool host_only = true;
        bool secure = false;
        bool http_only = false;
        bool persistent = false;
    };

    bool load_disk_cache(const std::string& key, CacheEntry& out) const;
    void save_disk_cache(const std::string& key, const CacheEntry& entry) const;
    void record_alt_svc(const Url& url, std::string_view alt_svc_hdr);

    HttpResponse fetch_uncached(const Url& url, int max_redirects, bool xhr,
                                std::string_view method = "GET",
                                const std::vector<std::pair<std::string, std::string>>* extra_headers = nullptr,
                                std::string_view req_body = {},
                                bool send_cookies = true,
                                bool is_same_site = true);
    HttpResponse follow_redirect(const Url& from_url, int status, std::string_view location,
                                 int redirects_left, bool xhr, std::string_view method,
                                 const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                 std::string_view req_body,
                                 bool send_cookies,
                                 bool is_same_site);
    HttpResponse fetch_file(const Url& url);
    HttpResponse fetch_data(const Url& url);
    HttpResponse fetch_about(const Url& url);
    HttpResponse fetch_http(const Url& url, int redirects_left, bool xhr,
                            std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>* extra_headers,
                            std::string_view req_body,
                            bool send_cookies,
                            bool is_same_site);

#ifndef BRWSR_KRNL
    void ensure_async_workers_locked();
    void async_worker_loop();
#endif

    std::string _user_agent = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) brwsr/0.1 Safari/537.36";
    std::string _cache_dir;
    std::unordered_map<std::string, CacheEntry> _cache;
    std::unordered_map<std::string, AltSvcEndpoint> _alt_svc_h3;
    std::vector<StoredCookie> _cookies;
    std::unique_ptr<ConnPool> _pool;

    std::deque<PendingAsync> _async_queue;
    std::vector<CompletedFetch> _async_done;
#ifndef BRWSR_KRNL
    mutable std::mutex _cache_mu;
    mutable std::mutex _cookie_mu;
    mutable std::mutex _async_mu;
    std::condition_variable _async_cv;
    std::vector<std::thread> _async_workers;
    bool _async_stop = false;
    std::atomic<uint64_t> _next_async_id{1};
    std::atomic<size_t> _async_inflight{0};
#else
    uint64_t _next_async_id = 1;
#endif
};

} // namespace brwsr
