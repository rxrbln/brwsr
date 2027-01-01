// Values of scroll-driven animations (Scroll-driven Animations 1)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/text.h"
#include "css/style.h"

#include <algorithm>

namespace brwsr {

namespace {

constexpr std::string_view kAxes[] = {"block", "inline", "x", "y"};
constexpr std::string_view kScrollers[] = {"nearest", "root", "self"};
constexpr std::string_view kRanges[] = {"normal", "", "cover", "contain", "entry", "exit", "entry-crossing", "exit-crossing"};

template <typename E, size_t N>
bool keyword(std::string_view s, const std::string_view (&names)[N], E& out) {
    const auto it = std::find_if(std::begin(names), std::end(names), [&](std::string_view n) { return ascii_ieq(s, n); });
    if (it == std::end(names) || s.empty()) return false;
    out = static_cast<E>(it - std::begin(names));
    return true;
}

// One or two lengths or `auto`, from the words at `i` on
bool take_inset(const std::vector<std::string_view>& words, size_t& i, Length& start, Length& end) {
    const auto take = [&](Length& to) { return i < words.size() && parse_css_length(words[i], to) && ++i; };
    if (!take(start)) return false;
    if (!take(end)) end = start;
    return true;
}

bool parse_use(std::string_view s, TimelineUse& out) {
    using Kind = TimelineUse::Kind;
    out = {};
    if (ascii_ieq(s, "auto")) return true;
    if (ascii_ieq(s, "none")) return out.kind = Kind::None, true;
    if (s.starts_with("--")) return out.kind = Kind::Named, out.name = s, true;
    out.kind = ascii_istarts_with(s, "scroll(") ? Kind::Scroll : ascii_istarts_with(s, "view(") ? Kind::View : Kind::None;
    if (out.kind == Kind::None || s.back() != ')') return false;
    const size_t open = s.find('(') + 1;
    const auto words = split_items(s.substr(open, s.size() - open - 1), ' ');
    for (size_t i = 0; i < words.size();) {
        if (keyword(words[i], kAxes, out.axis) || (out.kind == Kind::Scroll && keyword(words[i], kScrollers, out.scroller))) ++i;
        else if (out.kind != Kind::View || !take_inset(words, i, out.inset_start, out.inset_end)) return false;
    }
    return true;
}

bool take_edge(const std::vector<std::string_view>& words, size_t& i, bool end, TimelineEdge& out) {
    out = {};
    if (i == words.size()) return false;
    const bool named = keyword(words[i], kRanges, out.range);
    i += named;
    if (out.range == TimelineEdge::Range::Normal && named) return true;
    if (!named) out.range = TimelineEdge::Range::Whole;
    if (i < words.size() && parse_css_length(words[i], out.at) && !out.at.is_auto()) return ++i, true;
    out.at = Length::pct(end ? 100.0f : 0.0f);
    return named;
}

bool parse_edges(const std::vector<std::string_view>& items, bool end, std::vector<TimelineEdge>& out) {
    out.clear();
    for (const std::string_view item : items) {
        const auto words = split_items(item, ' ');
        size_t i = 0;
        if (!take_edge(words, i, end, out.emplace_back()) || i < words.size()) return false;
    }
    return true;
}

bool parse_range(const std::vector<std::string_view>& items, AnimationTimelines& t) {
    using Range = TimelineEdge::Range;
    t.starts.clear(), t.ends.clear();
    for (const std::string_view item : items) {
        const auto words = split_items(item, ' ');
        size_t i = 0;
        TimelineEdge start, end;
        if (!take_edge(words, i, false, start)) return false;
        if (i < words.size() ? !take_edge(words, i, true, end) || i < words.size() : false) return false;
        if (words.size() == 1 || (words.size() == 2 && end.range == Range::Normal && !ascii_ieq(words[1], "normal")))
            if (start.range > Range::Whole) end.range = start.range, end.at = Length::pct(100.0f); // the same range to its end
        t.starts.push_back(std::move(start)), t.ends.push_back(std::move(end));
    }
    return true;
}

bool parse_names(const std::vector<std::string_view>& items, std::vector<std::string>& out) {
    out.clear();
    for (const std::string_view item : items) {
        if (!item.starts_with("--") && !ascii_ieq(item, "none")) return false;
        out.emplace_back(item.starts_with("--") ? item : std::string_view());
    }
    return true;
}

template <typename T, typename F>
std::string joined(const std::vector<T>& list, std::string_view initial, F text) {
    std::string out;
    for (const T& v : list) out += (out.empty() ? "" : ", ") + std::string(text(v));
    return out.empty() ? std::string(initial) : out;
}

} // namespace

bool TimelinesRef::operator==(const TimelinesRef& o) const { return p == o.p || (p && o.p && *p == *o.p); }

bool parse_animation_timelines(AnimationTimelines& t, PropId pid, std::string_view value) {
    const auto items = split_items(value, ',');
    AnimationTimelines n = t;
    bool ok = true;
    if (pid == PropId::AnimationTimeline) {
        n.uses.clear();
        for (const std::string_view item : items) ok = ok && parse_use(item, n.uses.emplace_back());
    } else {
        ok = pid == PropId::AnimationRange ? parse_range(items, n) : parse_edges(items, pid == PropId::AnimationRangeEnd, pid == PropId::AnimationRangeEnd ? n.ends : n.starts);
    }
    if (ok) t = std::move(n);
    return ok;
}

bool parse_named_timelines(NamedTimelines& t, PropId pid, std::string_view value) {
    const auto items = split_items(value, ',');
    NamedTimelines n = t;
    bool ok = true;
    const auto axes = [&](std::vector<TimelineAxis>& out) {
        out.clear();
        for (const std::string_view item : items) ok = ok && keyword(item, kAxes, out.emplace_back());
    };
    switch (pid) {
    case PropId::ScrollTimelineName: ok = parse_names(items, n.scroll); break;
    case PropId::ViewTimelineName: ok = parse_names(items, n.view); break;
    case PropId::ScrollTimelineAxis: axes(n.scroll_axes); break;
    case PropId::ViewTimelineAxis: axes(n.view_axes); break;
    case PropId::ViewTimelineInset:
        n.insets.clear();
        for (const std::string_view item : items) {
            const auto words = split_items(item, ' ');
            size_t i = 0;
            auto& [start, end] = n.insets.emplace_back();
            ok = ok && take_inset(words, i, start, end) && i == words.size();
        }
        break;
    case PropId::TimelineScope:
        n.scope_all = ascii_ieq(value, "all");
        if (n.scope_all) n.scope.clear();
        else ok = parse_names(items, n.scope);
        break;
    default: { // the shorthands
        const bool view = pid == PropId::ViewTimeline;
        std::vector<std::string_view> names;
        auto& of = view ? n.view_axes : n.scroll_axes;
        of.clear();
        if (view) n.insets.clear();
        for (const std::string_view item : items) {
            const auto words = split_items(item, ' ');
            if (words.empty()) return false;
            names.push_back(words[0]);
            TimelineAxis& axis = of.emplace_back(TimelineAxis::Block);
            Length start, end;
            for (size_t i = 1; i < words.size();) {
                if (keyword(words[i], kAxes, axis)) ++i;
                else if (!view || !take_inset(words, i, start, end)) return false;
            }
            if (view) n.insets.emplace_back(start, end);
        }
        ok = parse_names(names, view ? n.view : n.scroll);
        break;
    }
    }
    if (ok) t = std::move(n);
    return ok;
}

void copy_named_timelines(NamedTimelines& to, const NamedTimelines& from, PropId pid) {
    if (pid == PropId::ScrollTimelineName || pid == PropId::ScrollTimeline) to.scroll = from.scroll;
    if (pid == PropId::ScrollTimelineAxis || pid == PropId::ScrollTimeline) to.scroll_axes = from.scroll_axes;
    if (pid == PropId::ViewTimelineName || pid == PropId::ViewTimeline) to.view = from.view;
    if (pid == PropId::ViewTimelineAxis || pid == PropId::ViewTimeline) to.view_axes = from.view_axes;
    if (pid == PropId::ViewTimelineInset || pid == PropId::ViewTimeline) to.insets = from.insets;
    if (pid == PropId::TimelineScope) to.scope = from.scope, to.scope_all = from.scope_all;
}

std::string timeline_text(const ComputedStyle& st, PropId pid) {
    static const AnimationTimelines none;
    static const ScrollStyle plain;
    const AnimationTimelines& a = st.animation.p && st.animation.p->timelines.p ? *st.animation.p->timelines.p : none;
    const NamedTimelines& n = (st.scroll ? *st.scroll : plain).timelines;
    const auto length = [&](const Length& l) { return computed_length_text(l, st.font_size, st.font_size, 0.0f, 0.0f); };
    const auto axis = [](TimelineAxis x) { return kAxes[static_cast<size_t>(x)]; };
    const auto name = [](const std::string& s) { return s.empty() ? std::string("none") : s; };
    const auto inset = [&](const Length& start, const Length& end) { return length(start) + (start == end ? "" : " " + length(end)); };
    const auto edge = [&](bool end) {
        return [&length, end](const TimelineEdge& e) {
            std::string out(kRanges[static_cast<size_t>(e.range)]);
            const bool whole = e.at == Length::pct(end ? 100.0f : 0.0f);
            if (e.range == TimelineEdge::Range::Normal || (whole && !out.empty())) return out;
            return out + (out.empty() ? "" : " ") + length(e.at);
        };
    };
    switch (pid) {
    case PropId::AnimationTimeline:
        return joined(a.uses, "auto", [&](const TimelineUse& u) -> std::string {
            using Kind = TimelineUse::Kind;
            if (u.kind == Kind::Auto || u.kind == Kind::None) return u.kind == Kind::Auto ? "auto" : "none";
            if (u.kind == Kind::Named) return u.name;
            std::string in;
            const auto add = [&](std::string_view s) { in += (in.empty() ? "" : " ") + std::string(s); };
            if (u.scroller != TimelineUse::Scroller::Nearest) add(kScrollers[static_cast<size_t>(u.scroller)]);
            if (u.axis != TimelineAxis::Block) add(axis(u.axis));
            if (!u.inset_start.is_auto() || !u.inset_end.is_auto()) add(inset(u.inset_start, u.inset_end));
            return (u.kind == Kind::Scroll ? "scroll(" : "view(") + in + ")";
        });
    case PropId::AnimationRangeStart: return joined(a.starts, "normal", edge(false));
    case PropId::AnimationRangeEnd: return joined(a.ends, "normal", edge(true));
    case PropId::ScrollTimelineName: return joined(n.scroll, "none", name);
    case PropId::ViewTimelineName: return joined(n.view, "none", name);
    case PropId::ScrollTimelineAxis: return joined(n.scroll_axes, "block", axis);
    case PropId::ViewTimelineAxis: return joined(n.view_axes, "block", axis);
    case PropId::ViewTimelineInset: return joined(n.insets, "auto", [&](const auto& i) { return inset(i.first, i.second); });
    case PropId::TimelineScope: return n.scope_all ? "all" : joined(n.scope, "none", name);
    default: return {};
    }
}

} // namespace brwsr
