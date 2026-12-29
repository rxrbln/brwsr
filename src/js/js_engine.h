// Embedded rivr ES6+ SSA JIT JavaScript engine with live DOM bindings
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace brwsr {

class JsEngine {
public:
    using ModuleFetcher = std::function<bool(std::string_view url, std::string& out_code)>;

    JsEngine();
    ~JsEngine();

    JsEngine(const JsEngine&) = delete;
    JsEngine& operator=(const JsEngine&) = delete;

    void set_module_fetcher(ModuleFetcher fn);
    void attach(Document* doc, const std::string& url, int viewport_w, int viewport_h);
    bool eval(std::string_view code, std::string* out_result = nullptr, std::string* out_error = nullptr);
    bool eval_module(std::string_view code, std::string_view module_url,
                     std::string* out_result = nullptr, std::string* out_error = nullptr);
    bool dispatch_event(Node* target, std::string_view event_type);
    void tick_timers();
    bool available() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
