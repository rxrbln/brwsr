// Text split into characters and words, and what the cursor and a double click do with it
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/text.h"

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

// krnl's tests/unicode.cc has the complete test files of Unicode; these are samples of each rule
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
    const utf8::Word space = word_at("ab cd", 2), last = word_at("ab cd", 5), none = word_at("", 0);
    CHECK(space.from == 2 && space.to == 3 && !space.letters && last.from == 3 && last.letters && none.to == 0);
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

void test_case() {
    check(__LINE__, utf8::to_upper("straße ﬁn ŉ привет ǆ ΐ ა 𐐨 aıi"), "STRASSE FIN ʼN ПРИВЕТ Ǆ \u0399\u0308\u0301 Ა 𐐀 AII");
    check(__LINE__, utf8::to_lower("STRASSE ПРИВЕТ İ ΟΔΟΣ Σ ΑΣ. ΑΣΑ Σ\u0301Α 𐐀"), "strasse привет i\u0307 οδος σ ας. ασα σ\u0301α 𐐨");
    check(__LINE__, utf8::capitalized("hello wORLD, don't élan ǆ ßa ﬁn (привет) 3d აბ"), "Hello WORLD, Don't Élan ǅ Ssa Fin (Привет) 3d აბ");
    CHECK(utf8::to_upper("a\xED\xA0\x80z") == "A\xED\xA0\x80Z" && utf8::to_lower("").empty()); // half of a surrogate pair
    CHECK(utf8::folded("Straße") == utf8::folded("STRASSE") && utf8::folded("ΟΔΟΣ") == utf8::folded("οδος") && utf8::folded("İ") == "i\u0307" && utf8::folded("ẞ") == "ss");
    std::vector<size_t> places;
    CHECK(utf8::folded("aßb", places) == "assb" && places == std::vector<size_t>({0, 1, 1, 3, 4}));
}

// What is drawn differs in length from the text of the page
void test_case_in_page() {
    Browser b(800, 600, true);
    b.load_html("<body style='margin:0;font:20px sans-serif'><p style='margin:0'><span id=a style='text-transform:uppercase'>straße привет</span></p>"
                "<p style='margin:0'>Гроßе Straße</p><p style='margin:0'>ГРОẞE STRASSE</p>", Url::parse("http://127.0.0.1:1/page"));
    std::string text;
    if (const LayoutBox* root = b.layout_root()) {
        const auto walk = [&](const auto& self, const LayoutBox* box) -> void {
            for (const InlineRun& run : box->inline_runs) text += run.text;
            for (const auto& child : box->children) self(self, child.get());
        };
        walk(walk, root);
    }
    CHECK(text.find("STRASSE ПРИВЕТ") != std::string::npos);
    b.set_find_query("straSSE");
    CHECK(b.find_match_count() == 3);
    b.set_find_query("ПРИвет");
    CHECK(b.find_match_count() == 1);
    if (b.find_match_count() == 1) { // a double click behind a word that has grown
        const Rect r = b.find_matches()[0].rect;
        for (int i = 0; i < 2; ++i)
            for (const EventType type : {EventType::MouseDown, EventType::MouseUp}) {
                InputEvent ev{};
                ev.type = type;
                ev.x = static_cast<int>(r.x + r.w / 2), ev.y = static_cast<int>(r.y + r.h / 2);
                ev.buttons_mask = type == EventType::MouseDown;
                b.handle_event(ev);
            }
        check(__LINE__, b.selected_text(), "привет");
    }
    b.set_find_query("s"); // ß counts once
    check(__LINE__, std::to_string(b.find_match_count()), "10");
}

} // namespace

void run_segment_tests() {
    test_graphemes();
    test_words();
    test_editing();
    test_case();
    test_case_in_page();
}
