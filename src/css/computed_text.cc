// Text of computed values for getComputedStyle(): what a box paints
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/style.h"

#include "css/rule_text.h"
#include "core/str.h"
#include "gfx/display_list.h"

#include <cstdio>

namespace brwsr {

namespace {

std::string number(float v) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.6g", std::fabs(v) < 1e-4f ? 0.0 : static_cast<double>(v));
    return buf;
}

std::string px(float v) { return number(v) + "px"; }

// The postfix expression in the notation of CSS
std::string math_text(const MathExpr& expr) {
    struct Part { std::string text; bool sum; };
    std::vector<Part> v;
    for (const MathOp& op : expr) {
        using Kind = MathOp::Kind;
        if (op.kind == Kind::Push) {
            const bool both = op.a != 0.0f && op.b != 0.0f;
            v.push_back({both ? number(op.a) + "% " + (op.b < 0.0f ? "- " : "+ ") + px(std::fabs(op.b)) : op.a != 0.0f ? number(op.a) + "%" : px(op.b), both});
            continue;
        }
        if (op.kind == Kind::Scale) {
            Part& p = v.back();
            p = {number(op.a) + " * " + (p.sum ? "(" + p.text + ")" : p.text), false};
            continue;
        }
        const size_t first = v.size() - (op.kind == Kind::Add ? 2 : op.argc);
        static constexpr const char* kNames[] = {"", "", "", "min(", "max(", "hypot(", "mod(", "rem(", "round(", "round(up, ", "round(down, ", "round(to-zero, ", "abs(", "sign("};
        std::string text = kNames[static_cast<size_t>(op.kind)];
        for (size_t i = first; i < v.size(); ++i) text += (i == first ? "" : op.kind == Kind::Add ? " + " : ", ") + v[i].text;
        v.resize(first);
        v.push_back({op.kind == Kind::Add ? text : text + ")", op.kind == Kind::Add});
    }
    const bool function = expr.back().kind != MathOp::Kind::Push && expr.back().kind != MathOp::Kind::Scale && expr.back().kind != MathOp::Kind::Add;
    return function ? v.back().text : "calc(" + v.back().text + ")";
}

std::string length(const Length& l, float font, float root = 16.0f, float vw = 0.0f, float vh = 0.0f) {
    switch (l.unit) {
    case Length::Unit::Auto: return "auto";
    case Length::Unit::MaxContent: return "max-content";
    case Length::Unit::MinContent: return "min-content";
    case Length::Unit::FitContent: return "fit-content";
    case Length::Unit::Stretch: return "stretch";
    case Length::Unit::Percent: return number(l.value) + "%";
    case Length::Unit::Fr: return number(l.value) + "fr";
    case Length::Unit::Calc:
        if (!l.math && l.value == 0.0f) return number(l.calc_pct) + "%";
        return math_text(l.math ? l.math.expr() : MathExpr{{MathOp::Kind::Push, 0, l.calc_pct, l.value}});
    default: return px(l.resolve(0.0f, font, root, vw, vh));
    }
}

std::string quoted(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

template <typename T, typename F>
std::string list(const std::vector<T>& items, std::string_view separator, F text) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) out += separator;
        out += text(items[i]);
    }
    return out;
}

std::string gradient_of(const CssGradient& g, float font) {
    using Type = CssGradient::Type;
    std::string out = g.repeating ? "repeating-" : "", line;
    auto word = [&](const std::string& s) { line += (line.empty() ? "" : " ") + s; };
    if (g.type == Type::Linear) {
        out += "linear-gradient(";
        if (g.corner_x) word(std::string("to ") + (g.corner_y < 0 ? "top " : "bottom ") + (g.corner_x < 0 ? "left" : "right"));
        else if (g.angle_deg != 180.0f) word(number(g.angle_deg) + "deg");
    } else {
        out += g.type == Type::Radial ? "radial-gradient(" : "conic-gradient(";
        if (g.type == Type::Conic && g.angle_deg != 0.0f) word("from " + number(g.angle_deg) + "deg");
        if (g.type == Type::Radial && !g.rx.is_auto()) word(length(g.rx, font) + (g.circle ? "" : " " + length(g.ry, font)));
        else if (g.type == Type::Radial) {
            static constexpr const char* kExtents[] = {"closest-side", "farthest-side", "closest-corner", "farthest-corner"};
            if (g.circle) word("circle");
            if (g.extent != CssGradient::Extent::FarthestCorner) word(kExtents[static_cast<size_t>(g.extent)]);
        }
        if (g.center_x != Length::pct(50.0f) || g.center_y != Length::pct(50.0f)) word("at " + length(g.center_x, font) + " " + length(g.center_y, font));
    }
    static constexpr const char* kHues[] = {"", " longer hue", " increasing hue", " decreasing hue"};
    const bool modern = std::any_of(g.stops.begin(), g.stops.end(), [](const CssGradient::Stop& s) { return s.color.exact() != nullptr; });
    if (g.space != (modern ? color_detail::Space::Oklab : color_detail::Space::Srgb)) word(std::string("in ") + color_detail::space_name(g.space) + kHues[static_cast<size_t>(g.hue)]);
    if (!line.empty()) line += ", ";
    return out + line + list(g.stops, ", ", [&](const CssGradient::Stop& s) {
        const std::string at = s.at.is_auto() ? "" : length(s.at, font);
        return s.hint ? at : css_color_text(s.color) + (at.empty() ? "" : " " + at);
    }) + ")";
}

std::string image(const FillImage& i, float font, const std::function<std::string(std::string_view)>& absolute) {
    if (i.gradient.type != CssGradient::Type::None) return gradient_of(i.gradient, font);
    if (!i.element.empty()) return "url(" + quoted("#" + i.element) + ")";
    return i.url.empty() ? "none" : "url(" + quoted(absolute(i.url)) + ")";
}

std::string size(const FillSize& s, float font) {
    if (s.kind == BgSize::Cover) return "cover";
    if (s.kind == BgSize::Contain) return "contain";
    return length(s.w, font) + (s.h.is_auto() ? "" : " " + length(s.h, font));
}

std::string repeat(const std::pair<FillRepeat, FillRepeat>& r) {
    static constexpr const char* kNames[] = {"repeat", "no-repeat", "space", "round"};
    const std::string x = kNames[static_cast<size_t>(r.first)], y = kNames[static_cast<size_t>(r.second)];
    if (r.first == r.second) return x;
    if (r.first == FillRepeat::Repeat && r.second == FillRepeat::NoRepeat) return "repeat-x";
    if (r.first == FillRepeat::NoRepeat && r.second == FillRepeat::Repeat) return "repeat-y";
    return x + " " + y;
}

std::string box(FillBox b) {
    static constexpr const char* kNames[] = {"border-box", "padding-box", "content-box", "no-clip", "text", "fill-box", "stroke-box", "view-box"};
    return kNames[static_cast<size_t>(b)];
}

std::string track(const GridTrack& t, float font) {
    if (t.is_minmax) return "minmax(" + length(t.min_len, font) + ", " + length(t.max_len, font) + ")";
    return t.max_len.unit == Length::Unit::FitContent && !t.min_len.is_auto() && t.min_len != t.max_len ? "fit-content(" + length(t.min_len, font) + ")" : length(t.max_len, font);
}

std::string line_names(const GridLineNameList& names, size_t i) {
    if (i >= names.size() || names[i].empty()) return {};
    return "[" + list(names[i], " ", [](const std::string& n) { return n; }) + "]";
}

// The tracks that the style gives, or the used `sizes` of the box
std::string tracks(const std::vector<GridTrack>& own, const GridLineNameList& names, const GridAutoRepeat& repeat, bool subgrid, const std::vector<float>* sizes, float font) {
    std::string out = subgrid && !sizes ? "subgrid" : "";
    const auto add = [&](const std::string& s) { if (!s.empty()) out += (out.empty() ? "" : " ") + s; };
    const size_t n = sizes ? sizes->size() : own.size(), repeated = sizes ? 0 : repeat.tracks.size();
    for (size_t i = 0; i < n; ++i) {
        if (repeated && i == repeat.at) {
            add(std::string("repeat(") + (repeat.fit ? "auto-fit, " : "auto-fill, ") + list(repeat.tracks, " ", [&](const GridTrack& t) { return track(t, font); }) + ")");
            i += repeated * repeat.count - 1;
            continue;
        }
        add(line_names(names, i));
        add(sizes ? px((*sizes)[i]) : track(own[i], font));
    }
    if (n) add(line_names(names, n));
    return out.empty() ? "none" : out;
}

std::string grid_line(const GridLine& l) {
    if (l.is_auto()) return "auto";
    std::string out = l.is_span() ? "span" : "";
    const auto add = [&](const std::string& s) { out += (out.empty() ? "" : " ") + s; };
    if (l.is_span() && (l.span != 1 || l.name.empty())) add(number(static_cast<float>(l.span)));
    if (l.is_line() && l.line != 0) add(number(static_cast<float>(l.line)));
    if (!l.name.empty()) add(l.name);
    return out;
}

// A line of names for each row, a dot where there is no area
std::string grid_areas(const GridAreas& areas) {
    std::vector<std::vector<std::string>> cells(static_cast<size_t>(areas.rows), std::vector<std::string>(static_cast<size_t>(areas.cols), "."));
    for (const auto& [name, r] : areas) {
        const size_t top = static_cast<size_t>(r.row_start - 1), left = static_cast<size_t>(r.col_start - 1);
        const size_t bottom = top + static_cast<size_t>(r.row_span), right = left + static_cast<size_t>(r.col_span);
        for (size_t y = top; y < bottom; ++y)
            for (size_t x = left; x < right; ++x) cells[y][x] = name;
    }
    if (cells.empty()) return "none";
    return list(cells, " ", [](const auto& row) { return "\"" + list(row, " ", [](const std::string& n) { return n; }) + "\""; });
}

// The longhands that background and mask have in common, by the name without its prefix
bool fill_text(const FillStyleRef& ref, bool mask, std::string_view name, float font, const std::function<std::string(std::string_view)>& absolute, std::string& out) {
    static const FillStyle none;
    const FillStyle& f = ref.p ? *ref.p : none;
    auto text = [&](const auto& items, const char* initial, auto fn) {
        out = list(items, ", ", fn);
        if (out.empty()) out = initial;
        return true;
    };
    const char* origin = mask ? "border-box" : "padding-box";
    if (name == "image") return text(f.images, "none", [&](const FillImage& i) { return image(i, font, absolute); });
    if (name == "size") return text(f.sizes, "auto", [&](const FillSize& s) { return size(s, font); });
    if (name == "repeat") return text(f.repeats, "repeat", repeat);
    if (name == "origin") return text(f.origins, origin, box);
    if (name == "clip") return text(f.clips, "border-box", box);
    if (name == "position-x") return text(f.pos_x, "0%", [&](const Length& l) { return length(l, font); });
    if (name == "position-y") return text(f.pos_y, "0%", [&](const Length& l) { return length(l, font); });
    if (name == "blend-mode") return text(f.blends, "normal", [](BlendMode m) { return std::string(kBlendModeNames[static_cast<size_t>(m)]); });
    if (name == "attachment") {
        static constexpr const char* kNames[] = {"scroll", "fixed", "local"};
        return text(f.attachments, "scroll", [](FillAttachment a) { return std::string(kNames[static_cast<size_t>(a)]); });
    }
    if (name == "composite") {
        static constexpr const char* kNames[] = {"add", "subtract", "intersect", "exclude"};
        return text(f.composites, "add", [](MaskComposite c) { return std::string(kNames[static_cast<size_t>(c)]); });
    }
    if (name == "mode") {
        static constexpr const char* kNames[] = {"match-source", "alpha", "luminance"};
        return text(f.modes, "match-source", [](MaskMode m) { return std::string(kNames[static_cast<size_t>(m)]); });
    }
    if (name != "position") return false;
    out.clear();
    for (size_t i = 0; i < std::max<size_t>(1, std::max(f.pos_x.size(), f.pos_y.size())); ++i)
        out += (i ? ", " : "") + length(FillStyle::at(f.pos_x, i, Length::pct(0.0f)), font) + " " + length(FillStyle::at(f.pos_y, i, Length::pct(0.0f)), font);
    return true;
}

std::string border_image(const BorderImage& b, std::string_view name, float font, const std::function<std::string(std::string_view)>& absolute) {
    const auto sides = [&](const std::array<Length, 4>& v) {
        const size_t n = v[3] != v[1] ? 4 : v[2] != v[0] ? 3 : v[1] != v[0] ? 2 : 1;
        std::string out;
        for (size_t i = 0; i < n; ++i) out += (i ? " " : "") + (v[i].unit == Length::Unit::Fr ? number(v[i].value) : length(v[i], font));
        return out;
    };
    static constexpr const char* kNames[] = {"stretch", "repeat", "round", "space"};
    const auto repeat = [&] {
        const std::string x = kNames[static_cast<size_t>(b.repeat_x)];
        return b.repeat_x == b.repeat_y ? x : x + " " + kNames[static_cast<size_t>(b.repeat_y)];
    };
    const std::string slice = sides(b.slice) + (b.fill ? " fill" : "");
    if (name == "-source") return image(b.source, font, absolute);
    if (name == "-slice") return slice;
    if (name == "-width") return sides(b.width);
    if (name == "-outset") return sides(b.outset);
    if (name == "-repeat") return repeat();
    if (!name.empty()) return {};
    if (!b.any()) return "none";
    return image(b.source, font, absolute) + " " + slice + " / " + sides(b.width) + " / " + sides(b.outset) + " " + repeat();
}

std::string filter(const FilterOp& op, const CssColor& current) {
    if (op.kind == FilterOp::Kind::Url) return "url(" + css_string_text(op.url) + ")";
    static constexpr const char* kNames[] = {"blur", "brightness", "contrast", "grayscale", "hue-rotate", "invert", "opacity", "saturate", "sepia", "drop-shadow"};
    const std::string name = std::string(kNames[static_cast<size_t>(op.kind)]) + "(";
    switch (op.kind) {
    case FilterOp::Kind::Blur: return name + px(op.amount) + ")";
    case FilterOp::Kind::HueRotate: return name + number(op.amount) + "deg)";
    case FilterOp::Kind::DropShadow:
        return name + css_color_text(op.current_color ? current : op.color) + " " + px(op.dx) + " " + px(op.dy) + " " + px(op.amount) + ")";
    default: return name + number(op.amount) + ")";
    }
}

std::string shape_step(const ShapeStep& s, float font) {
    using Kind = ShapeStep::Kind;
    using From = ShapeStep::From;
    static constexpr const char* kNames[] = {"move", "line", "hline", "vline", "curve", "smooth", "arc", "close"};
    const auto at = [&](const Length& l) { return length(l, font); };
    std::string out = kNames[static_cast<size_t>(s.kind)];
    if (s.kind == Kind::Close) return out;
    out += s.by ? " by " : " to ";
    if (s.kind == Kind::HLine || s.kind == Kind::VLine) return out + at(s.kind == Kind::HLine ? s.x : s.y);
    out += at(s.x) + " " + at(s.y);
    for (size_t i = 0; i < s.controls.size(); ++i) {
        const ShapeStep::Control& c = s.controls[i];
        out += (i ? " / " : " with ") + at(c.x) + " " + at(c.y);
        if (c.from != (s.by ? From::Start : From::Origin)) out += c.from == From::Start ? " from start" : c.from == From::End ? " from end" : " from origin";
    }
    if (s.kind != Kind::Arc) return out;
    out += " of " + at(s.rx) + (s.ry.is_auto() ? "" : " " + at(s.ry)) + (s.clockwise ? " cw" : "") + (s.large ? " large" : "");
    return s.angle == 0.0f ? out : out + " rotate " + number(s.angle) + "deg";
}

std::string clip_shape(const ClipPath& c, float font) {
    using Extent = ClipPath::Extent;
    auto at = [&](const Length& l) { return length(l, font); };
    auto radius = [&](const Length& r, Extent e) {
        static constexpr const char* kNames[] = {"closest-side", "farthest-side", "closest-corner", "farthest-corner"};
        return r.is_auto() ? std::string(kNames[static_cast<size_t>(e)]) : at(r);
    };
    const auto round = [&](std::string name, const std::string& radii) {
        const std::string place = c.placed ? "at " + at(c.cx) + " " + at(c.cy) : "";
        return std::move(name) + "(" + radii + (radii.empty() || place.empty() ? "" : " ") + place + ")";
    };
    const auto plain = [](const Length& r, Extent e) { return r.is_auto() && e == Extent::ClosestSide; };
    switch (c.kind) {
    case ClipPath::Kind::None: return "none";
    case ClipPath::Kind::Box: return "";
    case ClipPath::Kind::Url: return "url(" + css_string_text(c.path) + ")";
    case ClipPath::Kind::Inset: {
        const std::string sides[] = {at(c.inset_t), at(c.inset_r), at(c.inset_b), at(c.inset_l)};
        size_t n = 4;
        if (sides[3] == sides[1]) n = sides[2] != sides[0] ? 3 : sides[1] != sides[0] ? 2 : 1;
        std::string out = "inset(" + sides[0];
        for (size_t i = 1; i < n; ++i) out += " " + sides[i];
        if (c.inset_corners) {
            const CornerStyle& corners = *c.inset_corners.p;
            const auto axis = [&](const std::array<Length, 4>& l) {
                const size_t count = l[3] != l[1] ? 4 : l[2] != l[0] ? 3 : l[1] != l[0] ? 2 : 1;
                std::string text = at(l[0]);
                for (size_t i = 1; i < count; ++i) text += " " + at(l[i]);
                return text;
            };
            out += " round " + axis(corners.x) + (corners.x == corners.y ? "" : " / " + axis(corners.y));
        }
        return out + ")";
    }
    case ClipPath::Kind::Path: return std::string("path(") + (c.even_odd ? "evenodd, " : "") + "\"" + c.path + "\")";
    case ClipPath::Kind::Circle: return round("circle", plain(c.rx, c.extent_x) ? "" : radius(c.rx, c.extent_x));
    case ClipPath::Kind::Ellipse: return round("ellipse", plain(c.rx, c.extent_x) && plain(c.ry, c.extent_y) ? "" : radius(c.rx, c.extent_x) + " " + radius(c.ry, c.extent_y));
    case ClipPath::Kind::Polygon:
        return std::string("polygon(") + (c.even_odd ? "evenodd, " : "") + list(c.points, ", ", [&](const auto& p) { return at(p.first) + " " + at(p.second); }) + ")";
    case ClipPath::Kind::Shape: {
        std::string out = std::string("shape(") + (c.even_odd ? "evenodd " : "") + "from " + at(c.steps[0].x) + " " + at(c.steps[0].y);
        for (size_t i = 1; i < c.steps.size(); ++i) out += ", " + shape_step(c.steps[i], font);
        return out + ")";
    }
    }
    return "none";
}

std::string clip_path(const ClipPath& c, float font) {
    static constexpr const char* kBoxes[] = {"border-box", "padding-box", "content-box", "margin-box", "fill-box", "stroke-box", "view-box"};
    const std::string shape = clip_shape(c, font), box = kBoxes[static_cast<size_t>(c.box)];
    if (shape.empty()) return box;
    return c.box == ClipPath::Box::Border || c.kind == ClipPath::Kind::None ? shape : shape + " " + box;
}

const char* style_name(BorderStyle s) {
    static constexpr const char* kNames[] = {"none", "hidden", "solid", "dashed", "dotted", "double", "groove", "ridge", "inset", "outset", "auto"};
    return kNames[static_cast<size_t>(s)];
}

// Values that are one keyword, a number or a length of the style
std::string plain_text(const ComputedStyle& st, std::string_view prop) {
    const float font = st.font_size;
    if (prop == "border-top-style") return style_name(st.border_top_style);
    if (prop == "border-right-style") return style_name(st.border_right_style);
    if (prop == "border-bottom-style") return style_name(st.border_bottom_style);
    if (prop == "border-left-style") return style_name(st.border_left_style);
    if (prop == "outline-style") return style_name(st.outline_style);
    if (prop == "outline-width") return px(st.outline_width);
    if (prop == "outline-color") return css_color_text(st.outline_color);
    if (prop == "outline-offset") return px(st.outline_offset);
    if (prop == "text-overflow") return st.text_ellipsis ? "ellipsis" : "clip";
    if (prop == "writing-mode") {
        static constexpr const char* kNames[] = {"horizontal-tb", "vertical-rl", "vertical-lr"};
        return kNames[static_cast<size_t>(st.writing_mode)];
    }
    if (prop == "translate") {
        if (st.own_translate.empty()) return "none";
        const TransformOp& op = st.own_translate[0];
        const std::string y = length(op.ty, font);
        return length(op.tx, font) + (op.v[2] != 0.0f ? " " + y + " " + px(op.v[2]) : y == "0px" ? "" : " " + y);
    }
    if (prop == "rotate") {
        if (st.own_rotate.empty()) return "none";
        const TransformOp& op = st.own_rotate[0];
        const float* v = op.v;
        if (op.kind == TransformOp::Kind::Rotate) {
            const bool turned = op.form == TransformOp::Form::Solid; // an axis that is not the usual one
            return (turned ? "0 0 " + number(v[1]) + " " : "") + number(v[turned ? 2 : 0] * 57.29577951308232f) + "deg";
        }
        const std::string angle = number(v[3] * 57.29577951308232f) + "deg";
        if (v[2] == 0.0f && (v[0] == 0.0f || v[1] == 0.0f) && v[0] + v[1] > 0.0f) return (v[0] > 0.0f ? "x " : "y ") + angle;
        return number(v[0]) + " " + number(v[1]) + " " + number(v[2]) + " " + angle;
    }
    if (prop == "transform-style") return st.preserve_3d ? "preserve-3d" : "flat";
    if (prop == "backface-visibility") return st.backface_hidden ? "hidden" : "visible";
    if (prop == "perspective") return st.perspective < 0.0f ? "none" : px(st.perspective);
    if (prop == "scale") {
        if (st.own_scale.empty()) return "none";
        const float x = st.own_scale[0].v[0], y = st.own_scale[0].v[1];
        const float z = st.own_scale[0].v[2];
        return number(x) + (z != 1.0f ? " " + number(y) + " " + number(z) : x == y ? "" : " " + number(y));
    }
    if (prop == "mix-blend-mode") return std::string(kBlendModeNames[static_cast<size_t>(st.mix_blend_mode)]);
    if (prop == "scrollbar-color") return st.scrollbar_colors ? css_color_text(st.scrollbar_colors->thumb) + " " + css_color_text(st.scrollbar_colors->track) : "auto";
    if (prop == "field-sizing") return st.field_by_content ? "content" : "fixed";
    if (prop == "empty-cells") return st.hide_empty_cells ? "hide" : "show";
    if (prop == "resize") return std::string(kResizeNames[static_cast<size_t>(st.resize)]);
    if (prop == "scrollbar-gutter") {
        static constexpr const char* kNames[] = {"auto", "stable", "stable both-edges"};
        return kNames[static_cast<size_t>(st.scrollbar_gutter)];
    }
    if (prop == "clear") {
        static constexpr const char* kNames[] = {"none", "left", "right", "both"};
        return kNames[static_cast<size_t>(st.clear_mode)];
    }
    if (prop == "table-layout") return st.table_layout_fixed ? "fixed" : "auto";
    if (prop == "column-count") return st.column_count > 0 ? number(static_cast<float>(st.column_count)) : "auto";
    if (prop == "column-width") return length(st.column_width, font);
    if (prop == "column-rule-width") return px(st.column_rule_style == BorderStyle::None || st.column_rule_style == BorderStyle::Hidden ? 0.0f : st.column_rule_width);
    if (prop == "column-rule-style") return style_name(st.column_rule_style);
    if (prop == "column-rule-color") return css_color_text(st.column_rule_color_set ? st.column_rule_color : st.color);
    if (prop == "column-span") return st.column_span_all ? "all" : "none";
    if (prop == "line-clamp") return st.line_clamp > 0 ? std::to_string(st.line_clamp) : "none";
    if (prop == "text-fill-color") return css_color_text(st.color);
    if (prop == "list-style-position") return st.list_style_inside ? "inside" : "outside";
    const auto words = [](const auto& names, uint32_t bits) {
        std::string out;
        for (size_t i = 0; i < std::size(names); ++i)
            if (bits >> i & 1u) out += (out.empty() ? "" : " ") + std::string(names[i].name);
        return out.empty() ? "normal" : out;
    };
    if (prop == "font-variant-ligatures") return st.font_ligatures == kNoLigatures ? "none" : words(kFontLigatures, st.font_ligatures);
    if (prop == "font-variant-numeric") return words(kFontNumeric, st.font_numeric);
    if (prop == "font-variant-east-asian") return words(kFontEastAsian, st.font_east_asian);
    if (prop == "font-variant-caps") return std::string(kFontCapsNames[static_cast<size_t>(st.font_caps)]);
    if (prop == "font-kerning") {
        static constexpr const char* kNames[] = {"auto", "normal", "none"};
        return kNames[static_cast<size_t>(st.font_kerning)];
    }
    if (prop == "font-stretch") return number(st.font_axes.get().stretch) + "%";
    if (prop == "font-variation-settings") return font_variations_text(st.font_axes.get().settings);
    if (prop == "font-optical-sizing") return st.font_axes.get().optical ? "auto" : "none";
    if (prop == "font-synthesis") return font_synthesis_text(st.no_synthesis);
    if (prop == "font-synthesis-weight") return st.no_synthesis & kSynthWeight ? "none" : "auto";
    if (prop == "font-synthesis-style") return st.no_synthesis & kSynthStyle ? "none" : "auto";
    if (prop == "font-synthesis-small-caps") return st.no_synthesis & kSynthSmallCaps ? "none" : "auto";
    if (prop == "word-break") {
        static constexpr const char* kNames[] = {"normal", "keep-all", "break-all", "break-word"};
        return kNames[static_cast<size_t>(st.word_break)];
    }
    if (prop == "overflow-wrap") {
        static constexpr const char* kNames[] = {"normal", "break-word", "anywhere"};
        return kNames[static_cast<size_t>(st.overflow_wrap)];
    }
    if (prop == "text-align-last") {
        static constexpr const char* kNames[] = {"left", "center", "right", "justify", "auto", "start", "end"};
        return kNames[static_cast<size_t>(st.text_align_last)];
    }
    if (prop == "unicode-bidi") {
        static constexpr const char* kNames[] = {"normal", "embed", "isolate", "bidi-override", "isolate-override", "plaintext"};
        return kNames[static_cast<size_t>(st.unicode_bidi)];
    }
    if (prop == "white-space-collapse") {
        const bool keep = st.white_space == WhiteSpace::Pre || st.white_space == WhiteSpace::PreWrap;
        return keep ? "preserve" : st.white_space == WhiteSpace::PreLine ? "preserve-breaks" : "collapse";
    }
    if (prop == "text-wrap-mode") return st.white_space == WhiteSpace::Pre || st.white_space == WhiteSpace::NoWrap ? "nowrap" : "wrap";
    if (prop == "hyphens") return st.hyphens == Hyphens::None ? "none" : st.hyphens == Hyphens::Auto ? "auto" : "manual";
    if (prop == "hyphenate-character") return st.hyphen ? css_string_text(*st.hyphen) : "auto";
    if (prop == "position-try-order") return std::string(kTryOrders[static_cast<size_t>(st.anchor ? st.anchor->order : TryOrder::Normal)]);
    if (prop == "anchor-name" || prop == "anchor-scope" || prop == "position-anchor" || prop == "position-area" || prop == "position-try-fallbacks") {
        static const AnchorStyle initial;
        const AnchorStyle& a = st.anchor ? *st.anchor : initial;
        if (prop == "position-anchor") return a.target.empty() ? "auto" : a.target;
        if (prop == "position-area") return a.area.empty() ? "none" : a.area;
        if (prop == "anchor-scope" && a.scope_all) return "all";
        const std::vector<std::string>& names = prop == "anchor-name" ? a.names : prop == "anchor-scope" ? a.scope : a.tries;
        return names.empty() ? "none" : list(names, ", ", [](const std::string& s) { return s; });
    }
    if (prop == "quotes") return !st.quotes ? "auto" : st.quotes->empty() ? "none" : list(*st.quotes, " ", [](const std::string& q) { return css_string_text(q); });
    if (prop == "counter-reset" || prop == "counter-increment" || prop == "counter-set") {
        const auto& counters = prop == "counter-reset" ? st.counters->reset : prop == "counter-set" ? st.counters->set : st.counters->increment;
        return counters.empty() ? "none" : list(counters, " ", [](const auto& c) { return c.first + " " + std::to_string(c.second); });
    }
    if (prop == "grid-auto-flow") return st.grid->auto_flow_col ? (st.grid->auto_flow_dense ? "column dense" : "column") : st.grid->auto_flow_dense ? "dense" : "row";
    if (prop == "grid-auto-rows" || prop == "grid-auto-columns") {
        const auto& sizes = prop == "grid-auto-rows" ? st.grid->auto_rows : st.grid->auto_cols;
        return sizes.empty() ? "auto" : list(sizes, " ", [&](const GridTrack& t) { return track(t, font); });
    }
    if (prop == "grid-template-areas") return grid_areas(st.grid->areas);
    if (prop == "grid-row-start") return grid_line(st.grid->row_start);
    if (prop == "grid-row-end") return grid_line(st.grid->row_end);
    if (prop == "grid-column-start") return grid_line(st.grid->col_start);
    if (prop == "grid-column-end") return grid_line(st.grid->col_end);
    if (prop == "fill") return st.svg_fill_current ? css_color_text(st.color) : st.svg_fill.transparent() ? "none" : css_color_text(st.svg_fill);
    return {};
}

} // namespace

std::string css_px_text(float v) { return px(v); }

std::string unzoomed_text(std::string_view text, float zoom) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        size_t end = i + 1;
        float v = 0.0f;
        if (text[i] == '"') {
            while (end < text.size() && text[end] != '"') end += text[end] == '\\' ? 2 : 1;
            end = std::min(end + 1, text.size());
        } else if (is_ascii_alpha(text[i]) || text[i] == '#') { // names may contain digits
            while (end < text.size() && (is_ascii_alpha(text[end]) || is_ascii_digit(text[end]) || text[end] == '-')) ++end;
        } else if (const size_t n = scan_css_number(text.substr(i), v); n > 0) {
            end = i + n;
            if (text.substr(end, 2) == "px") {
                out += px(v / zoom);
                i = end + 2;
                continue;
            }
        }
        out += text.substr(i, end - i);
        i = end;
    }
    return out;
}

std::string css_color_text(const CssColor& c) {
    if (const color_detail::Tone* const t = c.exact()) {
        using color_detail::Space;
        const auto part = [&](int i, double v) { // at most six digits, without an exponent
            if (t->none & (1u << i)) return std::string("none");
            if (std::fabs(v) < 5e-7) return std::string("0");
            char buf[40];
            std::snprintf(buf, sizeof buf, std::fabs(v) < 1e-4 ? "%.6f" : "%.6g", v);
            std::string s = buf;
            if (std::fabs(v) < 1e-4) s.erase(s.find_last_not_of('0') + 1);
            return s;
        };
        const bool own = t->space == Space::Lab || t->space == Space::Lch || t->space == Space::Oklab || t->space == Space::Oklch;
        std::string out = own ? std::string(color_detail::space_name(t->space)) + "(" : std::string("color(") + color_detail::space_name(t->space) + " ";
        out += part(0, t->v[0]) + " " + part(1, t->v[1]) + " " + part(2, t->v[2]);
        return out + (t->alpha < 1.0 || (t->none & 8u) ? " / " + part(3, t->alpha) + ")" : ")");
    }
    std::string out = (c.a == 255 ? "rgb(" : "rgba(") + std::to_string(c.r) + ", " + std::to_string(c.g) + ", " + std::to_string(c.b);
    if (c.a == 255) return out + ")";
    // CSS Color 4 15.2: two decimals if they stand for the same byte
    const double alpha = c.a / 255.0, two = std::round(alpha * 100.0) / 100.0;
    char buf[16];
    std::snprintf(buf, sizeof buf, "%.3g", std::lround(two * 255.0) == c.a ? two : std::round(alpha * 1000.0) / 1000.0);
    return out + ", " + buf + ")";
}

std::string computed_length_text(const Length& l, float font, float root, float vw, float vh) { return length(l, font, root, vw, vh); }

std::string grid_tracks_text(const ComputedStyle& st, bool rows, const std::vector<float>* sizes) {
    return rows ? tracks(st.grid->rows, st.grid->row_lines, st.grid->rows_repeat, st.grid->subgrid_rows, sizes, st.font_size)
                : tracks(st.grid->cols, st.grid->col_lines, st.grid->cols_repeat, st.grid->subgrid_cols, sizes, st.font_size);
}

static std::string with_absolute_urls(const std::string& text, const std::function<std::string(std::string_view)>& absolute) {
    std::string out;
    size_t from = 0;
    for (size_t at; (at = text.find("url(\"", from)) != std::string::npos;) {
        std::string url;
        size_t i = at + 5;
        for (; i < text.size() && text[i] != '"'; ++i) url += text[i] == '\\' && i + 1 < text.size() ? text[++i] : text[i];
        out += text.substr(from, at + 4 - from) + quoted(absolute(url));
        from = std::min(i + 1, text.size());
    }
    return out + text.substr(from);
}

std::string_view display_name(Display d) {
    switch (d) {
    case Display::None: return "none";
    case Display::Contents: return "contents";
    case Display::Block: return "block";
    case Display::Inline: return "inline";
    case Display::InlineBlock: return "inline-block";
    case Display::Flex: return "flex";
    case Display::InlineFlex: return "inline-flex";
    case Display::Grid: return "grid";
    case Display::InlineGrid: return "inline-grid";
    case Display::Table: return "table";
    case Display::TableRow: return "table-row";
    case Display::TableCell: return "table-cell";
    case Display::TableRowGroup: return "table-row-group";
    case Display::TableCaption: return "table-caption";
    case Display::TableColumn: return "table-column";
    case Display::ListItem: return "list-item";
    }
    return {};
}

std::string gradient_text(const CssGradient& g, float font) { return gradient_of(g, font); }

bool painted_property_text(const ComputedStyle& st, std::string_view prop, const Rect* box, const std::function<std::string(std::string_view)>& absolute, std::string& out) {
    const float font = st.font_size;
    if (prop == "list-style-image") {
        const auto& own = st.list_image;
        out = !own ? "none" : own->fill ? gradient_of(own->fill->images[0].gradient, font) : "url(" + quoted(absolute(own->url)) + ")";
        return true;
    }
    if (const bool fill = prop == "fill"; fill || is_svg_property(prop)) {
        const std::string* value = st.svg.find(prop);
        if (value || !fill) {
            out = value ? *value : std::string(svg_initial_value(prop));
            if (prop == "cursor") out = with_absolute_urls(out, absolute);
            if (const size_t at = out.size() >= 12 ? out.size() - 12 : 0; std::string_view(out).substr(at) == "currentcolor") out.replace(at, 12, css_color_text(st.color));
            return true;
        }
    }
    if (prop == "marker") {
        const std::string* a = st.svg.find("marker-start");
        const std::string* b = st.svg.find("marker-mid");
        const std::string* c = st.svg.find("marker-end");
        const auto same = [](const std::string* x, const std::string* y) { return x == y || (x && y && *x == *y); };
        out = !same(a, b) || !same(a, c) ? "" : a ? *a : "none";
        return true;
    }
    for (std::string_view prefix : {"-webkit-", "-moz-"}) if (prop.substr(0, prefix.size()) == prefix) prop.remove_prefix(prefix.size());
    if (prop.substr(0, 11) == "background-") return fill_text(st.bg, false, prop.substr(11), font, absolute, out);
    if (prop.substr(0, 5) == "mask-") return fill_text(st.mask, true, prop.substr(5), font, absolute, out);
    if (prop.substr(0, 12) == "border-image") {
        out = border_image(st.border_image.get(), prop.substr(12), font, absolute);
        return !out.empty();
    }
    if (prop == "box-shadow") {
        out = list(st.shadows, ", ", [](const BoxShadow& s) {
            return css_color_text(s.color) + " " + px(s.offset_x) + " " + px(s.offset_y) + " " + px(s.blur) + " " + px(s.spread) + (s.inset ? " inset" : "");
        });
    } else if (prop == "color-scheme") {
        out = st.color_scheme ? *st.color_scheme : "normal";
    } else if (prop == "text-shadow") {
        out = !st.text_ink ? "" : list(st.text_ink->shadows, ", ", [&](const TextInk::Shadow& s) {
            return css_color_text(s.color.value_or(st.color)) + " " + px(s.x) + " " + px(s.y) + " " + px(s.blur);
        });
    } else if (prop == "text-fill-color") {
        out = css_color_text(st.text_ink ? st.text_ink->fill.value_or(st.color) : st.color);
    } else if (prop.substr(0, 11) == "text-stroke") {
        const std::string width = px(st.text_ink ? st.text_ink->stroke : 0.0f), color = css_color_text(st.text_ink ? st.text_ink->stroke_color.value_or(st.color) : st.color);
        out = prop == "text-stroke-width" ? width : prop == "text-stroke-color" ? color : width + " " + color;
    } else if (prop == "filter" || prop == "backdrop-filter") {
        const auto& filters = prop == "filter" ? st.filters : st.backdrop_filters;
        if (filters) out = list(*filters, " ", [&](const FilterOp& op) { return filter(op, st.color); });
        else out.clear();
    } else if (prop == "clip-path") out = clip_path(*st.clip_path, font);
    else if (prop == "object-fit") {
        static constexpr const char* kNames[] = {"fill", "cover", "contain", "none", "scale-down"};
        out = kNames[static_cast<size_t>(st.object_fit)];
    } else if (prop == "object-position") out = length(st.object_x, font) + " " + length(st.object_y, font);
    else if (prop == "transform-origin" || prop == "perspective-origin") {
        const bool own = prop == "transform-origin";
        const Length &x = own ? st.transform_origin_x : st.perspective_origin_x, &y = own ? st.transform_origin_y : st.perspective_origin_y;
        if (box) out = px(x.resolve(box->w, font, 16.0f, box->w, box->h)) + " " + px(y.resolve(box->h, font, 16.0f, box->w, box->h));
        else out = length(x, font) + " " + length(y, font);
        if (own && st.transform_origin_z != 0.0f) out += " " + px(st.transform_origin_z);
    }
    else if (prop == "word-spacing") out = px(st.word_spacing);
    else if (prop == "letter-spacing") out = st.letter_spacing == 0.0f ? "normal" : px(st.letter_spacing);
    else if (prop == "font-family") {
        if (st.font_families && !st.font_families->text.empty()) {
            out = st.font_families->text;
            return true;
        }
        const char* generic = st.font_family == FontFamily::Serif ? "serif" : st.font_family == FontFamily::Mono ? "monospace" : "sans-serif";
        out = !st.font_families ? generic : list(st.font_families->names, ", ", [](const std::string& n) { return n.find(' ') == std::string::npos ? n : quoted(n); });
        if (st.font_families && st.font_families->generic) out += std::string(", ") + generic;
    } else {
        out = plain_text(st, prop);
        return !out.empty();
    }
    if (out.empty()) out = "none";
    return true;
}

std::string font_variations_text(const std::vector<std::pair<uint32_t, float>>& settings) {
    if (settings.empty()) return "normal";
    std::string out;
    for (const auto& [tag, v] : settings) {
        out += out.empty() ? "\"" : ", \"";
        for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>(tag >> shift & 0xFF);
        out += "\" " + number(v);
    }
    return out;
}

} // namespace brwsr
