// HTTP/1.1, HTTP/2 multiplexed, HTTP/3/QUIC, streaming downloads, LRU cache, RFC 6265bis cookies & CORS
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "platform/user_agent.h"
#include "core/url.h"
#include "net/quic.h"
#include "net/security.h"
#include "net/tls.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifndef BRWSR_KRNL
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

namespace brwsr {

struct H2ExchangeResult;

// Parse RFC 7231 / RFC 6265 HTTP-date (IMF-fixdate, RFC 850, ANSI asctime) into Unix epoch seconds.
bool parse_http_date(std::string_view date_str, int64_t& out_epoch);

// Returns true if two valid URLs share the same scheme and registrable site (eTLD+1).
bool urls_same_site(const Url& a, const Url& b);

enum class CookieSameSite : uint8_t {
    Lax = 0,
    Strict = 1,
    None = 2,
};

// RFC 9218 Extensible Prioritization hint for HTTP/2 & HTTP/3 requests.
enum class HttpPriority : uint8_t {
    Urgent = 0, // HTML documents, critical CSS -> u=0
    High   = 1, // Scripts, fonts               -> u=1
    Normal = 3, // Default / auto-inferred      -> auto or u=3
    Low    = 4, // Images (incremental)         -> u=4, i
    Idle   = 6, // Prefetch / speculative       -> u=6, i
};

using HttpHeaderList = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
    Url url;
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool xhr = false;
    HttpPriority priority = HttpPriority::Normal;
};

struct HttpResponse {
    int status = 0;
    Url final_url;
    std::unordered_map<std::string, std::string> headers; // repeated fields combined; no Set-Cookie
    std::vector<std::string> set_cookies;
    std::vector<uint8_t> body;
    std::string content_type;
    std::string error;

    bool ok() const { return status >= 200 && status < 300 && error.empty(); }
    std::string body_text() const {
        return std::string(reinterpret_cast<const char*>(body.data()), body.size());
    }
};

struct HttpStreamHead {
    int status = 0;
    Url final_url;
    std::unordered_map<std::string, std::string> headers;
    std::string content_type;
    int64_t content_length = -1; // -1 if unknown / chunked
    bool accept_ranges = false;
};

// Return false from either callback to abort the stream cleanly.
using HttpHeadersCallback = std::function<bool(const HttpStreamHead&)>;
using HttpChunkCallback   = std::function<bool(const uint8_t* data, size_t len)>;

struct HttpStreamResult {
    int status = 0;
    Url final_url;
    std::unordered_map<std::string, std::string> headers;
    std::string content_type;
    int64_t content_length = -1;
    uint64_t bytes_received = 0;
    std::string error;
    bool aborted = false;

    bool ok() const { return status >= 200 && status < 300 && error.empty() && !aborted; }
};

enum class AsyncCancelGroup : uint8_t {
    Navigation = 0, // Page subresources / navigation fetches (cancelled by cancel_pending_async())
    Download   = 1, // Background downloads (NOT cancelled by cancel_pending_async())
};

struct CompletedFetch {
    uint64_t id = 0;
    HttpRequest request;
    HttpResponse response;
    std::shared_ptr<const HttpResponse> shared_response;
    AsyncCancelGroup group = AsyncCancelGroup::Navigation;

    const HttpResponse& effective_response() const {
        return shared_response ? *shared_response : response;
    }
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    // Optional client-level cancellation token (checked alongside any per-call CancelToken).
    void set_cancel_token(CancelToken token);
    void clear_cancel_token();

    HttpResponse fetch(const Url& url, int max_redirects = 8, bool xhr = false, CancelToken cancel = {});
    HttpResponse fetch(std::string_view url_str, int max_redirects = 8, CancelToken cancel = {});
    std::shared_ptr<const HttpResponse> fetch_shared(const Url& url, int max_redirects = 8,
                                                     bool xhr = false, CancelToken cancel = {});
    std::shared_ptr<const HttpResponse> fetch_shared(std::string_view url_str, int max_redirects = 8,
                                                     CancelToken cancel = {});
    HttpResponse send(const HttpRequest& req, int max_redirects = 8, CancelToken cancel = {});

    // Chunk-by-chunk streaming download (supports 64-bit Content-Length, Range:, chunked & HTTP/2).
    HttpStreamResult fetch_stream(const HttpRequest& req,
                                  const HttpHeadersCallback& on_headers,
                                  const HttpChunkCallback& on_chunk,
                                  int max_redirects = 8,
                                  CancelToken cancel = {},
                                  int idle_timeout_ms = 10000);
    HttpStreamResult fetch_stream(const Url& url,
                                  const HttpHeadersCallback& on_headers,
                                  const HttpChunkCallback& on_chunk,
                                  int max_redirects = 8,
                                  CancelToken cancel = {},
                                  int idle_timeout_ms = 10000);

    // Fetch Standard CORS request with automatic OPTIONS preflight + Access-Control-Max-Age caching.
    HttpResponse send_cors(const HttpRequest& req, std::string_view page_origin,
                           bool credentials = false, int max_redirects = 8,
                           CancelToken cancel = {});
    HttpResponse send_cors(const HttpRequest& req, std::string_view page_origin,
                           FetchMode mode, FetchCredentials credentials,
                           int max_redirects = 8, CancelToken cancel = {},
                           bool enforce_pna = true);

    // Parallel batch fetch for subresources (deduplicated + cached + persistent ThreadPool).
    std::unordered_map<std::string, HttpResponse> fetch_batch(const std::vector<Url>& urls,
                                                              int max_concurrency = 8,
                                                              bool xhr = false,
                                                              CancelToken cancel = {});
    // Zero-copy parallel batch fetch returning shared_ptr<const HttpResponse> directly.
    std::unordered_map<std::string, std::shared_ptr<const HttpResponse>> fetch_batch_shared(
        const std::vector<Url>& urls,
        int max_concurrent = 6,
        CancelToken cancel = {},
        int max_total_ms = 8000,
        bool xhr = false);

    // Non-blocking background fetch queue (thread-pool on Linux, immediate fallback on krnl).
    uint64_t enqueue_async(const HttpRequest& req, int max_redirects = 8,
                           AsyncCancelGroup group = AsyncCancelGroup::Navigation,
                           bool shared_only = false);
    uint64_t fetch_async(const HttpRequest& req, int max_redirects = 8,
                         AsyncCancelGroup group = AsyncCancelGroup::Navigation) {
        return enqueue_async(req, max_redirects, group, false);
    }
    uint64_t fetch_async(const Url& url, int max_redirects = 8, bool xhr = false,
                         AsyncCancelGroup group = AsyncCancelGroup::Navigation);
    uint64_t fetch_async_shared(const Url& url, int max_redirects = 8, bool xhr = false,
                                AsyncCancelGroup group = AsyncCancelGroup::Navigation);
    uint64_t fetch_download_async(const Url& url, int max_redirects = 8);
    size_t poll_completed(std::vector<CompletedFetch>& out);
    bool has_pending_async() const;
    void cancel_pending_async();
    void cancel_pending_downloads();

    // Speculative resource hints & zero-latency async completion wakeup callback.
    void prefetch_dns(const std::string& host);
    void preconnect(const std::string& url);
    void prefetch(const std::string& url);
    void set_async_complete_callback(std::function<void()> cb);

    // Persistent disk HTTP cache configuration (SHA-256 hashed filenames, conditional revalidation).
    static std::string default_cache_dir();
    void set_cache_dir(std::string dir);
    const std::string& cache_dir() const { return _cache_dir; }
    void flush_disk_cache();
    void clear_cache();

    // Explicit opt-in for experimental UDP HTTP/3 (QUIC) probe on Alt-Svc origins (default false).
    void set_h3_probe_enabled(bool enabled);
    bool h3_probe_enabled() const;

    // Request headers as sent over HTTP/1, and their HTTP/2 form.
    HttpHeaderList build_request_headers(const Url& url, std::string_view method, const HttpHeaderList* extra,
                                         size_t body_len, bool xhr, bool send_cookies, bool is_same_site, bool stream);
    static HttpHeaderList to_h2_headers(HttpHeaderList headers, const Url& url, std::string_view method,
                                        bool xhr, HttpPriority priority);

    void set_user_agent(std::string ua) { _user_agent = std::move(ua); }
    const std::string& user_agent() const { return _user_agent; }

    // RFC 6265bis Cookie Jar with domain-suffix index, __Secure-/__Host-, SameSite, and debounced persistence.
    void store_set_cookie(const Url& url, std::string_view set_cookie_header);
    void set_cookie_from_js(const Url& url, std::string_view set_cookie_str);
    std::string cookie_header_for_js(const Url& url) const;
    std::string build_cookie_header(const Url& url, bool for_js = false,
                                    bool is_same_site = true, bool is_top_level_nav = true);
    void set_cookies_path(std::string path);
    bool flush_cookies(bool force = false);
    bool save_cookies(const std::string& path) const;
    bool load_cookies(const std::string& path);
    void clear_cookies();
    size_t cookie_count() const;

    // Discovered HTTP/3 Alt-Svc endpoint lookup for an origin (enforces max_age expiry).
    bool get_alt_svc_h3(const Url& url, AltSvcEndpoint& out) const;

private:
    struct ConnPool;
    enum class AsyncJobKind : uint8_t {
        Normal     = 0,
        Prefetch   = 1,
        Preconnect = 2,
        Revalidate = 3,
    };
    struct PendingAsync {
        uint64_t id = 0;
        uint64_t cancel_gen = 0;
        HttpRequest req;
        int max_redirects = 8;
        AsyncCancelGroup group = AsyncCancelGroup::Navigation;
        bool shared_only = false;
        AsyncJobKind kind = AsyncJobKind::Normal;
        std::string cache_key;
    };
    struct CacheEntry {
        std::shared_ptr<const HttpResponse> response;
        int64_t stored_epoch = 0;
        int64_t expires_epoch = 0;   // >0 = unix epoch expiry, -1 = stale
        int64_t swr_until_epoch = 0; // >0 = serve stale & revalidate in background until epoch
        bool must_revalidate = false;
        bool no_cache = false;
        bool immutable = false;
        size_t approx_bytes = 0;
        std::vector<std::pair<std::string, std::string>> vary_headers;
        std::list<std::string>::iterator lru_it;
    };
#ifndef BRWSR_KRNL
    struct InflightFetch {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        bool cancelled = false;
        std::shared_ptr<const HttpResponse> response;
    };
    struct DiskWriteJob {
        std::string cache_dir;
        std::string key;
        std::shared_ptr<const HttpResponse> response;
        int64_t stored_epoch = 0;
        int64_t expires_epoch = 0;
        int64_t swr_until_epoch = 0;
        bool must_revalidate = false;
        bool no_cache = false;
        bool immutable = false;
    };
#endif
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
        uint64_t last_access = 0; // _cookie_clock value of the last store or send
    };

    CancelToken effective_cancel(const CancelToken& per_call) const;
    void store_set_cookie_impl(const Url& url, std::string_view set_cookie_header, bool from_js);
    size_t adjust_cookie_count_locked(const std::string& domain, ptrdiff_t delta);
    void evict_cookies_locked(const std::string& site, size_t keep);
    void enforce_cookie_limits_locked(const std::string& domain, size_t site_count);
    void cache_put_locked(const std::string& key, CacheEntry entry);
    std::vector<std::pair<std::string, std::string>> capture_vary_headers(const Url& url, bool xhr,
                                                                          const HttpResponse& resp);
    bool cache_entry_matches_vary(const Url& url, bool xhr, const CacheEntry& entry);
    bool load_disk_cache(const std::string& cache_dir, const std::string& key, CacheEntry& out) const;
    void save_disk_cache(const std::string& cache_dir, const std::string& key, const CacheEntry& entry);
    void cache_store_response(const Url& url, bool xhr, const std::string& key,
                              const std::string& cdir, std::shared_ptr<const HttpResponse> resp);
    void record_alt_svc(const Url& url, std::string_view alt_svc_hdr);

    HttpResponse fetch_uncached(const Url& url, int max_redirects, bool xhr,
                                std::string_view method = "GET",
                                const std::vector<std::pair<std::string, std::string>>* extra_headers = nullptr,
                                std::string_view req_body = {},
                                bool send_cookies = true,
                                bool is_same_site = true,
                                const CancelToken& cancel = {},
                                HttpPriority priority = HttpPriority::Normal);
    HttpResponse follow_redirect(const Url& from_url, int status, std::string_view location,
                                 int redirects_left, bool xhr, std::string_view method,
                                 const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                 std::string_view req_body,
                                 bool send_cookies,
                                 bool is_same_site,
                                 const CancelToken& cancel,
                                 HttpPriority priority = HttpPriority::Normal);
    bool absorb_response_headers(const Url& url, const HttpHeaderList& fields, bool store_cookies,
                                 std::unordered_map<std::string, std::string>& headers,
                                 std::vector<std::string>* set_cookies);
    HttpResponse finish_response(const Url& url, int status, const HttpHeaderList& fields,
                                 std::vector<uint8_t> body, bool store_cookies, std::string error);
    HttpResponse finish_h2_response(const Url& url, std::string_view method, H2ExchangeResult& x, bool store_cookies);
    HttpResponse fetch_file(const Url& url);
    HttpResponse fetch_data(const Url& url);
    HttpResponse fetch_about(const Url& url);
    HttpResponse fetch_http(const Url& url, int redirects_left, bool xhr,
                            std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>* extra_headers,
                            std::string_view req_body,
                            bool send_cookies,
                            bool is_same_site,
                            const CancelToken& cancel,
                            HttpPriority priority = HttpPriority::Normal);
    HttpStreamResult fetch_stream_http(const Url& url, int redirects_left, bool xhr,
                                       std::string_view method,
                                       const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                       std::string_view req_body,
                                       const HttpHeadersCallback& on_headers,
                                       const HttpChunkCallback& on_chunk,
                                       const CancelToken& cancel,
                                       int idle_timeout_ms);

#ifndef BRWSR_KRNL
    void ensure_disk_index_locked(const std::string& cache_dir) const;
    void trigger_swr_revalidate(const Url& url, bool xhr, const std::string& key);
    void do_preconnect(const Url& url, const CancelToken& cancel);
    void ensure_async_workers_locked();
    void async_worker_loop();
    void disk_writer_loop();
#endif

    std::string _user_agent = "Mozilla/5.0 (" BRWSR_DESKTOP_OS ") AppleWebKit/537.36 (KHTML, like Gecko) brwsr/0.1 Safari/537.36";
    std::string _cache_dir;
    std::list<std::string> _cache_lru;
    std::unordered_map<std::string, CacheEntry> _cache;
    size_t _cache_bytes = 0;
    mutable std::unordered_map<std::string, AltSvcEndpoint> _alt_svc_h3;
    std::unordered_map<std::string, std::vector<StoredCookie>> _cookies_by_domain;
    std::unordered_map<std::string, size_t> _cookies_per_site;
    size_t   _cookie_total = 0;
    uint64_t _cookie_clock = 0;
    std::string _cookies_path;
    mutable bool _cookies_dirty = false;
    mutable int64_t _last_cookie_flush_ms = 0;
    CorsPreflightCache _cors_preflight_cache;
    CancelToken _client_cancel;
    std::unique_ptr<ConnPool> _pool;

    std::deque<PendingAsync> _async_queue;
    std::vector<CompletedFetch> _async_done;
    std::function<void()> _async_complete_cb;
#ifndef BRWSR_KRNL
    mutable std::mutex _cache_mu;
    mutable std::mutex _cookie_mu;
    mutable std::mutex _cors_mu;
    mutable std::mutex _cancel_mu;
    mutable std::mutex _async_mu;
    mutable std::mutex _inflight_mu;
    std::unordered_map<std::string, std::shared_ptr<InflightFetch>> _inflight_fetches;
    std::mutex _swr_mu;
    std::unordered_set<std::string> _swr_inflight;
    std::condition_variable _async_cv;
    std::vector<std::thread> _async_workers;
    bool _async_stop = false;
    std::atomic<uint64_t> _next_async_id{1};
    std::atomic<uint64_t> _async_cancel_gen{0};
    std::atomic<uint64_t> _download_cancel_gen{0};
    std::atomic<size_t> _async_inflight{0};
    std::atomic<bool> _enable_h3_probe{false};
    mutable std::mutex _disk_index_mu;
    mutable std::unordered_set<std::string> _disk_cache_keys;
    mutable std::string _disk_index_dir;
    mutable bool _disk_index_loaded = false;
    std::mutex _disk_mu;
    std::condition_variable _disk_cv;
    std::deque<DiskWriteJob> _disk_queue;
    size_t _disk_queued_bytes = 0;
    std::thread _disk_writer;
    bool _disk_stop = false;
    bool _disk_writing = false;
    mutable std::atomic<uint64_t> _disk_written_since_prune{0};
#else
    uint64_t _next_async_id = 1;
    bool _enable_h3_probe = false;
#endif
};

} // namespace brwsr
