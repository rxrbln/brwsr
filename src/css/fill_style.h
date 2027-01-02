// Layers of images that fill a box or mask it (CSS Backgrounds 3, CSS Masking 1); included by css/style.h
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

enum class FillRepeat : uint8_t { Repeat, NoRepeat, Space, Round };
enum class FillBox : uint8_t { Border, Padding, Content, None, Text, Fill, Stroke, View };
enum class MaskComposite : uint8_t { Add, Subtract, Intersect, Exclude };
enum class MaskMode : uint8_t { MatchSource, Alpha, Luminance };
enum class FillAttachment : uint8_t { Scroll, Fixed, Local };
enum class BlendMode : uint8_t {
    Normal, Multiply, Screen, Overlay, Darken, Lighten,
    ColorDodge, ColorBurn, HardLight, SoftLight, Difference, Exclusion,
    Hue, Saturation, Color, Luminosity, PlusLighter
};
inline constexpr std::string_view kBlendModeNames[] = {"normal", "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn", "hard-light",
                                                       "soft-light", "difference", "exclusion", "hue", "saturation", "color", "luminosity", "plus-lighter"};

struct FillImage {
    std::string url;
    std::string element; // ID of a <mask> in the page
    CssGradient gradient;

    bool none() const { return url.empty() && element.empty() && gradient.type == CssGradient::Type::None; }
    bool operator==(const FillImage&) const = default;
};

struct FillSize {
    BgSize kind = BgSize::Auto;
    Length w = Length::auto_len(), h = Length::auto_len();

    bool operator==(const FillSize&) const = default;
};

// The images give the number of layers; shorter lists of the other properties start again.
struct FillStyle {
    std::vector<FillImage> images;
    std::vector<FillSize> sizes;
    std::vector<std::pair<FillRepeat, FillRepeat>> repeats;
    std::vector<Length> pos_x, pos_y;
    std::vector<FillBox> origins, clips;
    std::vector<MaskComposite> composites;
    std::vector<MaskMode> modes;
    std::vector<BlendMode> blends;
    std::vector<FillAttachment> attachments;

    bool any() const {
        for (const FillImage& i : images) if (!i.none()) return true;
        return false;
    }
    template <typename T>
    static T at(const std::vector<T>& list, size_t layer, T initial) {
        return list.empty() ? initial : T(list[layer % list.size()]);
    }
    bool operator==(const FillStyle&) const = default;
};

// Shared between copies of a style, compared by value
struct FillStyleRef {
    std::shared_ptr<const FillStyle> p;

    explicit operator bool() const { return p && p->any(); }
    // url(#id) among the images
    bool refers() const {
        if (p) for (const FillImage& i : p->images) if (!i.element.empty()) return true;
        return false;
    }
    // background-clip: text
    bool clips_to_text() const {
        if (p) for (const FillBox c : p->clips) if (c == FillBox::Text) return true;
        return false;
    }
    const FillStyle* operator->() const { return p.get(); }
    const FillStyle& operator*() const { return *p; }
    bool operator==(const FillStyleRef& o) const { return p == o.p || (p ? *p : FillStyle{}) == (o.p ? *o.p : FillStyle{}); }
};

enum class EdgeRepeat : uint8_t { Stretch, Repeat, Round, Space };

// border-image. An Fr stands for a plain number: pixels of the picture, or times the width of the border
struct BorderImage {
    FillImage source;
    std::array<Length, 4> slice, width, outset; // top, right, bottom, left
    bool fill = false;
    EdgeRepeat repeat_x = EdgeRepeat::Stretch, repeat_y = EdgeRepeat::Stretch;

    BorderImage() {
        slice.fill(Length::pct(100.0f));
        width.fill({1.0f, 0.0f, Length::Unit::Fr});
        outset.fill({0.0f, 0.0f, Length::Unit::Fr});
    }
    bool operator==(const BorderImage&) const = default;
    bool any() const { return !source.url.empty() || !source.gradient.stops.empty(); }
};

// Shared by styles; empty without a border-image
struct BorderImageRef {
    std::shared_ptr<const BorderImage> p;

    explicit operator bool() const { return p && p->any(); }
    BorderImage get() const { return p ? *p : BorderImage{}; }
    bool operator==(const BorderImageRef& o) const { return p == o.p || get() == o.get(); }
};

} // namespace brwsr
