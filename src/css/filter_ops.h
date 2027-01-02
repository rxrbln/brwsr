// CSS filter functions as an ordered list
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace brwsr {

struct SvgFilterRef;

struct FilterOp {
    enum class Kind : uint8_t {
        Blur, Brightness, Contrast, Grayscale, HueRotate, Invert, Opacity, Saturate, Sepia, DropShadow, Url
    };
    Kind  kind = Kind::Blur;
    float amount = 0.0f;         // sigma in px, degrees or a factor; the sigma for DropShadow
    float dx = 0.0f, dy = 0.0f;  // DropShadow offset in px
    CssColor color;              // DropShadow colour
    bool  current_color = false; // DropShadow uses the element's text colour
    std::string url = {};        // Url
    std::shared_ptr<const SvgFilterRef> svg = {}; // Url, when painted: what it refers to, null for nothing

    bool operator==(const FilterOp&) const = default;
};

using FilterList = std::vector<FilterOp>;

} // namespace brwsr
