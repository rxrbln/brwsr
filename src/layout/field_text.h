// The text of a text field as it is shown: its lines, and where its characters are
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "css/style.h"
#include "gfx/font.h"
#include "html/dom.h"

#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

size_t utf8_codepoint_count(std::string_view s);

// Positions are bytes of the value, coordinates begin at the content box, without scrolling
class FieldText {
public:
    struct Line {
        size_t from, to; // in `shown`
        float x, w;
    };

    FieldText(const Node& field, const ComputedStyle& st, FontEngine& fonts, float width);

    std::string shown; // the value, a mark for each character of a password, or the placeholder
    bool placeholder = false;
    std::vector<Line> lines;
    float line_h = 0.0f;

    size_t line_of(size_t pos) const;
    size_t line_start(size_t line) const { return in_value(lines[line].from); }
    size_t line_end(size_t line) const { return in_value(lines[line].to); }
    float x_of(size_t pos) const;
    size_t position_at(float x, float y) const;
    size_t position_in(size_t line, float x) const;
    Rect caret(size_t pos) const;
    std::vector<Rect> marks(size_t from, size_t to) const; // behind selected text

private:
    float measure(size_t from, size_t to) const;
    size_t in_shown(size_t pos) const;
    size_t in_value(size_t pos) const;
    void wrap(size_t from, size_t to, float width);

    const ComputedStyle& _st;
    FontEngine& _fonts;
    std::string _value;
    bool _masked = false;
};

} // namespace brwsr
