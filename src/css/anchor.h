// Boxes placed beside another one (CSS Anchor Positioning 1); included by css/style.h
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

// The properties that take anchor() or anchor-size()
enum class AnchorSlot : uint8_t { Left, Right, Top, Bottom, Width, Height, Count };

struct AnchorStyle {
    std::vector<std::string> names, scope; // anchor-name, anchor-scope
    bool scope_all = false;
    bool center_x = false, center_y = false; // justify-self and align-self: anchor-center
    std::string target;                      // position-anchor, empty: auto
    std::string area;                        // position-area, empty: none
    std::vector<std::string> tries;          // position-try-fallbacks
    std::array<std::string, static_cast<size_t>(AnchorSlot::Count)> values; // with the functions, empty without one

    bool places() const;
    bool operator==(const AnchorStyle&) const = default;
};

// One anchor() or anchor-size()
struct AnchorCall {
    bool size = false;
    std::string_view name, side, fallback; // empty if not given
};

bool has_anchor_call(std::string_view value);
// `value` with a text for each call; empty if `of` has none for one that has no fallback
std::string replace_anchor_calls(std::string_view value, const std::function<std::string(const AnchorCall&)>& of);

// The computed value of position-area, empty if it is not valid
std::string position_area_text(std::string_view value);

// Columns and rows from 0 to 2, where 1 is the anchor
struct AreaTracks {
    uint8_t left = 0, right = 2, top = 0, bottom = 2;
};
AreaTracks area_tracks(std::string_view area, bool rtl);

} // namespace brwsr
