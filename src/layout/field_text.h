// The text of a text field as it is shown: its lines, and where its characters are
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "css/style.h"
#include "gfx/font.h"
#include "html/dom.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {


// Positions are bytes of the value, coordinates begin at the content box, without scrolling
class FieldText {
public:
    struct Line {
        size_t from, to; // in `shown`
        float x, w;
    };

    FieldText(const Node& field, const ComputedStyle& st, FontEngine& fonts, float width);

    std::string shown; // the value, a dot for each character of a password, or the placeholder
    bool placeholder = false;
    float top = 0.0f; // of the first line: a smaller placeholder is in the middle
    std::vector<Line> lines;
    float line_h = 0.0f;

    struct Part {
        size_t line, from, to; // in `shown`
        float x, w;
    };
    std::vector<Part> parts() const; // what is drawn: the lines without their tabs

    const ComputedStyle& style() const { return _st; } // that of the placeholder if it is shown
    TextFlow flow(size_t at) const { return {from_right(at) ? TextDirection::FromRight : TextDirection::FromLeft}; } // of the paragraph there
    float widest() const;
    float end() const { return lines[0].x + lines[0].w; }
    size_t line_of(size_t pos) const;
    size_t line_start(size_t line) const { return in_value(lines[line].from); }
    size_t line_end(size_t line) const { return in_value(lines[line].to); }
    float x_of(size_t pos) const;
    size_t position_at(float x, float y) const;
    size_t position_in(size_t line, float x) const;
    Rect caret(size_t pos) const;
    std::vector<Rect> marks(size_t from, size_t to) const; // behind selected text

private:
    float measure(size_t from, size_t to, float at = 0.0f) const; // `at`: from the edge that tabs count from
    float from_start(const Line& line, size_t to) const { return measure(line.from, to, line.from == 0 ? _indent : 0.0f); }
    std::vector<Part> parts_of(size_t line) const;
    TextFont font(size_t at) const;
    float place(size_t line, size_t at) const; // of the caret in `shown`
    bool from_right(size_t at) const;
    size_t in_shown(size_t pos) const;
    size_t in_value(size_t pos) const;
    std::pair<size_t, size_t> walk(size_t shown_to, size_t value_to) const;
    void wrap(size_t from, size_t to, float width);

    std::string _value;
    const ComputedStyle& _st;
    FontEngine& _fonts;
    float _caret_h = 0.0f, _indent = 0.0f, _empty_x = 0.0f; // _empty_x: of the caret without a value
    std::vector<std::pair<size_t, bool>> _plaintext; // with unicode-bidi: plaintext, where the paragraphs begin, and which go from right to left
    bool _changed = false, _masked = false; // `shown` is not the value: text-transform or the marks of a password
};

} // namespace brwsr
