// HTTP/1.1, file://, data:, and about: resource loader with cache, timeouts & parallel fetch
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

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

class HttpClient {
public:
    HttpResponse fetch(const Url& url, int max_redirects = 8, bool xhr = false);
    HttpResponse fetch(std::string_view url_str, int max_redirects = 8);
    HttpResponse send(const HttpRequest& req, int max_redirects = 8);

    // Parallel batch fetch for subresources (deduplicated + cached).
    std::unordered_map<std::string, HttpResponse> fetch_batch(const std::vector<Url>& urls, int max_concurrency = 8, bool xhr = false);

    void set_user_agent(std::string ua) { _user_agent = std::move(ua); }
    const std::string& user_agent() const { return _user_agent; }
    void clear_cache() { _cache.clear(); }

private:
    HttpResponse fetch_uncached(const Url& url, int max_redirects, bool xhr,
                                std::string_view method = "GET",
                                const std::vector<std::pair<std::string, std::string>>* extra_headers = nullptr,
                                std::string_view req_body = {});
    HttpResponse fetch_file(const Url& url);
    HttpResponse fetch_data(const Url& url);
    HttpResponse fetch_about(const Url& url);
    HttpResponse fetch_http(const Url& url, int redirects_left, bool xhr,
                            std::string_view method,
                            const std::vector<std::pair<std::string, std::string>>* extra_headers,
                            std::string_view req_body);

    std::string _user_agent = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) brwsr/0.1 Safari/537.36";
    std::unordered_map<std::string, HttpResponse> _cache;
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> _cookies; // host -> (name -> value)
    std::mutex _cookie_mu;
};

} // namespace brwsr
