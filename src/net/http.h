// HTTP/1.1, file://, data:, and about: resource loader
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
    HttpResponse fetch(const Url& url, int max_redirects = 8);
    HttpResponse fetch(std::string_view url_str, int max_redirects = 8);

private:
    HttpResponse fetch_file(const Url& url);
    HttpResponse fetch_data(const Url& url);
    HttpResponse fetch_about(const Url& url);
    HttpResponse fetch_http(const Url& url, int redirects_left);
};

} // namespace brwsr
