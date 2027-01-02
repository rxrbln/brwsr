// Scripts whose answers are known: tests/answers/<name>.js collects lines in `out` up to "end", <name>.txt has them as
// Chromium gives them, or as the standard wants them where Chromium departs from it
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "js/js_engine.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>

void record_test_result(bool condition, const char* file, int line, const char* expr);

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

namespace {

std::string read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

std::string eval(brwsr::Browser& browser, const std::string& code) {
    std::string res, err;
    return browser.js_engine().eval(code, &res, &err) ? res : "error: " + err;
}

std::string_view take_line(std::string_view& text) {
    const size_t end = std::min(text.find('\n'), text.size());
    const std::string_view line = text.substr(0, end);
    text.remove_prefix(std::min(end + 1, text.size()));
    return line;
}

void compare(const std::filesystem::path& script) {
    const std::string code = read(script), answers = read(std::filesystem::path(script).replace_extension(".txt"));
    CHECK(!code.empty());
    CHECK(!answers.empty());
    brwsr::Browser browser(800, 600, true);
    browser.load_html("<!doctype html><body></body>", brwsr::Url::parse("http://127.0.0.1:1/page"));
    const std::string started = eval(browser, code);
    if (started.starts_with("error: ")) std::printf("  %s: %s\n", script.c_str(), started.c_str());
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (eval(browser, "/^(?:end$|broken)/.test(out[out.length - 1])") != "true" && std::chrono::steady_clock::now() < end) {
        browser.tick_frame(true, 0.016f);
        browser.update(); // animations start with the style
    }
    const std::string all = eval(browser, "out.join('\\n')");
    std::string_view got = all, want = answers;
    while (!got.empty() || !want.empty()) {
        const std::string_view a = take_line(got), b = take_line(want);
        CHECK(a == b);
        if (a != b) std::printf("  %s: %.*s\n  instead of %.*s\n", script.stem().c_str(), static_cast<int>(a.size()), a.data(), static_cast<int>(b.size()), b.data());
    }
}

} // namespace

void run_answer_tests() {
    std::set<std::filesystem::path> scripts;
    std::error_code error;
    for (const auto& file : std::filesystem::directory_iterator(std::filesystem::path(__FILE__).parent_path() / "answers", error))
        if (file.path().extension() == ".js") scripts.insert(file.path());
    CHECK(!error);
    CHECK(!scripts.empty());
    for (const auto& script : scripts) compare(script);
}
