// Text split into characters and words, and what the cursor and a double click do with it
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/text.h"

#include <cmath>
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

std::string shown_text(Browser& b) {
    std::string text;
    const auto walk = [&](const auto& self, const LayoutBox* box) -> void {
        for (const InlineRun& run : box->inline_runs) text += run.text;
        for (const auto& child : box->children) self(self, child.get());
    };
    if (const LayoutBox* root = b.layout_root()) walk(walk, root);
    return text;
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

    b.load_html("<input type=password value='e\u0301👩‍👩‍👧x'>", Url::parse("http://127.0.0.1:1/page"));
    check(__LINE__, shown_text(b), "•••");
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
    CHECK(shown_text(b).find("STRASSE ПРИВЕТ") != std::string::npos);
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
        check(__LINE__, b.selected_text(), "ПРИВЕТ"); // as it is shown
    }
    b.set_find_query("s"); // ß counts once
    check(__LINE__, std::to_string(b.find_match_count()), "10");

    b.load_html("<p>x", Url::parse("http://пример.рф/Кот"));
    b.toggle_bookmark();
    CHECK(b.autocomplete_suggestions("ПРИМ").size() == 1 && b.autocomplete_suggestions("кОТ").size() == 1 && b.autocomplete_suggestions("nothing").empty());
    b.toggle_bookmark();
}

// A field in capitals shows more letters than its value has
void test_case_in_field() {
    Browser b(800, 600, true);
    b.load_html("<style>body{margin:0}input{display:block;width:300px;font:20px monospace;padding:0;border:0;text-transform:uppercase}</style>"
                "<input id=i value='äß ŉb'>", Url::parse("http://127.0.0.1:1/page"));
    const auto eval = [&](const char* script) {
        std::string out;
        b.js_engine().eval(script, &out);
        return out;
    };
    const auto marks = [&] {
        const LayoutBox::FieldMarks* found = nullptr;
        const auto walk = [&](const auto& self, const LayoutBox* box) -> void {
            if (box->marks) found = box->marks.get();
            for (const auto& child : box->children) self(self, child.get());
        };
        b.update();
        if (const LayoutBox* root = b.layout_root()) walk(walk, root);
        return found;
    };
    check(__LINE__, shown_text(b), "ÄSS ʼNB");
    eval("i.focus()");
    const auto caret = [&](int at) {
        eval(("i.setSelectionRange(" + std::to_string(at) + "," + std::to_string(at) + ")").c_str());
        const auto* m = marks();
        return m ? m->caret.x : -1.0f;
    };
    const float ch = caret(1) - caret(0), last = caret(5) - caret(4);
    CHECK(ch > 1.0f && std::fabs(caret(2) - 3 * ch) < 1.0f && std::fabs(caret(3) - 4 * ch) < 1.0f && std::fabs(last - ch) < 1.0f);
    eval("i.setSelectionRange(1, 2)");
    const auto* m = marks();
    CHECK(m && m->selected.size() == 1 && std::fabs(m->selected[0].x - ch) < 1.0f && std::fabs(m->selected[0].w - 2 * ch) < 1.0f);
    const auto click = [&](float x) {
        for (const EventType type : {EventType::MouseDown, EventType::MouseUp}) {
            InputEvent ev{};
            ev.type = type;
            ev.x = static_cast<int>(x), ev.y = static_cast<int>(b.chrome_height()) + 10;
            ev.buttons_mask = type == EventType::MouseDown;
            b.handle_event(ev);
        }
        return eval("String(i.selectionStart)");
    };
    check(__LINE__, click(3 * ch + 1), "2");
    check(__LINE__, click(4 * ch + 1), "3");
    check(__LINE__, click(200), "5");
}

void test_offsets() {
    const std::string text = "aя€😀b";
    CHECK(utf16_length(text) == 6 && utf16_offset(text, 0) == 0 && utf16_offset(text, 3) == 2 && utf16_offset(text, 10) == 5 && utf16_offset(text, 99) == 6);
    CHECK(byte_offset(text, 2) == 3 && byte_offset(text, 3) == 6 && byte_offset(text, 4) == 6 && byte_offset(text, 5) == 10 && byte_offset(text, 99) == 11);
    CHECK(utf8::well_formed("a\xED\xA0\x80z\xED\xB0\x80") == "a\uFFFDz\uFFFD" && utf8::well_formed("\xED\xA0\xBD\xED\xB8\x80") == "😀" && utf8::well_formed(text) == text);
}

// Scripts count in UTF-16 code units
void test_offsets_in_page() {
    Browser b(800, 600, true);
    b.load_html("<input id=i maxlength=8 value='aя😀b'><p id=p style='font:20px sans-serif'>я😀 word</p>", Url::parse("http://127.0.0.1:1/page"));
    const auto eval = [&](const char* script) {
        std::string out;
        b.js_engine().eval(script, &out);
        return out;
    };
    const auto type = [&](const char* text) {
        InputEvent ev{};
        ev.type = EventType::TextInput;
        ev.text = text;
        b.handle_event(ev);
    };
    eval("i.focus(); 0");
    check(__LINE__, eval("i.setSelectionRange(4, 4); [i.selectionStart, i.selectionEnd].join()"), "4,4");
    type("ж");
    check(__LINE__, eval("[i.value, i.selectionStart].join()"), "aя😀жb,5");
    check(__LINE__, eval("i.selectionStart = 3; String(i.selectionStart)"), "2"); // not between the halves
    check(__LINE__, eval("i.selectionStart = 99; String(i.selectionStart)"), "6");
    type("€😀x"); // there is room for one more and half of the next
    check(__LINE__, eval("i.value"), "aя😀жb€");
    eval("i.value = 'ab'; i.setSelectionRange(1, 1); i.value = 'я'"); // moves the cursor behind the text
    type("x");
    check(__LINE__, eval("i.value"), "яx");
    b.set_find_query("word");
    CHECK(b.find_match_count() == 1);
    if (b.find_match_count() != 1) return;
    const Rect r = b.find_matches()[0].rect;
    for (int i = 0; i < 4; ++i) {
        InputEvent ev{};
        ev.type = i % 2 ? EventType::MouseUp : EventType::MouseDown;
        ev.x = static_cast<int>(r.x + r.w / 2), ev.y = static_cast<int>(r.y + r.h / 2);
        ev.buttons_mask = i % 2 ? 0 : 1;
        b.handle_event(ev);
    }
    check(__LINE__, eval("{ const s = getSelection(); [s.toString(), s.anchorOffset, s.focusOffset].join() }"), "word,4,8");
}

} // namespace

void run_segment_tests() {
    test_graphemes();
    test_words();
    test_editing();
    test_case();
    test_case_in_page();
    test_case_in_field();
    test_offsets();
    test_offsets_in_page();
}
