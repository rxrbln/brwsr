// Embedded rivr ES6+ SSA JIT JavaScript engine with live DOM bindings
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

struct JsHttpRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

struct JsHttpResponse {
    int status = 200;
    std::string status_text = "OK";
    std::string final_url;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

class JsEngine {
public:
    using ModuleFetcher = std::function<bool(std::string_view url, std::string& out_code)>;
    using HttpFetcher = std::function<bool(const JsHttpRequest& req, JsHttpResponse& out_res)>;

    JsEngine();
    ~JsEngine();

    JsEngine(const JsEngine&) = delete;
    JsEngine& operator=(const JsEngine&) = delete;

    void set_module_fetcher(ModuleFetcher fn);
    void set_http_fetcher(HttpFetcher fn);
    void attach(Document* doc, const std::string& url, int viewport_w, int viewport_h,
                float dpr = 1.0f, bool coarse_pointer = false);
    void sync_visual_viewport(float offset_x, float offset_y, float page_x, float page_y,
                              float width, float height, float scale);
    bool eval(std::string_view code, std::string* out_result = nullptr, std::string* out_error = nullptr);
    bool eval_module(std::string_view code, std::string_view module_url,
                     std::string* out_result = nullptr, std::string* out_error = nullptr);
    void set_current_script(Node* script_node);
    bool dispatch_event(Node* target, std::string_view event_type);
    bool dispatch_touch_event(Node* target, std::string_view event_type, float client_x, float client_y, int64_t touch_id);
    bool dispatch_window_event(std::string_view event_type);
    void tick_timers(double advance_ms = 0.0);
    bool available() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
