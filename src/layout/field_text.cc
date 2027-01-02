// The text of a text field as it is shown: its lines, and where its characters are
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "layout/field_text.h"

#include "core/line_breaks.h"
#include "core/text.h"
#include "core/str.h"
#include "html/form_values.h"
#include "layout/layout.h"
#include "unicode/bidi.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

FieldText::FieldText(const Node& field, const ComputedStyle& st, FontEngine& fonts, float width)
    : _value(field.get_control_value()), _st(_value.empty() && st.pseudos->placeholder ? *st.pseudos->placeholder : st), _fonts(fonts) {
    const bool many = field.tag == "textarea";
    line_h = used_line_height(_st, fonts);
    _caret_h = &_st == &st ? line_h : used_line_height(st, fonts);
    if (!many) top = std::floor((_caret_h - line_h) * 0.5f);
    _indent = _st.text_indent.resolve(width, _st.font_size, _st.font_size, 0.0f, 0.0f);
    placeholder = _value.empty();
    _masked = !placeholder && field.tag == "input" && input_type(field) == InputType::Password;
    if (placeholder) shown = std::string(field.attr("placeholder"));
    else if (!_masked) shown = _value;
    else for (size_t i = 0; i < _value.size(); i = next_grapheme(_value, i)) shown += "\xE2\x80\xA2";
    if (placeholder && !many) shown.erase(std::remove_if(shown.begin(), shown.end(), [](char c) { return c == '\n' || c == '\r'; }), shown.end());
    if (!_masked) shown = apply_text_transform(std::move(shown), _st.text_transform);
    _changed = !placeholder && shown != _value;

    if (_st.unicode_bidi == UnicodeBidi::Plaintext)
        for (size_t from = 0;;) {
            _plaintext.push_back({from, utf8::first_strong(std::string_view(shown).substr(from)) == utf8::Direction::Right});
            const size_t nl = many ? shown.find('\n', from) : std::string::npos;
            if (nl == std::string::npos) break;
            from = nl + 1;
        }

    const bool wraps = many && _st.white_space != WhiteSpace::Pre && _st.white_space != WhiteSpace::NoWrap && !ascii_ieq(field.attr("wrap"), "off");
    for (size_t from = 0;;) {
        const size_t nl = many ? shown.find('\n', from) : std::string::npos;
        const size_t to = nl == std::string::npos ? shown.size() : nl;
        if (wraps) wrap(from, to, width);
        else lines.push_back({from, to, 0.0f, measure(from, to, lines.empty() ? _indent : 0.0f)});
        if (nl == std::string::npos) break;
        from = nl + 1;
    }
    for (Line& line : lines) {
        const bool right = from_right(line.from);
        const TextAlign align = used_text_align(_st.text_align, right ? Direction::Rtl : Direction::Ltr);
        const float part = align == TextAlign::Center ? 0.5f : align == TextAlign::Right ? 1.0f : 0.0f, indent = &line == &lines[0] ? _indent : 0.0f, left = right ? 0.0f : indent;
        line.x = left + std::max(0.0f, width - indent - line.w) * part;
        if (&line == &lines[0]) _empty_x = left + std::max(0.0f, width - indent) * part;
    }
}

bool FieldText::from_right(size_t at) const {
    if (_plaintext.empty()) return _st.direction == Direction::Rtl;
    return std::prev(std::upper_bound(_plaintext.begin() + 1, _plaintext.end(), at, [](size_t a, const auto& p) { return a < p.first; }))->second;
}

float FieldText::widest() const {
    float w = lines[0].x;
    for (const Line& line : lines) w = std::max(w, line.x + line.w);
    return w;
}

float FieldText::measure(size_t from, size_t to, float at) const {
    const auto width = [&](std::string_view text) {
        if (text.empty()) return 0.0f;
        const float w = _fonts.measure_text(text, _st.font_family, _st.font_size, _st.font_weight, _st.font_italic, _st.font_families.get(), flow(from));
        return _st.spacing().any() ? std::max(0.0f, w + _st.spacing().of(text)) : w;
    };
    std::string_view text = std::string_view(shown).substr(from, to - from);
    float w = 0.0f;
    for (size_t tab; (tab = text.find('\t')) != std::string_view::npos; text.remove_prefix(tab + 1)) {
        w += width(text.substr(0, tab));
        w += tab_width(_st, width(" "), at + w);
    }
    return w + width(text);
}

std::vector<FieldText::Part> FieldText::parts() const {
    std::vector<Part> out;
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto of = parts_of(i);
        out.insert(out.end(), of.begin(), of.end());
    }
    return out;
}

std::vector<FieldText::Part> FieldText::parts_of(size_t line) const {
    std::vector<Part> out;
    const Line& l = lines[line];
    for (size_t from = l.from; from < l.to;) {
        const size_t to = std::min(shown.find('\t', from), l.to);
        const float x = from_start(l, from);
        if (to > from) out.push_back({line, from, to, l.x + x, from == l.from && to == l.to ? l.w : from_start(l, to) - x});
        from = to + 1;
    }
    return out;
}

TextFont FieldText::font(size_t at) const {
    return {_st.font_family, _st.font_size, _st.font_weight, _st.font_italic, _st.font_families.get(), _st.spacing(), flow(at)};
}

float FieldText::place(size_t line, size_t at) const {
    for (const Part& p : parts_of(line))
        if (at >= p.from && at <= p.to) return p.x + _fonts.text_x(std::string_view(shown).substr(p.from, p.to - p.from), at - p.from, font(p.from));
    return lines[line].x + from_start(lines[line], at); // at a tab
}

// Spaces at the end of a line hang; a word that is wider than the field is cut between characters
void FieldText::wrap(size_t from, size_t to, float full) {
    float left = lines.empty() ? _indent : 0.0f, width = full - left;
    const LineBreaks breaks(std::string_view(shown).substr(from, to - from));
    size_t start = from, done = from;
    float w = 0.0f, done_w = 0.0f; // of the line with its last spaces, and without them
    for (bool last = false; !last;) { // once for an empty line, too
        const size_t end = from + breaks.behind(done - from, to - from);
        last = end == to;
        size_t text_end = end;
        while (text_end > done && (shown[text_end - 1] == ' ' || shown[text_end - 1] == '\t')) --text_end;
        float part = measure(done, text_end);
        if (w + part > width + 0.01f && done > start) {
            lines.push_back({start, done, 0.0f, done_w});
            start = done;
            w = left = 0.0f;
            width = full;
        }
        if (part > width + 0.01f) {
            for (size_t at = done; at < text_end;) {
                const size_t next = next_grapheme(shown, at);
                const float cw = measure(at, next);
                if (at > start && w + cw > width + 0.01f) {
                    lines.push_back({start, at, 0.0f, w});
                    start = at;
                    w = left = 0.0f;
                    width = full;
                }
                w += cw;
                at = next;
            }
            part = 0.0f;
        }
        done_w = w + part;
        w = done_w + measure(text_end, end, left + done_w);
        done = end;
    }
    lines.push_back({start, to, 0.0f, done_w});
}

// The place in `to` after as many characters as there are in `from` up to `at`
static size_t same_place(std::string_view from, size_t at, std::string_view to) {
    size_t j = 0;
    for (size_t i = 0; i < at && i < from.size() && j < to.size(); i = next_grapheme(from, i)) j = next_grapheme(to, j);
    return j;
}

// Goes through `shown`, in capital or small letters, and the value until one has reached its place
std::pair<size_t, size_t> FieldText::walk(size_t shown_to, size_t value_to) const {
    size_t s = 0, v = 0;
    while (s < shown_to && v < value_to) {
        LetterStep step = same_letters(shown, s, _value, v);
        if (!step.run) step = {next_letter(shown, s) - s, next_letter(_value, v) - v};
        s += step.run, v += step.text;
    }
    return {s, v};
}

size_t FieldText::in_shown(size_t pos) const {
    pos = std::min(pos, _value.size());
    if (placeholder) return 0;
    if (!_changed) return pos;
    return _masked ? same_place(_value, pos, shown) : walk(shown.size(), pos).first;
}

size_t FieldText::in_value(size_t pos) const {
    if (placeholder) return 0;
    pos = std::min(pos, shown.size());
    if (!_changed) return pos;
    return _masked ? same_place(shown, pos, _value) : walk(pos, _value.size()).second;
}

// The place where a line was wrapped belongs to the next line
size_t FieldText::line_of(size_t pos) const {
    const size_t at = in_shown(pos);
    const auto next = std::upper_bound(lines.begin(), lines.end(), at, [](size_t p, const Line& l) { return p < l.from; });
    return next == lines.begin() ? 0 : static_cast<size_t>(next - lines.begin()) - 1;
}

float FieldText::x_of(size_t pos) const {
    if (placeholder) return _empty_x;
    const size_t line = line_of(pos);
    return place(line, std::min(in_shown(pos), lines[line].to));
}

size_t FieldText::position_in(size_t index, float x) const {
    if (placeholder) return 0;
    index = std::min(index, lines.size() - 1);
    const Line& line = lines[index];
    size_t at = line.from;
    float away = std::fabs(x - place(index, at));
    const auto nearer = [&](size_t pos, float px) { if (const float d = std::fabs(x - px); d < away) at = pos, away = d; };
    for (const Part& p : parts_of(index)) {
        const std::string_view text = std::string_view(shown).substr(p.from, p.to - p.from);
        if (x >= p.x && x < p.x + p.w) {
            at = p.from + _fonts.text_at(text, x - p.x, font(p.from));
            break;
        }
        const size_t end = p.from + _fonts.text_at(text, x - p.x, font(p.from));
        nearer(end, x < p.x ? p.x : p.x + p.w);
    }
    for (size_t tab = line.from; (tab = shown.find('\t', tab)) < line.to; ++tab) nearer(tab, place(index, tab)), nearer(tab + 1, place(index, tab + 1));
    // The end of a wrapped line is where the next one begins: stay before its last character
    if (at == line.to && at > line.from && index + 1 < lines.size() && lines[index + 1].from == line.to) at = previous_grapheme(shown, at);
    return in_value(at);
}

size_t FieldText::position_at(float x, float y) const {
    const float line = std::floor(y / std::max(1.0f, line_h));
    return position_in(line <= 0.0f ? 0 : std::min(static_cast<size_t>(line), lines.size() - 1), x);
}

Rect FieldText::caret(size_t pos) const {
    return {x_of(pos), static_cast<float>(line_of(pos)) * line_h + 1.0f, 1.5f, std::max(10.0f, _caret_h - 2.0f)};
}

std::vector<Rect> FieldText::marks(size_t from, size_t to) const {
    std::vector<Rect> rects;
    if (placeholder || from >= to) return rects;
    from = in_shown(from);
    to = in_shown(to);
    for (size_t i = 0; i < lines.size(); ++i) {
        const Line& line = lines[i];
        const size_t a = std::max(from, line.from), b = std::min(to, line.to);
        if (a > b || line.from >= to) continue;
        const float y = static_cast<float>(i) * line_h;
        std::vector<Rect> row;
        for (const Part& p : parts_of(i)) {
            if (p.to <= a || p.from >= b) continue;
            for (const auto& [l, r] : _fonts.text_parts(std::string_view(shown).substr(p.from, p.to - p.from), std::max(a, p.from) - p.from, std::min(b, p.to) - p.from, font(p.from)))
                row.push_back({p.x + l, y, r - l, line_h});
        }
        for (size_t tab = a; (tab = shown.find('\t', tab)) < b; ++tab) row.push_back({place(i, tab), y, from_start(line, tab + 1) - from_start(line, tab), line_h});
        if (to > line.to && i + 1 < lines.size() && lines[i + 1].from > line.to) row.push_back({line.x + line.w, y, line_h * 0.25f, line_h}); // the end of the line is selected too
        std::sort(row.begin(), row.end(), [](const Rect& p, const Rect& q) { return p.x < q.x; });
        const size_t first = rects.size();
        for (const Rect& r : row) {
            if (rects.size() > first && r.x <= rects.back().x + rects.back().w + 0.01f) rects.back().w = std::max(rects.back().w, r.x + r.w - rects.back().x);
            else if (r.w > 0.0f) rects.push_back(r);
        }
    }
    return rects;
}

} // namespace brwsr
