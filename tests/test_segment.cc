// Text split into characters, words and lines, and what the cursor and a double click do with it
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/segment.h"

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_segment_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

void check(int line, const std::string& got, std::string_view want) {
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %.*s\n", got.c_str(), static_cast<int>(want.size()), want.data());
    record_test_result(got == want, __FILE__, line, "text split");
}

// `marked` has a | at each place; the text itself has none
std::string plain(std::string_view marked) {
    std::string text;
    for (const char c : marked)
        if (c != '|') text.push_back(c);
    return text;
}

std::string with_marks(const std::string& text, const std::vector<size_t>& places) {
    std::string out;
    size_t from = 0;
    for (const size_t p : places) out += text.substr(from, p - from) + "|", from = p;
    return out + text.substr(from);
}

// The complete test files of Unicode ran against this once; these are samples of each rule
void test_graphemes() {
    for (const std::string_view marked : {
             "a|b|c", "e\u0301|x", "\r\n|a|\n|\r", "👩‍👩‍👧‍👦|👍🏽|❤️|1️⃣", "🇩🇪|🇫🇷|🇺", "각|\u1112\u1161\u11AB|글", "क्षि|क|न्त्र", "นี่|กำ", "a|\u200B|b", "ä|ö|ß", "a\u0300\u0301|\u0600b",
         }) {
        const std::string text = plain(marked);
        std::vector<size_t> forward, backward;
        for (size_t p = next_grapheme(text, 0); p < text.size(); p = next_grapheme(text, p)) forward.push_back(p);
        for (size_t p = previous_grapheme(text, text.size()); p; p = previous_grapheme(text, p)) backward.insert(backward.begin(), p);
        check(__LINE__, with_marks(text, forward), marked);
        check(__LINE__, with_marks(text, backward), marked);
    }
    CHECK(next_grapheme("", 0) == 0 && previous_grapheme("", 0) == 0 && next_grapheme("a", 1) == 1);
    CHECK(cut_text("añ😀z", 3) == "añ" && cut_text("añ😀z", 6) == "añ" && cut_text("añ😀z", 7) == "añ😀" && cut_text("e\u0301", 2).empty() && cut_text("ab", 9) == "ab");
}

void test_words() {
    for (const std::string_view marked : {
             "The| |quick|,| |can't| |3.14| |e.g|.|", "Grüße| |an| |Ærø", "price| |$|5,000|!", "カタカナ|の|字", "Привет|,| |мир", "foo_bar1|-|baz", "🇩🇪|🇫🇷", "a|  |b", "ש\"ש| |x",
         }) {
        const std::string text = plain(marked);
        std::vector<size_t> places;
        for (size_t p = word_at(text, 0).to; p < text.size(); p = word_at(text, p).to) places.push_back(p);
        check(__LINE__, with_marks(text, places), marked.back() == '|' ? marked.substr(0, marked.size() - 1) : marked);
    }
    const WordSpan space = word_at("ab cd", 2), last = word_at("ab cd", 5), none = word_at("", 0);
    CHECK(space.from == 2 && space.to == 3 && !space.letters && last.from == 3 && last.letters && none.to == 0);
}

void test_lines() {
    for (const std::string_view marked : {
             "one |two-|three", "日|本|語、|「漢|字」|で|す。", "a\n|b\r\n|c", "x |(y) |z", "well-|known |fact", "非|常|に |ABC |語", "10,000.50 |€ |$5 |50%", "no\u00A0break", "한|국|어", "zero\u200B|width", "http://|a.b/|c?|d=e",
             "\"quoted\" |text", "🇩🇪|🇫🇷", "👩‍👧|👍🏽", "wait... |what?!", "soft\u00AD|hyphen", "ภาษาไทย", "a |—|b", "« Bonjour »",
         }) {
        const std::string text = plain(marked);
        std::vector<LineBreak> breaks;
        line_breaks(text, breaks);
        std::vector<size_t> places;
        for (const LineBreak& b : breaks) places.push_back(b.at);
        check(__LINE__, with_marks(text, places), marked);
    }
    std::vector<LineBreak> breaks;
    line_breaks("a b\nc", breaks);
    CHECK(breaks.size() == 2 && !breaks[0].must && breaks[1].must);
}

// Keys in a text field, where the cursor steps over what looks like one character
void test_editing() {
    Browser b(800, 600, true);
    b.load_html("<input id=i value='e\u0301👩‍👩‍👧x🇩🇪'>", Url::parse("http://127.0.0.1:1/page"));
    std::string value;
    b.js_engine().eval("i.focus(); 0", &value);
    const auto key = [&](KeyCode code) {
        InputEvent ev{};
        ev.type = EventType::KeyDown;
        ev.key = code;
        b.handle_event(ev);
        b.js_engine().eval("i.value", &value);
        return value;
    };
    key(KeyCode::End);
    check(__LINE__, key(KeyCode::Backspace), "e\u0301👩‍👩‍👧x");
    key(KeyCode::Left);
    check(__LINE__, key(KeyCode::Backspace), "e\u0301x");
    key(KeyCode::Left);
    check(__LINE__, key(KeyCode::Delete), "x");
}

} // namespace

void run_segment_tests() {
    test_graphemes();
    test_words();
    test_lines();
    test_editing();
}
