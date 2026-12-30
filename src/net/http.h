// HTTP/1.1, file://, data:, and about: resource loader with cache, timeouts & parallel fetch
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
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

    // Parallel batch fetch for subresources (deduplicated + cached).
    std::unordered_map<std::string, HttpResponse> fetch_batch(const std::vector<Url>& urls, int max_concurrency = 8, bool xhr = false);

    // Non-blocking background fetch queue (thread-pool on Linux, immediate fallback on krnl).
    uint64_t enqueue_async(const HttpRequest& req, int max_redirects = 8);
    uint64_t fetch_async(const HttpRequest& req, int max_redirects = 8) { return enqueue_async(req, max_redirects); }
    uint64_t fetch_async(const Url& url, int max_redirects = 8, bool xhr = false);
    size_t poll_completed(std::vector<CompletedFetch>& out);
    bool has_pending_async() const;
    void cancel_pending_async();

    void set_user_agent(std::string ua) { _user_agent = std::move(ua); }
    const std::string& user_agent() const { return _user_agent; }
    void store_set_cookie(const Url& url, std::string_view set_cookie_header);
    std::string build_cookie_header(const Url& url);
    void clear_cache();

private:
    struct ConnPool;
    struct PendingAsync {
        uint64_t id = 0;
        HttpRequest req;
        int max_redirects = 8;
    };
    struct StoredCookie {
        std::string name;
        std::string value;
        std::string domain;
        std::string path = "/";
        bool host_only = true;
        bool secure = false;
        bool http_only = false;
    };

    HttpResponse fetch_uncached(const Url& url, int max_redirects, bool xhr,
                                std::string_view method = "GET",
                                const std::vector<std::pair<std::string, std::string>>* extra_headers = nullptr,
                                std::string_view req_body = {});
    HttpResponse follow_redirect(const Url& from_url, int status, std::string_view location,
                                 int redirects_left, bool xhr, std::string_view method,
                                 const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                 std::string_view req_body);
    HttpResponse fetch_file(const Url& url);
    HttpResponse fetch_data(const Url& url);
    HttpResponse fetch_about(const Url& url);
    HttpResponse fetch_http(const Url& url, int redirects_left, bool xhr,
                            std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>* extra_headers,
                            std::string_view req_body);

#ifndef BRWSR_KRNL
    void ensure_async_workers_locked();
    void async_worker_loop();
#endif

    std::string _user_agent = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) brwsr/0.1 Safari/537.36";
    std::unordered_map<std::string, std::shared_ptr<const HttpResponse>> _cache;
    std::vector<StoredCookie> _cookies;
    std::unique_ptr<ConnPool> _pool;

    std::deque<PendingAsync> _async_queue;
    std::vector<CompletedFetch> _async_done;
#ifndef BRWSR_KRNL
    mutable std::mutex _cache_mu;
    std::mutex _cookie_mu;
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
