// Values of the properties of CSS Anchor Positioning 1
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/anchor.h"

#include "core/str.h"
#include "css/style.h"

#include <algorithm>
#include <utility>

namespace brwsr {
namespace {

enum class Axis : uint8_t { X, Y, Block, Inline, Start, Both }; // Start: of the axis that its place gives

struct AreaWord {
    Axis axis = Axis::Both;
    uint8_t from = 0, to = 2;
    bool logical = false; // a start and end, which depend on the direction
};

// [span-][x|y|block|inline-][self-]start and the like, or a side
bool area_word(std::string_view word, AreaWord& out) {
    if (word == "center") return out = {Axis::Both, 1, 1}, true;
    if (word == "span-all") return out = {Axis::Both, 0, 2}, true;
    const auto cut = [&](std::string_view prefix) {
        const bool has = word.starts_with(prefix);
        if (has) word.remove_prefix(prefix.size());
        return has;
    };
    const bool span = cut("span-");
    bool end = false;
    if (word == "left" || word == "right") end = word == "right", out = {Axis::X};
    else if (word == "top" || word == "bottom") end = word == "bottom", out = {Axis::Y};
    else {
        bool self = cut("self-");
        const Axis axis = cut("x-") ? Axis::X : cut("y-") ? Axis::Y : cut("block-") ? Axis::Block : cut("inline-") ? Axis::Inline : Axis::Start;
        if (axis == Axis::X || axis == Axis::Y) {
            if (self) return false;
            cut("self-");
        }
        if (word != "start" && word != "end") return false;
        end = word == "end";
        out = {axis, 0, 2, true};
    }
    out.from = span ? (end ? 1 : 0) : end ? 2 : 0;
    out.to = span ? (end ? 2 : 1) : end ? 2 : 0;
    return true;
}

std::vector<std::string_view> words_of(std::string_view v) {
    std::vector<std::string_view> out;
    for (size_t at = 0; at < v.size();) {
        while (at < v.size() && is_ascii_space(v[at])) ++at;
        const size_t from = at;
        while (at < v.size() && !is_ascii_space(v[at])) ++at;
        if (at > from) out.push_back(v.substr(from, at - from));
    }
    return out;
}

size_t call_at(std::string_view v, size_t from, size_t& name) {
    for (size_t at = from; (at = v.find('(', at)) != std::string_view::npos; ++at) {
        for (const std::string_view f : {"anchor", "anchor-size"}) {
            if (at < f.size() + from || !ascii_ieq(v.substr(at - f.size(), f.size()), f)) continue;
            if (at > f.size() && (is_ascii_alpha(v[at - f.size() - 1]) || is_ascii_digit(v[at - f.size() - 1]) || v[at - f.size() - 1] == '-' || v[at - f.size() - 1] == '_')) continue;
            name = f.size();
            return at - f.size();
        }
    }
    return std::string_view::npos;
}

} // namespace

bool AnchorStyle::places() const {
    return !area.empty() || center_x || center_y || std::any_of(values.begin(), values.end(), [](const std::string& v) { return !v.empty(); });
}

bool AnchorStyle::operator==(const AnchorStyle& o) const {
    const auto same = [](const auto& a, const auto& b) { return a == b || (a && b && *a == *b); }; // made anew by each restyle
    return names == o.names && scope == o.scope && scope_all == o.scope_all && center_x == o.center_x && center_y == o.center_y && target == o.target && area == o.area &&
           tries == o.tries && order == o.order && tried == o.tried && values == o.values && std::equal(rules.begin(), rules.end(), o.rules.begin(), o.rules.end(), same);
}

PositionTry::PositionTry(const ComputedStyle& s)
    : left(s.left), right(s.right), top(s.top), bottom(s.bottom), width(s.width), height(s.height), min_width(s.min_width), max_width(s.max_width),
      min_height(s.min_height), max_height(s.max_height), margin(s.margin), align_self(s.align_self), justify_self(s.justify_self) {
    if (s.anchor) anchor = *s.anchor;
    anchor.rules.clear();
    anchor.tried = true;
}

void PositionTry::apply(ComputedStyle& s) const {
    s.left = left, s.right = right, s.top = top, s.bottom = bottom;
    s.width = width, s.height = height, s.min_width = min_width, s.max_width = max_width, s.min_height = min_height, s.max_height = max_height;
    s.margin = margin;
    s.align_self = align_self, s.justify_self = justify_self;
    s.anchor = std::make_shared<const AnchorStyle>(anchor);
}

std::string_view try_name(std::string_view fallback) {
    const size_t at = fallback.starts_with("--") ? 0 : fallback.find(" --") + 1; // 0 without one
    if (at == 0 && !fallback.starts_with("--")) return {};
    return fallback.substr(at, std::min(fallback.find(' ', at), fallback.size()) - at);
}

bool try_flips(std::string_view text, std::string_view word) {
    for (size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1))
        if ((at == 0 || text[at - 1] == ' ') && (at + word.size() == text.size() || text[at + word.size()] == ' ')) return true;
    return false;
}

namespace {

// `text` with another word for the place of each start and end
std::string flipped_words(std::string_view text, std::initializer_list<std::pair<std::string_view, std::string_view>> names) {
    for (const auto& [a, b] : names) {
        if (text.ends_with(a)) return std::string(text.substr(0, text.size() - a.size())).append(b);
        if (text.ends_with(b)) return std::string(text.substr(0, text.size() - b.size())).append(a);
    }
    return std::string(text);
}

std::string flipped_area(std::string_view area, bool across, bool down) {
    const auto words = words_of(area);
    AreaWord w[2];
    for (size_t i = 0; i < words.size() && i < 2; ++i) area_word(words[i], w[i]);
    std::string out[2];
    for (size_t i = 0; i < words.size() && i < 2; ++i) {
        // start and end alone are of the block axis first
        const bool x = w[i].axis == Axis::X || w[i].axis == Axis::Inline || (w[i].axis == Axis::Start && i == 1);
        const bool y = w[i].axis == Axis::Y || w[i].axis == Axis::Block || (w[i].axis == Axis::Start && i == 0);
        out[i] = (x && across) || (y && down) ? flipped_words(words[i], {{"left", "right"}, {"top", "bottom"}, {"start", "end"}}) : std::string(words[i]);
    }
    if (words.size() == 1 && w[0].axis == Axis::Start && across != down) { // one word for both axes
        const std::string other = flipped_words(words[0], {{"start", "end"}});
        return across ? std::string(words[0]) + " " + other : other + " " + std::string(words[0]);
    }
    return words.size() > 1 ? position_area_text(out[0] + " " + out[1]) : out[0];
}

// The calls in an inset, for the opposite inset
std::string flipped_calls(std::string_view value) {
    return replace_anchor_calls(value, [](const AnchorCall& call) {
        std::string side = flipped_words(ascii_lower(call.side), {{"left", "right"}, {"top", "bottom"}, {"start", "end"}});
        if (float v = 0.0f; !call.size && side.size() > 1 && side.back() == '%' && parse_float(side.substr(0, side.size() - 1), v)) side = std::to_string(100.0f - v) + "%";
        if (call.size) side = call.side;
        std::string out = call.size ? "anchor-size(" : "anchor(";
        out.append(call.name).append(call.name.empty() || side.empty() ? "" : " ").append(side);
        if (!call.fallback.empty()) out.append(", ").append(has_anchor_call(call.fallback) ? flipped_calls(call.fallback) : std::string(call.fallback));
        return out + ")";
    });
}

AlignItems flipped_self(AlignItems v) {
    using A = AlignItems;
    constexpr std::pair<A, A> kPairs[] = {{A::Start, A::End}, {A::FlexStart, A::FlexEnd}, {A::SelfStart, A::SelfEnd}, {A::Left, A::Right}};
    for (const auto& [a, b] : kPairs) {
        const A to = plain_align(v) == a ? b : plain_align(v) == b ? a : A::Auto;
        if (to != A::Auto) return is_safe_align(v) ? safe_align(to) : is_unsafe_align(v) ? unsafe_align(to) : to;
    }
    return v;
}

} // namespace

void flip_position(ComputedStyle& s, bool across, bool down) {
    if (across) std::swap(s.left, s.right), std::swap(s.margin.left, s.margin.right), s.justify_self = flipped_self(s.justify_self);
    if (down) std::swap(s.top, s.bottom), std::swap(s.margin.top, s.margin.bottom), s.align_self = flipped_self(s.align_self);
    if (!s.anchor || !(across || down)) return;
    AnchorStyle a = *s.anchor;
    a.area = flipped_area(a.area, across, down);
    const auto swap = [&](AnchorSlot x, AnchorSlot y) {
        std::string &from = a.values[static_cast<size_t>(x)], &to = a.values[static_cast<size_t>(y)];
        from = flipped_calls(from), to = flipped_calls(to);
        from.swap(to);
    };
    if (across) swap(AnchorSlot::Left, AnchorSlot::Right);
    if (down) swap(AnchorSlot::Top, AnchorSlot::Bottom);
    s.anchor = std::make_shared<const AnchorStyle>(std::move(a));
}

bool has_anchor_call(std::string_view value) {
    size_t name = 0;
    return call_at(value, 0, name) != std::string_view::npos;
}

std::string replace_anchor_calls(std::string_view value, const std::function<std::string(const AnchorCall&)>& of) {
    std::string out;
    size_t from = 0, name = 0;
    for (size_t at; (at = call_at(value, from, name)) != std::string_view::npos;) {
        size_t end = at + name + 1;
        for (int depth = 1; end < value.size() && depth; ++end) depth += value[end] == '(' ? 1 : value[end] == ')' ? -1 : 0;
        AnchorCall call;
        call.size = name > 6;
        const std::string_view inner = value.substr(at + name + 1, end - at - name - 2);
        const size_t comma = inner.find(',');
        if (comma != std::string_view::npos) call.fallback = trim_view(inner.substr(comma + 1));
        for (const std::string_view word : words_of(inner.substr(0, comma))) (word.starts_with("--") ? call.name : call.side) = word;
        std::string text = of(call);
        if (text.empty() && !call.fallback.empty()) text = replace_anchor_calls(call.fallback, of);
        if (text.empty()) return {};
        out.append(value.substr(from, at - from)).append(text);
        from = end;
    }
    return out.append(value.substr(from));
}

std::string position_area_text(std::string_view value) {
    const std::string lower = ascii_lower(value);
    const auto words = words_of(lower);
    AreaWord a, b;
    if (words.empty() || words.size() > 2 || !area_word(words[0], a)) return {};
    if (words.size() == 1) return std::string(words[0]);
    if (!area_word(words[1], b)) return {};
    std::string_view first = words[0], second = words[1];
    const auto physical = [](Axis x) { return x == Axis::X || x == Axis::Y; };
    const auto logical = [](Axis x) { return x == Axis::Block || x == Axis::Inline; };
    const auto second_axis = [](Axis x) { return x == Axis::Y || x == Axis::Inline; };
    if ((a.axis == b.axis && a.axis != Axis::Both && a.axis != Axis::Start) || (physical(a.axis) && !physical(b.axis) && b.axis != Axis::Both) ||
        (logical(a.axis) && !logical(b.axis) && b.axis != Axis::Both) || (a.axis == Axis::Start && b.axis != Axis::Start && b.axis != Axis::Both)) return {};
    if (second_axis(a.axis) || (!second_axis(b.axis) && (physical(b.axis) || logical(b.axis)))) std::swap(first, second), std::swap(a, b);
    if (first == second) return std::string(first);
    if (second == "span-all" && a.axis != Axis::Both && a.axis != Axis::Start) return std::string(first);
    if (first == "span-all" && b.axis != Axis::Both && b.axis != Axis::Start) return std::string(second);
    return std::string(first) + " " + std::string(second);
}

AreaTracks area_tracks(std::string_view area, bool rtl) {
    AreaTracks out;
    const auto words = words_of(area);
    AreaWord w[2];
    if (words.empty() || !area_word(words[0], w[0])) return out;
    if (words.size() < 2) w[1] = w[0].axis == Axis::Both || w[0].axis == Axis::Start ? w[0] : AreaWord{};
    else if (!area_word(words[1], w[1])) return out;
    const auto known = [](Axis x) { return x != Axis::Both && x != Axis::Start; };
    const auto across = [](Axis x) { return x == Axis::X || x == Axis::Inline; };
    // Without a word for an axis the block axis is first
    const size_t x = known(w[0].axis) ? (across(w[0].axis) ? 0 : 1) : known(w[1].axis) ? (across(w[1].axis) ? 1 : 0) : 1;
    AreaWord& h = w[x];
    const AreaWord& v = w[1 - x];
    if (h.logical && rtl) h.from = static_cast<uint8_t>(2 - std::exchange(h.to, static_cast<uint8_t>(2 - h.from)));
    out.left = h.from, out.right = h.to, out.top = v.from, out.bottom = v.to;
    return out;
}

} // namespace brwsr
