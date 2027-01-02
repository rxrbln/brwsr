// HTTP/1.1, HTTP/2 multiplexed, HTTP/3/QUIC, streaming downloads, LRU cache, RFC 6265bis cookies & CORS
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"
#include "net/cookie.h"
#include "net/quic.h"
#include "net/resource_log.h"
#include "net/security.h"
#include "net/tls.h"
#include "core/defaults.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <climits>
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
#include "net/request_pool.h"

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

// RFC 9218 Extensible Prioritization hint for HTTP/2 & HTTP/3 requests.
enum class HttpPriority : uint8_t {
    Urgent = 0, // HTML documents, critical CSS -> u=0
    High   = 1, // Scripts, fonts               -> u=1
    Normal = 3, // Default / auto-inferred      -> auto or u=3
    Low    = 4, // Images (incremental)         -> u=4, i
    Idle   = 6, // Prefetch / speculative       -> u=6, i
};

using HttpHeaderList = std::vector<std::pair<std::string, std::string>>;

// Fetch Standard request concepts (RequestMode and RequestDestination are in security.h).
enum class CredentialsMode : uint8_t { Omit, SameOrigin, Include };
enum class RedirectMode : uint8_t { Follow, Error, Manual };
enum class ResponseType : uint8_t { Basic, Cors, Opaque, OpaqueRedirect };

// Origin of `file:` documents: opaque on the wire, but they may load other local files.
inline constexpr const char* kFileOrigin = "file://";

// Who asks for a resource and how. The defaults describe a request of the browser UI itself (address
// bar, reload, history); everything a document causes must carry that document's origin.
// The policy of the page that the target of a redirect has to meet; the page checks the first URL itself
struct RedirectCsp {
    std::shared_ptr<const CspPolicy> policy;
    std::string directive, page_origin, nonce;
    bool parser_inserted = true;
    bool allows(const Url& url) const {
        return !policy || policy->allows(directive, url.str(), page_origin, nonce, parser_inserted, true);
    }
};

struct RequestPolicy {
    std::string origin;           // "" = browser UI, "null" = opaque, kFileOrigin, else scheme://host[:port]
    std::string site_for_cookies; // origin that SameSite is judged against; "" = browser UI, "null" = none
    std::string embedder;         // origin of the page around a frame: its network limits hold for the frame, too
    std::string referrer;         // full URL of the document; trimmed to what each hop may see
    ReferrerPolicy referrer_policy = ReferrerPolicy::StrictOriginWhenCrossOrigin;
    RequestMode mode = RequestMode::Navigate;
    CredentialsMode credentials = CredentialsMode::Include;
    RedirectMode redirect = RedirectMode::Follow;
    RequestDestination destination = RequestDestination::Document;
    RedirectCsp csp;
    bool no_preflight = false; // its headers are not of a script (EventSource)
};

inline constexpr int kIdleLimitMs = 10000; // a server that sends nothing for so long ends the request
inline constexpr int kNoIdleLimit = INT_MAX;

struct HttpRequest {
    Url url;
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool xhr = false;
    HttpPriority priority = HttpPriority::Normal;
    RequestPolicy policy;
    ResourceReport report; // without a log nobody is told
    int idle_limit_ms = kIdleLimitMs;
};

struct HttpResponse {
    int status = 0;
    Url final_url;
    std::unordered_map<std::string, std::string> headers; // repeated fields combined; no Set-Cookie
    std::vector<std::string> set_cookies;
    std::vector<uint8_t> body;
    std::string content_type;
    std::string error;
    bool tls_failed = false;                 // with an error: the server is there, but its certificate or TLS is not right
    std::string referrer;                    // what its server was told, for navigations
    ResponseType type = ResponseType::Basic; // set by fetch_for_page()
    bool redirected = false;                 // set by fetch_for_page()
    bool streamed = false;                   // the body went to a HttpBodySink
    uint64_t streamed_size = 0;
    bool tells_idle = false;                 // of a head: on_idle() comes before its transport waits for more
    std::shared_ptr<const FetchSteps> steps; // of the exchange that brought it
    std::shared_ptr<const ResourceTiming> timing; // with a HttpBodySink: to be reported when the page has read the body

    bool ok() const { return status >= 200 && status < 300 && error.empty(); }
    std::string body_text() const {
        return std::string(reinterpret_cast<const char*>(body.data()), body.size());
    }
};

// Takes an answer while it arrives, on the thread of the request; false from either ends it
struct HttpBodySink {
    std::function<bool(HttpResponse&& head)> on_head;
    std::function<bool(const uint8_t* data, size_t len)> on_data; // decoded; while it waits the server has to wait as well
    std::function<void()> on_idle = nullptr;                      // see HttpResponse::tells_idle
};

size_t max_buffered_body_bytes(); // the most of a body that is kept in memory at once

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
    ResponseType type = ResponseType::Basic;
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
    ResponseType type = ResponseType::Basic; // by all addresses on the way; a shared answer does not know
    AsyncCancelGroup group = AsyncCancelGroup::Navigation;

    const HttpResponse& effective_response() const {
        return shared_response ? *shared_response : response;
    }
};

class HttpClient;

// Requests that belong together, as those of a page: who ends them, and the answers that nobody took yet
class HttpGroup {
public:
    HttpGroup();
    HttpGroup(const HttpGroup&) = delete;
    HttpGroup& operator=(const HttpGroup&) = delete;

    void set_cancel_token(CancelToken token); // for all calls that bring none of their own
    CancelToken effective_cancel(const CancelToken& per_call) const;
    void set_complete_callback(std::function<void()> cb); // on the thread of the request
    void set_behind(bool behind) { _behind.store(behind, std::memory_order_relaxed); } // the next ones let others go first, but not for ever
    size_t poll_completed(std::vector<CompletedFetch>& out);
    bool has_pending() const;
    bool has_completed() const; // poll_completed() has something

private:
    friend class HttpClient;
    std::atomic<uint64_t>& cancel_gen(AsyncCancelGroup group) { return group == AsyncCancelGroup::Download ? _download_gen : _navigation_gen; }
    std::function<void()> deliver(CompletedFetch* answer); // what is to be called then

    const uint64_t _id;
    std::vector<CompletedFetch> _done;
    std::function<void()> _on_complete;
    CancelToken _cancel;
    std::atomic<uint64_t> _navigation_gen{0}, _download_gen{0};
    std::atomic<size_t> _under_way{0};
    std::atomic<bool> _behind{false};
#ifndef BRWSR_KRNL
    mutable std::mutex _mu;
#endif
};
using HttpGroupRef = std::shared_ptr<HttpGroup>;

// Each request in the background belongs to a group, without one to that of the client itself
class HttpClient {
public:
    HttpClient();
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    // For calls that bring no CancelToken of their own
    void set_cancel_token(CancelToken token) { _own->set_cancel_token(token); }
    void clear_cancel_token() { _own->set_cancel_token({}); }

    HttpResponse fetch(const Url& url, int max_redirects = 8, bool xhr = false, CancelToken cancel = {});
    HttpResponse fetch(std::string_view url_str, int max_redirects = 8, CancelToken cancel = {});
    std::shared_ptr<const HttpResponse> fetch_shared(const Url& url, int max_redirects = 8,
                                                     bool xhr = false, CancelToken cancel = {});
    // Applies req.policy on every hop: CORS checks and preflight, SameSite, redirect mode. Bodiless GET is cached.
    std::shared_ptr<const HttpResponse> fetch_shared(const HttpRequest& req, int max_redirects = 8,
                                                     CancelToken cancel = {},
                                                     ResponseType* type = nullptr);
    // For fetch() and XMLHttpRequest of scripts: also refuses forbidden methods and headers, and returns only
    // what the script may see. A non-empty `error` is a network error. Safe to call from any thread.
    // The sink gets an answer from the network in parts, then `streamed` is set; one that is there as a whole is returned.
    HttpResponse fetch_for_page(const HttpRequest& req, int max_redirects = 20, CancelToken cancel = {}, const HttpBodySink* sink = nullptr);
    bool has_h2_session(const Url& url) const; // requests to this server share a connection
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

    // The same for requests with a policy; results are in request order, null if not finished in time.
    std::vector<std::shared_ptr<const HttpResponse>> fetch_batch_shared(const std::vector<HttpRequest>& reqs,
                                                                        int max_concurrent = 6,
                                                                        CancelToken cancel = {},
                                                                        int max_total_ms = 8000);

    // Non-blocking background fetch queue (thread-pool on Linux, immediate fallback on krnl).
    uint64_t enqueue_async(const HttpRequest& req, int max_redirects = 8,
                           AsyncCancelGroup group = AsyncCancelGroup::Navigation,
                           bool shared_only = false, HttpGroupRef of = nullptr);
    uint64_t fetch_async(const HttpRequest& req, int max_redirects = 8,
                         AsyncCancelGroup group = AsyncCancelGroup::Navigation) {
        return enqueue_async(req, max_redirects, group, false);
    }
    uint64_t fetch_async(const Url& url, int max_redirects = 8, bool xhr = false,
                         AsyncCancelGroup group = AsyncCancelGroup::Navigation);
    uint64_t fetch_async_shared(const Url& url, int max_redirects = 8, bool xhr = false,
                                AsyncCancelGroup group = AsyncCancelGroup::Navigation);
    uint64_t fetch_async_shared(const HttpRequest& req, int max_redirects = 8,
                                AsyncCancelGroup group = AsyncCancelGroup::Navigation) {
        return enqueue_async(req, max_redirects, group, true);
    }
    uint64_t fetch_download_async(const Url& url, int max_redirects = 8);
    size_t poll_completed(std::vector<CompletedFetch>& out) { return _own->poll_completed(out); }
    bool has_pending_async() const { return _own->has_pending(); }
    bool has_completed() const { return _own->has_completed(); }
    void cancel_pending_async() { cancel_pending(*_own, AsyncCancelGroup::Navigation); }
    void cancel_pending_downloads() { cancel_pending(*_own, AsyncCancelGroup::Download); }
    void cancel_pending(HttpGroup& of, AsyncCancelGroup group); // also what nobody took yet

    // Speculative resource hints & zero-latency async completion wakeup callback.
    void prefetch_dns(const std::string& host);
    void preconnect(const std::string& url, HttpGroupRef of = nullptr);
    std::shared_ptr<const std::atomic<bool>> prefetch(HttpRequest req, HttpGroupRef of = nullptr); // true once the answer is there or will not come
    void set_async_complete_callback(std::function<void()> cb) { _own->set_complete_callback(std::move(cb)); }

    // For tests: called between the look at an idle HTTP/1 connection and its use; set before the first request
    void set_reuse_hook(std::function<void()> hook) { _on_reuse = std::move(hook); }

    // Persistent disk HTTP cache configuration (SHA-256 hashed filenames, conditional revalidation).
    static std::string default_cache_dir();
    void set_cache_dir(std::string dir);
    const std::string& cache_dir() const { return _cache_dir; }
    void flush_disk_cache();
    void clear_cache();

    // Explicit opt-in for experimental UDP HTTP/3 (QUIC) probe on Alt-Svc origins (default false).
    void set_h3_probe_enabled(bool enabled);
    bool h3_probe_enabled() const;

    // Gets the answer to a hop while it arrives
    struct PartsTaker {
        enum class Take : uint8_t { Whole, Parts, Stop }; // Whole: the body comes with the response
        std::function<Take(HttpResponse& head)> on_head;  // Stop: head.error tells why
        HttpChunkCallback on_data;
        std::function<void()> on_idle;
    };

    // One wire exchange of a request: what is sent for one URL of its redirect chain.
    struct Hop {
        Url url;
        std::string method = "GET";
        HttpHeaderList headers; // besides the managed ones, Origin included
        std::string_view body;
        bool xhr = false;
        bool stream = false;    // identity coding, so byte offsets and Range match
        bool credentials = true;
        bool same_site = true;
        RequestMode mode = RequestMode::Navigate;
        RequestDestination destination = RequestDestination::Document;
        const char* fetch_site = "none"; // Sec-Fetch-Site
        HttpPriority priority = HttpPriority::Normal;
        uint64_t prefetch = 0; // the HttpGroup, if its response is for the next request like it
        int idle_limit_ms = kIdleLimitMs;
        const PartsTaker* parts = nullptr;
    };
    // Request headers as sent over HTTP/1, and their HTTP/2 form.
    HttpHeaderList build_request_headers(const Hop& hop);
    static HttpHeaderList to_h2_headers(HttpHeaderList headers, const Hop& hop);

    void set_user_agent(std::string ua);
    std::string user_agent() const;

    // RFC 6265bis Cookie Jar with domain-suffix index, __Secure-/__Host-, SameSite, and debounced persistence.
    // cross_site: the response belongs to a cross-site subresource, which may only set SameSite=None cookies.
    void store_set_cookie(const Url& url, std::string_view set_cookie_header, bool cross_site = false);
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
    std::vector<ScriptCookie> cookies_for_js(const Url& url) const;
    // Another number as soon as a cookie was stored or deleted
    uint64_t cookie_changes() const { return _cookie_changes.load(std::memory_order_acquire); }

    // RFC 6797 HSTS store: automatic http:// -> https:// upgrade with includeSubDomains & expiry.
    bool record_hsts(const Url& url, std::string_view header);
    bool hsts_should_upgrade(std::string_view host) const;
    bool hsts_upgrade_url(Url& url) const;
    void clear_hsts();
    size_t hsts_count() const;
    std::string serialize_hsts() const;
    size_t deserialize_hsts(std::string_view data);
    bool save_hsts(const std::string& path) const;
    bool load_hsts(const std::string& path);

    // Discovered HTTP/3 Alt-Svc endpoint lookup for an origin (enforces max_age expiry).
    bool get_alt_svc_h3(const Url& url, AltSvcEndpoint& out) const;

private:
    struct ConnPool;
    struct FetchState;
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
        Hop hop; // Revalidate only
        std::shared_ptr<std::atomic<bool>> done; // Prefetch only
        HttpGroupRef of;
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
        bool joined = false;     // by a request that gets the response; under _inflight_mu
        uint64_t prefetched = 0; // by this HttpGroup: stays for one request (HTML "consume a preloaded resource"); under _inflight_mu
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
        uint64_t created = 0;             // _cookie_clock value, kept when it gets another value
        mutable uint64_t last_access = 0; // of the last store or send
    };

    CancelToken effective_cancel(const CancelToken& per_call) const { return _own->effective_cancel(per_call); }
    void store_set_cookie_impl(const Url& url, std::string_view set_cookie_header, bool from_js, bool cross_site);
    void cookies_changed_locked();
    std::vector<const StoredCookie*> cookies_for_locked(const Url& url, bool for_js) const;
    size_t adjust_cookie_count_locked(const std::string& domain, ptrdiff_t delta);
    void evict_cookies_locked(const std::string& site, size_t keep);
    void enforce_cookie_limits_locked(const std::string& domain, size_t site_count);
    void cache_put_locked(const std::string& key, CacheEntry entry);
    HttpHeaderList capture_vary_headers(const Hop& hop, const HttpResponse& resp);
    bool cache_entry_matches_vary(const Hop& hop, const CacheEntry& entry);
    std::string hop_cache_key(const Hop& hop, bool xhr);
    enum class CacheHit : uint8_t { Miss, Fresh, Revalidate };
    CacheHit lookup_cache(const Hop& hop, std::string& cache_dir, CacheEntry& out);
    bool load_disk_cache(const std::string& cache_dir, const std::string& key, CacheEntry& out) const;
    void save_disk_cache(const std::string& cache_dir, const std::string& key, const CacheEntry& entry);
    void cache_store_response(const Hop& hop, const std::string& key,
                              const std::string& cdir, std::shared_ptr<const HttpResponse> resp);
    void record_alt_svc(const Url& url, std::string_view alt_svc_hdr);

    std::shared_ptr<const HttpResponse> run_request(FetchState& st, const CancelToken& cancel);
    bool preflight(const FetchState& st, const CancelToken& cancel);
    std::shared_ptr<const HttpResponse> fetch_hop_shared(const Hop& hop, const CancelToken& cancel, bool reload, bool* reused, CacheUse* cache);
    HttpResponse exchange(const Hop& hop, const CancelToken& cancel);
    bool absorb_response_headers(const Hop& hop, const HttpHeaderList& fields,
                                 std::unordered_map<std::string, std::string>& headers,
                                 std::vector<std::string>* set_cookies);
    HttpResponse response_head(const Hop& hop, int status, const HttpHeaderList& fields);
    HttpResponse finish_response(const Hop& hop, int status, const HttpHeaderList& fields,
                                 std::vector<uint8_t> body, std::string error);
    HttpResponse finish_h2_response(const Hop& hop, H2ExchangeResult& x);
    HttpResponse fetch_file(const Url& url);
    HttpResponse fetch_data(const Url& url);
    HttpResponse fetch_about(const Url& url);
    HttpResponse fetch_http(const Hop& hop, const CancelToken& cancel);
    // Sets `location` instead of calling back when the response is a redirect to follow.
    HttpStreamResult fetch_stream_http(const FetchState& st, const HttpHeadersCallback& on_headers,
                                       const HttpChunkCallback& on_chunk, const CancelToken& cancel,
                                       int idle_timeout_ms, std::string& location);

#ifndef BRWSR_KRNL
    void ensure_disk_index_locked(const std::string& cache_dir) const;
    void trigger_swr_revalidate(const Hop& hop, const std::string& key);
    void do_preconnect(const Url& url, const CancelToken& cancel);
    void run_async(PendingAsync& job);
    void disk_writer_loop();
#endif

    std::string _user_agent = kUserAgentDesktop;
    std::string _cache_dir;
    std::list<std::string> _cache_lru;
    std::unordered_map<std::string, CacheEntry> _cache;
    size_t _cache_bytes = 0;
    mutable std::unordered_map<std::string, AltSvcEndpoint> _alt_svc_h3;
    std::unordered_map<std::string, std::vector<StoredCookie>> _cookies_by_domain;
    std::unordered_map<std::string, size_t> _cookies_per_site;
    size_t   _cookie_total = 0;
    uint64_t _cookie_clock = 0;
    std::atomic<uint64_t> _cookie_changes{0};
    std::string _cookies_path;
    mutable bool _cookies_dirty = false;
    mutable int64_t _last_cookie_flush_ms = 0;
    CorsPreflightCache _cors_preflight_cache;
    HstsStore _hsts;
    std::unique_ptr<ConnPool> _pool;
    std::function<void()> _on_reuse;

    const HttpGroupRef _own = std::make_shared<HttpGroup>();
#ifndef BRWSR_KRNL
    mutable std::mutex _cache_mu;
    mutable std::mutex _cookie_mu;
    mutable std::mutex _cors_mu;
    mutable std::mutex _hsts_mu;
    mutable std::mutex _ua_mu;
    mutable std::mutex _inflight_mu;
    std::unordered_map<std::string, std::shared_ptr<InflightFetch>> _inflight_fetches;
    std::mutex _swr_mu;
    std::unordered_set<std::string> _swr_inflight;
    std::atomic<uint64_t> _stop_gen{0}; // raised at the end
    std::atomic<uint64_t> _next_async_id{1};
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
    RequestPool<PendingAsync> _async_pool{[this](PendingAsync& job) { run_async(job); }, [this](const Url& url) { return has_h2_session(url); }};
#else
    uint64_t _next_async_id = 1;
    bool _enable_h3_probe = false;
#endif
};

// The client as a page sees it: its cache, cookies and connections are those of all, the requests its own
class PageHttp {
public:
    explicit PageHttp(HttpClient& all) : _all(all) {}
    ~PageHttp() { cancel_pending_async(); }
    PageHttp(const PageHttp&) = delete;
    PageHttp& operator=(const PageHttp&) = delete;

    HttpClient& all() { return _all; }
    HttpGroup& group() { return *_group; }

    std::shared_ptr<const HttpResponse> fetch_shared(const HttpRequest& req, int max_redirects = 8, CancelToken cancel = {}, ResponseType* type = nullptr) { return _all.fetch_shared(req, max_redirects, token(cancel), type); }
    std::shared_ptr<const HttpResponse> fetch_shared(const Url& url, int max_redirects = 8, bool xhr = false, CancelToken cancel = {}) { return _all.fetch_shared(url, max_redirects, xhr, token(cancel)); }
    HttpResponse fetch_for_page(const HttpRequest& req, int max_redirects = 20, CancelToken cancel = {}, const HttpBodySink* sink = nullptr) { return _all.fetch_for_page(req, max_redirects, token(cancel), sink); }
    HttpResponse send(const HttpRequest& req, int max_redirects = 8, CancelToken cancel = {}) { return _all.send(req, max_redirects, token(cancel)); }
    std::vector<std::shared_ptr<const HttpResponse>> fetch_batch_shared(const std::vector<HttpRequest>& reqs, int max_concurrent = 6, CancelToken cancel = {}, int max_total_ms = 8000) {
        return _all.fetch_batch_shared(reqs, max_concurrent, token(cancel), max_total_ms);
    }
    HttpStreamResult fetch_stream(const HttpRequest& req, const HttpHeadersCallback& on_headers, const HttpChunkCallback& on_chunk,
                                  int max_redirects = 8, CancelToken cancel = {}, int idle_timeout_ms = 10000) {
        return _all.fetch_stream(req, on_headers, on_chunk, max_redirects, token(cancel), idle_timeout_ms);
    }
    uint64_t fetch_async_shared(const HttpRequest& req, int max_redirects = 8, AsyncCancelGroup group = AsyncCancelGroup::Navigation) { return _all.enqueue_async(req, max_redirects, group, true, _group); }
    void preconnect(const std::string& url) { _all.preconnect(url, _group); }
    std::shared_ptr<const std::atomic<bool>> prefetch(HttpRequest req) { return _all.prefetch(std::move(req), _group); }
    size_t poll_completed(std::vector<CompletedFetch>& out) { return _group->poll_completed(out); }
    bool has_pending_async() const { return _group->has_pending(); }
    bool has_completed() const { return _group->has_completed(); }
    void cancel_pending_async() { _all.cancel_pending(*_group, AsyncCancelGroup::Navigation); }

private:
    CancelToken token(const CancelToken& per_call) const { return _group->effective_cancel(per_call); }

    HttpClient& _all;
    const HttpGroupRef _group = std::make_shared<HttpGroup>();
};

} // namespace brwsr
