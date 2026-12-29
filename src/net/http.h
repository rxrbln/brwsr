// HTTP/1.1, file://, data:, and about: resource loader with cache, timeouts & parallel fetch
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace brwsr {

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

    // Parallel batch fetch for subresources (deduplicated + cached).
    std::unordered_map<std::string, HttpResponse> fetch_batch(const std::vector<Url>& urls, int max_concurrency = 8, bool xhr = false);

    void clear_cache() { _cache.clear(); }

private:
    HttpResponse fetch_uncached(const Url& url, int max_redirects, bool xhr);
    HttpResponse fetch_file(const Url& url);
    HttpResponse fetch_data(const Url& url);
    HttpResponse fetch_about(const Url& url);
    HttpResponse fetch_http(const Url& url, int redirects_left, bool xhr);

    std::unordered_map<std::string, HttpResponse> _cache;
    std::unordered_map<std::string, std::string>  _cookies; // host -> "k=v; k2=v2"
};

} // namespace brwsr
