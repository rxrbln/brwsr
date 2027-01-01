// Boxes placed beside another one (CSS Anchor Positioning 1); included by css/style.h
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

// The properties that take anchor() or anchor-size()
enum class AnchorSlot : uint8_t { Left, Right, Top, Bottom, Width, Height, Count };

// position-try-order: the sizes of the containing block that are compared
enum class TryOrder : uint8_t { Normal, Width, Height, BlockSize, InlineSize };
inline constexpr std::string_view kTryOrders[] = {"normal", "most-width", "most-height", "most-block-size", "most-inline-size"};

struct PositionTry;

struct AnchorStyle {
    std::vector<std::string> names, scope; // anchor-name, anchor-scope
    bool scope_all = false;
    bool center_x = false, center_y = false; // justify-self and align-self: anchor-center
    std::string target;                      // position-anchor, empty: auto
    std::string area;                        // position-area, empty: none
    std::vector<std::string> tries;          // position-try-fallbacks
    std::vector<std::shared_ptr<const PositionTry>> rules; // @position-try for each of them, null without one
    TryOrder order = TryOrder::Normal;
    bool tried = false;                      // with the values of one of `tries`, in the style of a box
    std::array<std::string, static_cast<size_t>(AnchorSlot::Count)> values; // with the functions, empty without one

    bool places() const;
    bool operator==(const AnchorStyle& o) const;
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

// One of position-try-fallbacks: "--name flip-block"
std::string_view try_name(std::string_view fallback); // empty without one
bool try_flips(std::string_view fallback, std::string_view word);

struct ComputedStyle;
void flip_position(ComputedStyle& st, bool across, bool down); // what flip-inline and flip-block change

// Columns and rows from 0 to 2, where 1 is the anchor
struct AreaTracks {
    uint8_t left = 0, right = 2, top = 0, bottom = 2;
};
AreaTracks area_tracks(std::string_view area, bool rtl);

} // namespace brwsr
