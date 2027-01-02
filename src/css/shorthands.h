// Shorthands of CSS and their longhands as texts, for scripts (CSSOM 6.7.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

struct Shorthand {
    enum class Kind : uint8_t {
        Sides, Pair, Line, Parts, Radius, BorderImage, Layers, Transition, Animation, Position, Font, Flex, GridLine, GridTemplate, Grid,
        Container, WhiteSpace, TextBox, FontSynthesis, Range, ScrollTimeline, ViewTimeline, PositionTry, Same
    };
    std::string_view name;
    Kind kind;
    bool complete; // longhands that are not named get their default, others `initial`
    std::vector<std::string_view> longhands, defaults;
};

const Shorthand* find_shorthand(std::string_view name);
// Those that a longhand belongs to, the one that is preferred for the text of a block first
const std::vector<const Shorthand*>& shorthands_of(std::string_view longhand);
// The values of the longhands, `value` is without var(). False if they cannot be told, as those of `font: menu`
bool expand_shorthand(const Shorthand& s, std::string_view value, std::vector<std::string>& values);
// The value of the shorthand, empty if it cannot say these
std::string shorthand_text(const Shorthand& s, const std::vector<std::string_view>& values);
bool is_css_wide(std::string_view value);

} // namespace brwsr
