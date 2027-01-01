// The text of a text field as it is shown: its lines, and where its characters are
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "layout/field_text.h"

#include "abi/utf8.h"
#include "core/segment.h"
#include "core/str.h"
#include "html/form_values.h"
#include "layout/layout.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

size_t utf8_codepoint_count(std::string_view s) {
    size_t cnt = 0;
    for (unsigned char c : s) if ((c & 0xC0u) != 0x80u) ++cnt;
    return cnt;
}

FieldText::FieldText(const Node& field, const ComputedStyle& st, FontEngine& fonts, float width)
    : _st(st), _fonts(fonts), _value(field.get_control_value()) {
    line_h = used_line_height(st, fonts);
    placeholder = _value.empty();
    _masked = !placeholder && field.tag == "input" && input_type(field) == InputType::Password;
    if (placeholder) shown = std::string(field.attr("placeholder"));
    else if (_masked) shown.assign(utf8_codepoint_count(_value), '*');
    else shown = _value;

    const bool many = field.tag == "textarea";
    const bool wraps = many && st.white_space != WhiteSpace::Pre && st.white_space != WhiteSpace::NoWrap && !ascii_ieq(field.attr("wrap"), "off");
    for (size_t from = 0;;) {
        const size_t nl = many ? shown.find('\n', from) : std::string::npos;
        const size_t to = nl == std::string::npos ? shown.size() : nl;
        if (wraps) wrap(from, to, width);
        else lines.push_back({from, to, 0.0f, measure(from, to)});
        if (nl == std::string::npos) break;
        from = nl + 1;
    }
    const float part = st.text_align == TextAlign::Center ? 0.5f : st.text_align == TextAlign::Right ? 1.0f : 0.0f;
    for (Line& line : lines) line.x = std::max(0.0f, width - line.w) * part;
}

float FieldText::measure(size_t from, size_t to) const {
    const std::string_view text = std::string_view(shown).substr(from, to - from);
    if (text.empty()) return 0.0f;
    const float w = _fonts.measure_text(text, _st.font_family, _st.font_size, _st.font_weight, _st.font_italic, _st.font_families.get());
    return _st.letter_spacing == 0.0f ? w : std::max(0.0f, w + _st.letter_spacing * static_cast<float>(utf8_codepoint_count(text)));
}

// Spaces at the end of a line hang; a word that is wider than the field is cut between characters
void FieldText::wrap(size_t from, size_t to, float width) {
    std::vector<LineBreak> breaks;
    line_breaks(std::string_view(shown).substr(from, to - from), breaks);
    breaks.push_back({to - from, true});
    size_t start = from, done = from;
    float w = 0.0f, done_w = 0.0f; // of the line with its last spaces, and without them
    for (const LineBreak& b : breaks) {
        const size_t end = from + b.at;
        size_t text_end = end;
        while (text_end > done && (shown[text_end - 1] == ' ' || shown[text_end - 1] == '\t')) --text_end;
        float part = measure(done, text_end);
        if (w + part > width + 0.01f && done > start) {
            lines.push_back({start, done, 0.0f, done_w});
            start = done;
            w = 0.0f;
        }
        if (part > width + 0.01f) {
            for (size_t at = done; at < text_end;) {
                const size_t next = next_grapheme(shown, at);
                const float cw = measure(at, next);
                if (at > start && w + cw > width + 0.01f) {
                    lines.push_back({start, at, 0.0f, w});
                    start = at;
                    w = 0.0f;
                }
                w += cw;
                at = next;
            }
            part = 0.0f;
        }
        done_w = w + part;
        w = done_w + measure(text_end, end);
        done = end;
    }
    lines.push_back({start, to, 0.0f, done_w});
}

size_t FieldText::in_shown(size_t pos) const {
    pos = std::min(pos, _value.size());
    if (placeholder) return 0;
    return _masked ? utf8_codepoint_count(std::string_view(_value).substr(0, pos)) : pos;
}

size_t FieldText::in_value(size_t pos) const {
    if (placeholder) return 0;
    if (!_masked) return std::min(pos, _value.size());
    size_t at = 0;
    for (; pos > 0 && at < _value.size(); --pos) {
        do ++at;
        while (at < _value.size() && (static_cast<unsigned char>(_value[at]) & 0xC0) == 0x80);
    }
    return at;
}

// The place where a line was wrapped belongs to the next line
size_t FieldText::line_of(size_t pos) const {
    const size_t at = in_shown(pos);
    const auto next = std::upper_bound(lines.begin(), lines.end(), at, [](size_t p, const Line& l) { return p < l.from; });
    return next == lines.begin() ? 0 : static_cast<size_t>(next - lines.begin()) - 1;
}

float FieldText::x_of(size_t pos) const {
    if (placeholder) return 0.0f;
    const Line& line = lines[line_of(pos)];
    return line.x + measure(line.from, std::min(in_shown(pos), line.to));
}

size_t FieldText::position_in(size_t index, float x) const {
    if (placeholder) return 0;
    const Line& line = lines[std::min(index, lines.size() - 1)];
    std::vector<size_t> stops{line.from};
    while (stops.back() < line.to) stops.push_back(next_grapheme(shown, stops.back()));
    // The end of a wrapped line is where the next one begins: stay before its last character
    if (stops.size() > 1 && index + 1 < lines.size() && lines[index + 1].from == line.to) stops.pop_back();
    size_t low = 0, high = stops.size() - 1;
    while (low < high) {
        const size_t mid = (low + high) / 2;
        if (x < line.x + (measure(line.from, stops[mid]) + measure(line.from, stops[mid + 1])) * 0.5f) high = mid;
        else low = mid + 1;
    }
    return in_value(stops[low]);
}

size_t FieldText::position_at(float x, float y) const {
    const float line = std::floor(y / std::max(1.0f, line_h));
    return position_in(line <= 0.0f ? 0 : std::min(static_cast<size_t>(line), lines.size() - 1), x);
}

Rect FieldText::caret(size_t pos) const {
    return {x_of(pos), static_cast<float>(line_of(pos)) * line_h + 1.0f, 1.5f, std::max(10.0f, line_h - 2.0f)};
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
        const float x0 = measure(line.from, a);
        float w = measure(line.from, b) - x0;
        if (to > line.to && i + 1 < lines.size() && lines[i + 1].from > line.to) w += line_h * 0.25f; // the end of the line is selected too
        if (w > 0.0f) rects.push_back({line.x + x0, static_cast<float>(i) * line_h, w, line_h});
    }
    return rects;
}

} // namespace brwsr
