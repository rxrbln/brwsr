// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/animation.h"

#include "core/css_math.h"
#include "core/str.h"
#include "css/style.h"
#include "gfx/clip_shape.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>
#include <optional>
#include <utility>

namespace brwsr {

std::vector<std::string_view> split_items(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i < s.size()) {
            depth += s[i] == '(' ? 1 : s[i] == ')' ? -1 : 0;
            if (depth > 0 || !(s[i] == sep || (sep == ' ' && is_ascii_space(s[i])))) continue;
        }
        if (const auto item = trim_view(s.substr(start, i - start)); !item.empty() || sep == ',') out.push_back(item);
        start = i + 1;
    }
    return out;
}

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kInfinity = std::numeric_limits<float>::infinity();

bool parse_iterations(std::string_view s, double& out) {
    if (ascii_ieq(s, "infinite")) { out = kInfinity; return true; }
    float v = 0.0f;
    if (!parse_number(s, v) || v < 0.0f) return false;
    out = v;
    return true;
}

template <typename E, size_t N>
bool parse_keyword(std::string_view s, const std::string_view (&names)[N], E& out) {
    for (size_t i = 0; i < N; ++i) if (ascii_ieq(s, names[i])) { out = static_cast<E>(i); return true; }
    return false;
}

constexpr std::string_view kDirections[] = {"normal", "reverse", "alternate", "alternate-reverse"};
constexpr std::string_view kFills[] = {"none", "forwards", "backwards", "both"};
constexpr std::string_view kCompositions[] = {"replace", "add", "accumulate"};

bool parse_direction(std::string_view s, AnimationDirection& out) { return parse_keyword(s, kDirections, out); }

bool parse_fill(std::string_view s, AnimationFill& out) { return parse_keyword(s, kFills, out); }
bool parse_composition(std::string_view s, AnimationComposition& out) { return parse_keyword(s, kCompositions, out); }

bool parse_animation_name(std::string_view s, std::string& out) {
    if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) out = s.substr(1, s.size() - 2);
    else if (s.empty() || is_ascii_digit(s.front()) || s.find_first_of("() ") != std::string_view::npos) return false;
    else out = ascii_ieq(s, "none") ? std::string_view() : s;
    return true;
}

std::string number_text(float v) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%g", static_cast<double>(v));
    return buf;
}

std::string time_text(float v) { return number_text(v) + "s"; }

template <typename T, typename F>
std::string list_text(const std::vector<T>& list, std::string_view initial, F text) {
    std::string out;
    for (const T& item : list) out += (out.empty() ? "" : ", ") + std::string(text(item));
    return out.empty() ? std::string(initial) : out;
}

// linear(): numbers with one or two places in percent
bool parse_linear_points(const std::vector<std::string_view>& args, std::vector<std::pair<float, float>>& points) {
    for (const std::string_view arg : args) {
        float y = 0.0f;
        std::vector<float> xs;
        bool has_y = false;
        for (const std::string_view part : split_items(arg, ' ')) {
            CssNumber v;
            if (!parse_css_number(part, v)) return false;
            if (v.type == CssNumber::Type::Percent) xs.push_back(static_cast<float>(v.value * 0.01));
            else if (v.type != CssNumber::Type::Number || std::exchange(has_y, true)) return false;
            else y = static_cast<float>(v.value);
        }
        if (!has_y || xs.size() > 2) return false;
        if (xs.empty()) xs.push_back(kInfinity); // not given
        for (const float x : xs) points.emplace_back(x, y);
    }
    if (points.size() < 2) return false;
    if (points.front().first == kInfinity) points.front().first = 0.0f;
    if (points.back().first == kInfinity) points.back().first = std::max(1.0f, points.front().first);
    float most = points.front().first;
    for (auto& p : points) if (p.first != kInfinity) p.first = most = std::max(most, p.first);
    for (size_t i = 1; i < points.size(); ++i) { // evenly between the given places
        if (points[i].first != kInfinity) continue;
        size_t end = i;
        while (points[end].first == kInfinity) ++end;
        const float from = points[i - 1].first, step = (points[end].first - from) / static_cast<float>(end - i + 1);
        for (size_t k = i; k < end; ++k) points[k].first = from + step * static_cast<float>(k - i + 1);
    }
    return true;
}

} // namespace

bool parse_timing_function(std::string_view s, TimingFunction& out) {
    using Kind = TimingFunction::Kind;
    TimingFunction f;
    auto cubic = [&](float a, float b, float c, float d) { f.p[0] = a; f.p[1] = b; f.p[2] = c; f.p[3] = d; };
    if (ascii_ieq(s, "ease")) {
        // the initial value
    } else if (ascii_ieq(s, "linear")) {
        f.kind = Kind::Linear;
    } else if (ascii_ieq(s, "ease-in")) {
        cubic(0.42f, 0.0f, 1.0f, 1.0f);
    } else if (ascii_ieq(s, "ease-out")) {
        cubic(0.0f, 0.0f, 0.58f, 1.0f);
    } else if (ascii_ieq(s, "ease-in-out")) {
        cubic(0.42f, 0.0f, 0.58f, 1.0f);
    } else if (ascii_ieq(s, "step-start") || ascii_ieq(s, "step-end")) {
        f.kind = Kind::Steps;
        f.jump_start = ascii_ieq(s, "step-start");
        f.jump_end = !f.jump_start;
    } else {
        const size_t open = s.find('(');
        if (open == std::string_view::npos || s.back() != ')') return false;
        const std::string_view name = s.substr(0, open);
        const auto args = split_items(s.substr(open + 1, s.size() - open - 2), ',');
        if (ascii_ieq(name, "cubic-bezier")) {
            if (args.size() != 4) return false;
            for (size_t i = 0; i < 4; ++i) if (!parse_number(args[i], f.p[i])) return false;
            if (f.p[0] < 0.0f || f.p[0] > 1.0f || f.p[2] < 0.0f || f.p[2] > 1.0f) return false;
        } else if (ascii_ieq(name, "steps")) {
            if (args.empty() || args.size() > 2 || !parse_int(args[0], f.steps)) return false;
            f.kind = Kind::Steps;
            if (args.size() == 2) {
                const std::string_view j = args[1];
                const bool both = ascii_ieq(j, "jump-both");
                f.jump_start = both || ascii_ieq(j, "jump-start") || ascii_ieq(j, "start");
                f.jump_end = both || ascii_ieq(j, "jump-end") || ascii_ieq(j, "end");
                if (!f.jump_start && !f.jump_end && !ascii_ieq(j, "jump-none")) return false;
            }
            if (f.steps < (f.jump_start || f.jump_end ? 1 : 2)) return false;
        } else if (ascii_ieq(name, "linear")) {
            f.kind = Kind::Linear;
            if (!parse_linear_points(args, f.points)) return false;
        } else {
            return false;
        }
    }
    out = std::move(f);
    return true;
}

std::string TimingFunction::str() const {
    if (kind == Kind::Steps) {
        const char* jump = jump_start ? (jump_end ? ", jump-both)" : ", start)") : jump_end ? ")" : ", jump-none)";
        return "steps(" + std::to_string(steps) + jump;
    }
    if (kind == Kind::Linear) {
        if (points.empty()) return "linear";
        return "linear(" + list_text(points, "", [](const auto& pt) { return number_text(pt.second) + " " + number_text(pt.first * 100.0f) + "%"; }) + ")";
    }
    for (const char* name : {"ease", "ease-in", "ease-out", "ease-in-out"})
        if (TimingFunction f; parse_timing_function(name, f) && f == *this) return name;
    return "cubic-bezier(" + number_text(p[0]) + ", " + number_text(p[1]) + ", " + number_text(p[2]) + ", " + number_text(p[3]) + ")";
}

float TimingFunction::at(float t) const {
    if (kind == Kind::Linear) {
        if (points.empty()) return t;
        size_t i = 1;
        while (i + 1 < points.size() && points[i].first <= t) ++i;
        const auto& [x0, y0] = points[i - 1];
        const auto& [x1, y1] = points[i];
        return x1 > x0 ? y0 + (y1 - y0) * (t - x0) / (x1 - x0) : y1;
    }
    if (kind == Kind::Steps) {
        const int jumps = steps + (jump_start && jump_end ? 1 : !jump_start && !jump_end ? -1 : 0);
        const int step = static_cast<int>(std::floor(t * static_cast<float>(steps))) + (jump_start ? 1 : 0);
        return static_cast<float>(std::clamp(step, 0, jumps)) / static_cast<float>(jumps);
    }
    if (t <= 0.0f || t >= 1.0f) return t <= 0.0f ? 0.0f : 1.0f;
    auto curve = [](float a, float b, float u) { const float v = 1.0f - u; return 3.0f * v * v * u * a + 3.0f * v * u * u * b + u * u * u; };
    float lo = 0.0f, hi = 1.0f; // x grows with u
    for (int i = 0; i < 24; ++i) {
        const float mid = (lo + hi) * 0.5f;
        (curve(p[0], p[2], mid) < t ? lo : hi) = mid;
    }
    return curve(p[1], p[3], (lo + hi) * 0.5f);
}

namespace {

template <typename T, typename F>
bool parse_list(const std::vector<std::string_view>& items, std::vector<T>& to, F parse) {
    to.clear();
    for (const std::string_view item : items) {
        T v{};
        if (item.empty() || !parse(item, v)) return false;
        to.push_back(std::move(v));
    }
    return true;
}

bool parse_duration(std::string_view s, double& out) { return parse_seconds(s, out) && out >= 0.0; }

} // namespace

bool parse_transition_property(TransitionStyle& t, PropId pid, std::string_view value) {
    TransitionStyle n = t;
    const auto items = split_items(value, ',');
    bool ok = true;
    switch (pid) {
    case PropId::TransitionProperty: ok = parse_list(items, n.properties, [](std::string_view s, std::string& out) { out = ascii_lower(s); return true; }); break;
    case PropId::TransitionDuration: ok = parse_list(items, n.durations, parse_duration); break;
    case PropId::TransitionDelay: ok = parse_list(items, n.delays, parse_seconds); break;
    case PropId::TransitionTimingFunction: ok = parse_list(items, n.timings, parse_timing_function); break;
    case PropId::TransitionBehavior:
        n.discrete.clear();
        for (const std::string_view item : items) {
            n.discrete.push_back(ascii_ieq(item, "allow-discrete"));
            if (!n.discrete.back() && !ascii_ieq(item, "normal")) return false;
        }
        break;
    default:
        n = {};
        for (const std::string_view item : items) {
            double duration = 0.0, delay = 0.0, v = 0.0;
            int times = 0;
            bool has_timing = false, discrete = false;
            TimingFunction timing;
            std::string property;
            for (const std::string_view part : split_items(item, ' ')) {
                if (times < 2 && parse_seconds(part, v)) (times++ ? delay : duration) = v;
                else if (!has_timing && parse_timing_function(part, timing)) has_timing = true;
                else if (ascii_ieq(part, "allow-discrete")) discrete = true;
                else if (ascii_ieq(part, "normal")) continue;
                else if (property.empty()) property = ascii_lower(part);
                else return false;
            }
            if (item.empty() || duration < 0.0) return false;
            n.properties.push_back(property.empty() ? "all" : std::move(property));
            n.durations.push_back(duration);
            n.delays.push_back(delay);
            n.timings.push_back(std::move(timing));
            n.discrete.push_back(discrete);
        }
        if (std::find(n.discrete.begin(), n.discrete.end(), true) == n.discrete.end()) n.discrete.clear();
        break;
    }
    if (ok) t = std::move(n);
    return ok;
}

void copy_transition_property(TransitionStyle& to, const TransitionStyle& from, PropId pid) {
    switch (pid) {
    case PropId::TransitionProperty: to.properties = from.properties; break;
    case PropId::TransitionDuration: to.durations = from.durations; break;
    case PropId::TransitionDelay: to.delays = from.delays; break;
    case PropId::TransitionTimingFunction: to.timings = from.timings; break;
    case PropId::TransitionBehavior: to.discrete = from.discrete; break;
    default: to = from; break;
    }
}

bool parse_animation_property(AnimationStyle& a, PropId pid, std::string_view value) {
    AnimationStyle n = a;
    const auto items = split_items(value, ',');
    bool ok = true;
    switch (pid) {
    case PropId::AnimationName:
        ok = parse_list(items, n.names, parse_animation_name);
        break;
    case PropId::AnimationDuration: ok = parse_list(items, n.durations, [](std::string_view s, double& out) { return ascii_ieq(s, "auto") ? out = AnimationStyle::kAutoDuration, true : parse_duration(s, out); }); break;
    case PropId::AnimationDelay: ok = parse_list(items, n.delays, parse_seconds); break;
    case PropId::AnimationIterationCount: ok = parse_list(items, n.iterations, parse_iterations); break;
    case PropId::AnimationDirection: ok = parse_list(items, n.directions, parse_direction); break;
    case PropId::AnimationFillMode: ok = parse_list(items, n.fills, parse_fill); break;
    case PropId::AnimationComposition: ok = parse_list(items, n.compositions, parse_composition); break;
    case PropId::AnimationTimingFunction: ok = parse_list(items, n.timings, parse_timing_function); break;
    case PropId::AnimationTimeline:
    case PropId::AnimationRange:
    case PropId::AnimationRangeStart:
    case PropId::AnimationRangeEnd: {
        AnimationTimelines t = n.timelines.p ? *n.timelines.p : AnimationTimelines{};
        if (!parse_animation_timelines(t, pid, value)) return false;
        n.timelines.p = t == AnimationTimelines{} ? nullptr : std::make_shared<const AnimationTimelines>(std::move(t));
        break;
    }
    case PropId::AnimationPlayState: {
        n.paused.clear();
        for (const std::string_view item : items) {
            if (!ascii_ieq(item, "paused") && !ascii_ieq(item, "running")) return false;
            n.paused.push_back(ascii_ieq(item, "paused"));
        }
        break;
    }
    default: {
        n = {};
        for (const std::string_view item : items) {
            double duration = AnimationStyle::kAutoDuration, delay = 0.0, iterations = 1.0, v = 0.0;
            AnimationDirection direction = AnimationDirection::Normal;
            AnimationFill fill = AnimationFill::None;
            TimingFunction timing;
            std::string name;
            enum : unsigned { Duration = 1, Delay = 2, Timing = 4, Iterations = 8, Direction = 16, Fill = 32, State = 64, Name = 128 };
            unsigned seen = 0;
            bool paused = false;
            auto first = [&](unsigned what, bool matches) {
                if ((seen & what) || !matches) return false;
                seen |= what;
                return true;
            };
            for (const std::string_view part : split_items(item, ' ')) {
                const bool time = parse_seconds(part, v);
                if (first(Duration, time)) duration = v;
                else if (first(Delay, time)) delay = v;
                else if (first(Duration, ascii_ieq(part, "auto"))) {}
                else if (!(seen & Timing) && first(Timing, parse_timing_function(part, timing))) {}
                else if (!(seen & Iterations) && first(Iterations, parse_iterations(part, iterations))) {}
                else if (!(seen & Direction) && first(Direction, parse_direction(part, direction))) {}
                else if (!(seen & Fill) && first(Fill, parse_fill(part, fill))) {}
                else if (first(State, ascii_ieq(part, "running") || ascii_ieq(part, "paused"))) paused = ascii_ieq(part, "paused");
                else if (!(seen & Name) && first(Name, parse_animation_name(part, name))) {}
                else return false;
            }
            if (!seen || (duration < 0.0 && duration != AnimationStyle::kAutoDuration)) return false;
            n.names.push_back(std::move(name));
            n.durations.push_back(duration);
            n.delays.push_back(delay);
            n.iterations.push_back(iterations);
            n.directions.push_back(direction);
            n.fills.push_back(fill);
            n.paused.push_back(paused);
            n.timings.push_back(std::move(timing));
        }
        break;
    }
    }
    if (ok) a = std::move(n);
    return ok;
}

void copy_animation_property(AnimationStyle& to, const AnimationStyle& from, PropId pid) {
    switch (pid) {
    case PropId::AnimationName: to.names = from.names; break;
    case PropId::AnimationDuration: to.durations = from.durations; break;
    case PropId::AnimationDelay: to.delays = from.delays; break;
    case PropId::AnimationIterationCount: to.iterations = from.iterations; break;
    case PropId::AnimationDirection: to.directions = from.directions; break;
    case PropId::AnimationFillMode: to.fills = from.fills; break;
    case PropId::AnimationComposition: to.compositions = from.compositions; break;
    case PropId::AnimationPlayState: to.paused = from.paused; break;
    case PropId::AnimationTimeline:
    case PropId::AnimationRange:
    case PropId::AnimationRangeStart:
    case PropId::AnimationRangeEnd: {
        static const AnimationTimelines initial;
        AnimationTimelines t = to.timelines.p ? *to.timelines.p : initial;
        const AnimationTimelines& f = from.timelines.p ? *from.timelines.p : initial;
        if (pid == PropId::AnimationTimeline) t.uses = f.uses;
        if (pid == PropId::AnimationRange || pid == PropId::AnimationRangeStart) t.starts = f.starts;
        if (pid == PropId::AnimationRange || pid == PropId::AnimationRangeEnd) t.ends = f.ends;
        to.timelines.p = t == initial ? nullptr : std::make_shared<const AnimationTimelines>(std::move(t));
        break;
    }
    case PropId::AnimationTimingFunction: to.timings = from.timings; break;
    default: to = from; break;
    }
}

bool animation_property_text(const ComputedStyle& st, PropId pid, std::string& out) {
    static const AnimationStyle no_animation;
    static const TransitionStyle no_transition;
    const AnimationStyle& a = st.animation.p ? *st.animation.p : no_animation;
    const TransitionStyle& t = st.transition.p ? *st.transition.p : no_transition;
    auto name = [](const std::string& s) { return s.empty() ? std::string("none") : s; };
    auto count = [](float v) { return std::isinf(v) ? std::string("infinite") : number_text(v); };
    auto word = [](const auto& names) { return [&names](auto v) { return names[static_cast<size_t>(v)]; }; };
    auto state = [](bool paused) { return paused ? "paused" : "running"; };
    auto easing = [](const TimingFunction& f) { return f.str(); };
    // Without timelines of scrollers Chromium gives 0s for auto
    const AnimationTimelines* lines = a.timelines.p.get();
    const bool driven = lines && std::any_of(lines->uses.begin(), lines->uses.end(), [](const TimelineUse& u) { return u.kind != TimelineUse::Kind::Auto; });
    auto duration = [&](double v) { return v < 0.0 && driven ? std::string("auto") : time_text(std::max(0.0, v)); };
    switch (pid) {
    case PropId::AnimationTimeline:
    case PropId::AnimationRangeStart:
    case PropId::AnimationRangeEnd:
    case PropId::ScrollTimelineName:
    case PropId::ScrollTimelineAxis:
    case PropId::ViewTimelineName:
    case PropId::ViewTimelineAxis:
    case PropId::ViewTimelineInset:
    case PropId::TimelineScope: out = timeline_text(st, pid); break;
    case PropId::AnimationName: out = list_text(a.names, "none", name); break;
    case PropId::AnimationDuration: out = list_text(a.durations, duration(AnimationStyle::kAutoDuration), duration); break;
    case PropId::AnimationDelay: out = list_text(a.delays, "0s", time_text); break;
    case PropId::AnimationIterationCount: out = list_text(a.iterations, "1", count); break;
    case PropId::AnimationDirection: out = list_text(a.directions, "normal", word(kDirections)); break;
    case PropId::AnimationFillMode: out = list_text(a.fills, "none", word(kFills)); break;
    case PropId::AnimationComposition: out = list_text(a.compositions, "replace", word(kCompositions)); break;
    case PropId::AnimationPlayState: out.clear(); for (const bool v : a.paused) out += (out.empty() ? "" : ", ") + std::string(state(v)); if (out.empty()) out = "running"; break;
    case PropId::AnimationTimingFunction: out = list_text(a.timings, "ease", easing); break;
    case PropId::TransitionProperty: out = list_text(t.properties, "all", [](const std::string& s) { return s; }); break;
    case PropId::TransitionDuration: out = list_text(t.durations, "0s", time_text); break;
    case PropId::TransitionDelay: out = list_text(t.delays, "0s", time_text); break;
    case PropId::TransitionTimingFunction: out = list_text(t.timings, "ease", easing); break;
    case PropId::TransitionBehavior: out = list_text(t.discrete, "normal", [](bool v) { return v ? "allow-discrete" : "normal"; }); break;
    case PropId::Animation:
        out.clear();
        for (size_t i = 0; i < a.names.size(); ++i) {
            out += (i ? ", " : "") + time_text(a.duration_at(i)) + " " + AnimationStyle::at(a.timings, i, TimingFunction{}).str() + " " +
                   time_text(AnimationStyle::at(a.delays, i, 0.0f)) + " " + count(AnimationStyle::at(a.iterations, i, 1.0f)) + " ";
            for (const std::string_view w : {word(kDirections)(AnimationStyle::at(a.directions, i, AnimationDirection::Normal)),
                                             word(kFills)(AnimationStyle::at(a.fills, i, AnimationFill::None))}) out += std::string(w) + " ";
            out += std::string(state(AnimationStyle::at(a.paused, i, false))) + " " + name(a.names[i]);
        }
        if (out.empty()) out = "none";
        break;
    case PropId::Transition:
        out.clear();
        for (size_t i = 0; i < t.properties.size(); ++i)
            out += (i ? ", " : "") + t.properties[i] + " " + time_text(AnimationStyle::at(t.durations, i, 0.0f)) + " " +
                   AnimationStyle::at(t.timings, i, TimingFunction{}).str() + " " + time_text(AnimationStyle::at(t.delays, i, 0.0f)) + (AnimationStyle::at(t.discrete, i, false) ? " allow-discrete" : "");
        if (out.empty()) out = "all 0s ease 0s";
        break;
    default: return false;
    }
    return true;
}

AnimationMoment animation_moment(const AnimationStyle& a, size_t index, double local, bool backwards, double first_iteration, double length) {
    AnimationMoment m;
    m.elapsed = std::max(0.0, local);
    const double duration = length >= 0.0 ? length : a.duration_at(index), iterations = AnimationStyle::at(a.iterations, index, 1.0);
    const AnimationFill fill = AnimationStyle::at(a.fills, index, AnimationFill::None);
    const double end = duration > 0.0 && iterations > 0.0 ? duration * iterations : 0.0;
    double overall = 0.0;
    const double edge = backwards ? 1e-6 : 0.0; // the ends belong to what comes next
    if (local < 0.0 || (backwards && local <= edge)) {
        m.in_effect = fill == AnimationFill::Backwards || fill == AnimationFill::Both;
    } else if (local < end + edge) {
        m.phase = AnimationMoment::Phase::Active;
        m.in_effect = true;
        overall = std::min(local / duration, iterations);
    } else {
        m.phase = AnimationMoment::Phase::After;
        m.in_effect = fill == AnimationFill::Forwards || fill == AnimationFill::Both;
        overall = iterations;
    }
    const bool whole = overall == iterations && iterations > 0.0; // all of them are through
    overall += first_iteration;
    double iteration = std::floor(overall), progress = overall - iteration;
    if (std::isinf(overall)) {
        iteration = 0.0;
        progress = 1.0;
    } else if (whole && progress == 0.0) {
        iteration -= 1.0;
        progress = 1.0;
    }
    const AnimationDirection d = AnimationStyle::at(a.directions, index, AnimationDirection::Normal);
    const bool odd = std::fmod(iteration, 2.0) >= 1.0;
    if (d == AnimationDirection::Reverse || (d == AnimationDirection::Alternate && odd) || (d == AnimationDirection::AlternateReverse && !odd)) progress = 1.0 - progress;
    m.progress = static_cast<float>(progress);
    m.iteration = static_cast<float>(iteration);
    return m;
}

namespace {

using S = ComputedStyle;

struct MixContext {
    float font = 16.0f, root = 16.0f, vw = 0.0f, vh = 0.0f;
    bool* discrete = nullptr; // set where two values have none between them

    bool jump() const { if (discrete) *discrete = true; return true; }
};

// What cannot be mixed changes in the middle
template <typename T>
T mix(const T& a, const T& b, float t, const MixContext& c) { return a == b || (c.jump() && t < 0.5f) ? a : b; }

float mix(const float& a, const float& b, float t, const MixContext&) { return a + (b - a) * t; }

int mix(const int& a, const int& b, float t, const MixContext&) { return static_cast<int>(std::lround(static_cast<float>(a) + static_cast<float>(b - a) * t)); }

Color mix(const Color& a, const Color& b, float t, const MixContext&) {
    auto byte = [](float v) { return static_cast<uint8_t>(std::clamp(std::lround(v), 0l, 255l)); };
    const float from = a.a, to = b.a, alpha = from + (to - from) * t;
    if (alpha <= 0.0f) return Color::clear();
    auto channel = [&](uint8_t x, uint8_t y) { return byte((x * from * (1.0f - t) + y * to * t) / alpha); }; // premultiplied
    return {channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), byte(alpha)};
}

Length mix(const Length& a, const Length& b, float t, const MixContext& c) {
    auto parts = [&](const Length& l, float& pct, float& px) {
        if (l.is_auto() || l.is_intrinsic() || l.unit == Length::Unit::Stretch || l.unit == Length::Unit::Fr || l.math) return false;
        pct = l.unit == Length::Unit::Percent ? l.value : l.unit == Length::Unit::Calc ? l.calc_pct : 0.0f;
        px = l.unit == Length::Unit::Percent ? 0.0f : l.unit == Length::Unit::Calc ? l.value : l.resolve(0.0f, c.font, c.root, c.vw, c.vh);
        return true;
    };
    if (a.unit == Length::Unit::Fr && b.unit == Length::Unit::Fr) {
        Length l = a;
        l.value += (b.value - a.value) * t;
        return l;
    }
    float pct0 = 0.0f, px0 = 0.0f, pct1 = 0.0f, px1 = 0.0f;
    if (!parts(a, pct0, px0) || !parts(b, pct1, px1)) return a == b || (c.jump() && t < 0.5f) ? a : b;
    const float pct = pct0 + (pct1 - pct0) * t, px = px0 + (px1 - px0) * t;
    return pct == 0.0f ? Length::px(px) : px == 0.0f ? Length::pct(pct) : Length::calc(pct, px);
}

std::vector<BoxShadow> mix(const std::vector<BoxShadow>& a, const std::vector<BoxShadow>& b, float t, const MixContext& c) {
    std::vector<BoxShadow> out(std::max(a.size(), b.size()));
    for (size_t i = 0; i < out.size(); ++i) {
        // The shorter list is filled up with transparent shadows
        BoxShadow x = i < a.size() ? a[i] : BoxShadow{}, y = i < b.size() ? b[i] : BoxShadow{};
        if (i >= a.size()) x.inset = y.inset;
        if (i >= b.size()) y.inset = x.inset;
        if (x.inset != y.inset) return c.jump() && t < 0.5f ? a : b;
        for (float BoxShadow::*m : {&BoxShadow::offset_x, &BoxShadow::offset_y, &BoxShadow::blur, &BoxShadow::spread}) out[i].*m = mix(x.*m, y.*m, t, c);
        out[i].blur = std::max(0.0f, out[i].blur);
        out[i].color = mix(x.color, y.color, t, c);
        out[i].inset = x.inset;
    }
    return out;
}

TransformOp identity_of(const TransformOp& op) {
    TransformOp id;
    id.kind = op.kind;
    switch (op.kind) {
    case TransformOp::Kind::Scale: id.v[0] = id.v[1] = id.v[2] = 1.0f; break;
    case TransformOp::Kind::Matrix: id.v[0] = id.v[3] = 1.0f; break;
    case TransformOp::Kind::Rotate3d: std::copy(op.v, op.v + 3, id.v); break;
    case TransformOp::Kind::Matrix3d: id.m4 = std::make_shared<const Mat4>(); break;
    case TransformOp::Kind::Perspective: id.v[0] = std::numeric_limits<float>::infinity(); break;
    default: break;
    }
    return id;
}

// The parts of a matrix that are mixed each on its own (CSS Transforms 1, 12.1)
struct Unmatrix {
    float tx, ty, sx, sy, angle, m[4];

    explicit Unmatrix(const float v[6]) : tx(v[4]), ty(v[5]) {
        float a = v[0], b = v[1], c = v[2], d = v[3];
        sx = std::hypot(a, b);
        sy = std::hypot(c, d);
        if (a * d - b * c < 0.0f) (a < d ? sx : sy) *= -1.0f;
        if (sx != 0.0f) { a /= sx; b /= sx; }
        if (sy != 0.0f) { c /= sy; d /= sy; }
        angle = std::atan2(b, a);
        // Turned back by the angle
        const float sn = std::sin(angle), cs = std::cos(angle);
        m[0] = cs * a + sn * b;
        m[1] = cs * b - sn * a;
        m[2] = cs * c + sn * d;
        m[3] = cs * d - sn * c;
    }
};

TransformOp mix_matrix(const float a[6], const float b[6], float t, const MixContext& c) {
    Unmatrix from(a), to(b);
    if ((from.sx < 0.0f && to.sy < 0.0f) || (from.sy < 0.0f && to.sx < 0.0f)) { // half a turn instead of flipping both axes
        from.sx = -from.sx;
        from.sy = -from.sy;
        from.angle += from.angle < 0.0f ? kPi : -kPi;
    }
    if (std::fabs(from.angle - to.angle) > kPi) (from.angle > to.angle ? from.angle : to.angle) -= 2.0f * kPi;
    float m[4];
    for (int i = 0; i < 4; ++i) m[i] = mix(from.m[i], to.m[i], t, c);
    const float angle = mix(from.angle, to.angle, t, c), sn = std::sin(angle), cs = std::cos(angle);
    const float sx = mix(from.sx, to.sx, t, c), sy = mix(from.sy, to.sy, t, c);
    TransformOp op;
    op.kind = TransformOp::Kind::Matrix;
    op.v[0] = (cs * m[0] - sn * m[1]) * sx;
    op.v[1] = (sn * m[0] + cs * m[1]) * sx;
    op.v[2] = (cs * m[2] - sn * m[3]) * sy;
    op.v[3] = (sn * m[2] + cs * m[3]) * sy;
    op.v[4] = mix(from.tx, to.tx, t, c);
    op.v[5] = mix(from.ty, to.ty, t, c);
    return op;
}

TransformOp matrix3d_op(const Mat4& m) {
    TransformOp op;
    op.kind = TransformOp::Kind::Matrix3d;
    op.m4 = std::make_shared<const Mat4>(m);
    return op;
}

// A turn in the plane with another angle, around the axis that both were written with
TransformOp turned(TransformOp op, const TransformOp& other, float angle) {
    const bool same = op.form == other.form && op.v[1] == other.v[1];
    if (!same) {
        op.form = TransformOp::Form::Plain;
        op.v[1] = 1.0f;
    }
    op.v[0] = angle;
    if (op.v[1] != 0.0f) op.v[2] = op.v[1] < 0.0f ? -angle : angle;
    return op;
}

// Turns around one axis are mixed by their angle, others through their matrices
TransformOp mix_turns(const TransformOp& a, const TransformOp& b, float t, const MixContext& c) {
    auto unit = [](const TransformOp& op) {
        std::array<float, 4> v = {0.0f, 0.0f, 1.0f, op.v[0]};
        if (op.kind == TransformOp::Kind::Rotate) return v;
        const float len = std::sqrt(op.v[0] * op.v[0] + op.v[1] * op.v[1] + op.v[2] * op.v[2]);
        for (size_t i = 0; i < 3; ++i) v[i] = op.v[i] / len;
        v[3] = op.v[3];
        return v;
    };
    const auto x = unit(a), y = unit(b);
    const auto& axis = x[3] == 0.0f ? y : x;
    const float same = x[0] * y[0] + x[1] * y[1] + x[2] * y[2];
    if (same > 0.99999f || x[3] == 0.0f || y[3] == 0.0f) {
        TransformOp op;
        op.kind = TransformOp::Kind::Rotate3d;
        std::copy(axis.begin(), axis.begin() + 3, op.v);
        op.v[3] = mix(x[3], y[3], t, c);
        return op;
    }
    return matrix3d_op(mix_matrices(Mat4::rotate(x[0], x[1], x[2], x[3]), Mat4::rotate(y[0], y[1], y[2], y[3]), t));
}

std::vector<TransformOp> mix(const std::vector<TransformOp>& a, const std::vector<TransformOp>& b, float t, const MixContext& c) {
    using K = TransformOp::Kind;
    const size_t n = std::max(a.size(), b.size());
    std::vector<TransformOp> out;
    size_t i = 0;
    for (; i < n; ++i) {
        const TransformOp from = i < a.size() ? a[i] : identity_of(b[i]), to = i < b.size() ? b[i] : identity_of(a[i]);
        const bool turns = (from.kind == K::Rotate3d || to.kind == K::Rotate3d) && (from.kind == K::Rotate || to.kind == K::Rotate || from.kind == to.kind);
        if (turns) {
            out.push_back(mix_turns(from, to, t, c));
            continue;
        }
        if (from.kind != to.kind) break;
        if (from.kind == K::Matrix3d) {
            out.push_back(matrix3d_op(mix_matrices(*from.m4, *to.m4, t)));
            continue;
        }
        if (from.kind == K::Perspective) {
            TransformOp op = from;
            const float near = mix(1.0f / std::max(1.0f, from.v[0]), 1.0f / std::max(1.0f, to.v[0]), t, c);
            op.v[0] = near > 0.0f ? 1.0f / near : std::numeric_limits<float>::infinity();
            out.push_back(op);
            continue;
        }
        if (from.kind == TransformOp::Kind::Matrix) {
            out.push_back(mix_matrix(from.v, to.v, t, c));
            continue;
        }
        if (from.kind == K::Rotate) {
            out.push_back(turned(from, to, mix(from.v[0], to.v[0], t, c)));
            continue;
        }
        TransformOp op = from;
        op.tx = mix(from.tx, to.tx, t, c);
        op.ty = mix(from.ty, to.ty, t, c);
        for (int k = 0; k < 3; ++k) op.v[k] = mix(from.v[k], to.v[k], t, c);
        out.push_back(op);
    }
    if (i == n) return out;
    // From the first difference on as one matrix; percentages have no box here
    auto rest = [&](const std::vector<TransformOp>& ops) {
        ComputedStyle st;
        st.font_size = c.font;
        return st.ops_matrix({ops.begin() + static_cast<ptrdiff_t>(std::min(i, ops.size())), ops.end()}, 0.0f, 0.0f);
    };
    const Mat4 from = rest(a), to = rest(b);
    out.push_back(from.is_2d() && to.is_2d() ? mix_matrix(Planar(from).v, Planar(to).v, t, c) : matrix3d_op(mix_matrices(from, to, t)));
    return out;
}

std::shared_ptr<const FilterList> mix(const std::shared_ptr<const FilterList>& a, const std::shared_ptr<const FilterList>& b, float t, const MixContext& c) {
    static const FilterList none;
    const FilterList &x = a ? *a : none, &y = b ? *b : none;
    auto identity = [](FilterOp op) {
        using K = FilterOp::Kind;
        op.amount = op.kind == K::Brightness || op.kind == K::Contrast || op.kind == K::Opacity || op.kind == K::Saturate ? 1.0f : 0.0f;
        op.dx = op.dy = 0.0f;
        op.color.a = 0;
        return op;
    };
    FilterList out;
    for (size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
        const FilterOp from = i < x.size() ? x[i] : identity(y[i]), to = i < y.size() ? y[i] : identity(x[i]);
        if (from.kind != to.kind || from.current_color != to.current_color || from.kind == FilterOp::Kind::Url) return c.jump() && t < 0.5f ? a : b;
        FilterOp op = from;
        for (float FilterOp::*m : {&FilterOp::amount, &FilterOp::dx, &FilterOp::dy}) op.*m = mix(from.*m, to.*m, t, c);
        op.color = mix(from.color, to.color, t, c);
        out.push_back(op);
    }
    return out.empty() ? nullptr : std::make_shared<const FilterList>(std::move(out));
}

FillStyleRef mix(const FillStyleRef& a, const FillStyleRef& b, float t, const MixContext& c) {
    if (!a.p || !b.p) return c.jump() && t < 0.5f ? a : b;
    const FillStyle &x = *a.p, &y = *b.p;
    FillStyle out = t < 0.5f ? x : y;
    if (x.images.size() != y.images.size()) c.jump();
    for (size_t i = 0; i < out.images.size() && x.images.size() == y.images.size(); ++i) {
        const CssGradient &g = x.images[i].gradient, &h = y.images[i].gradient;
        if (x.images[i].url != y.images[i].url || g.type != h.type || g.repeating != h.repeating || g.stops.size() != h.stops.size() ||
            g.circle != h.circle || g.extent != h.extent || g.corner_x != h.corner_x || g.corner_y != h.corner_y || g.space != h.space || g.hue != h.hue ||
            !std::equal(g.stops.begin(), g.stops.end(), h.stops.begin(), [](const auto& p, const auto& q) { return p.hint == q.hint && p.at.is_auto() == q.at.is_auto(); })) {
            c.jump();
            continue;
        }
        CssGradient& to = out.images[i].gradient;
        to.angle_deg = mix(g.angle_deg, h.angle_deg, t, c);
        for (Length CssGradient::*m : {&CssGradient::center_x, &CssGradient::center_y, &CssGradient::rx, &CssGradient::ry}) to.*m = mix(g.*m, h.*m, t, c);
        for (size_t k = 0; k < g.stops.size(); ++k) {
            to.stops[k].color = mix(g.stops[k].color, h.stops[k].color, t, c);
            to.stops[k].at = mix(g.stops[k].at, h.stops[k].at, t, c);
        }
    }
    const size_t n = std::max<size_t>(1, out.images.size());
    for (std::vector<Length> FillStyle::*m : {&FillStyle::pos_x, &FillStyle::pos_y}) {
        if (x.*m == y.*m) continue;
        (out.*m).resize(n);
        for (size_t i = 0; i < n; ++i) (out.*m)[i] = mix(FillStyle::at(x.*m, i, Length::pct(0.0f)), FillStyle::at(y.*m, i, Length::pct(0.0f)), t, c);
    }
    for (size_t i = 0; i < out.sizes.size() && x.sizes != y.sizes; ++i) {
        const FillSize p = FillStyle::at(x.sizes, i, FillSize{}), q = FillStyle::at(y.sizes, i, FillSize{});
        if (p.kind != q.kind) continue;
        out.sizes[i].w = mix(p.w, q.w, t, c);
        out.sizes[i].h = mix(p.h, q.h, t, c);
    }
    return {std::make_shared<const FillStyle>(std::move(out))};
}

template <auto... M>
void mix_members(S& out, const S& a, const S& b, float t, const MixContext& c) {
    if (t == 0.0f || t == 1.0f) ((out.*M = (t == 0.0f ? a : b).*M), ...);
    else ((out.*M = mix(a.*M, b.*M, t, c)), ...);
}

template <auto... M>
bool same_members(const S& a, const S& b) { return ((a.*M == b.*M) && ...); }

// Easing may leave the range
void mix_opacity(S& out, const S& a, const S& b, float t, const MixContext& c) { out.opacity = std::clamp(mix(a.opacity, b.opacity, t, c), 0.0f, 1.0f); }

void mix_line_height(S& out, const S& a, const S& b, float t, const MixContext& c) {
    if ((a.line_height_px < 0.0f) != (b.line_height_px < 0.0f)) {
        const S& s = c.jump() && t < 0.5f ? a : b;
        out.line_height = s.line_height;
        out.line_height_px = s.line_height_px;
        return;
    }
    out.line_height = mix(a.line_height, b.line_height, t, c);
    out.line_height_px = a.line_height_px < 0.0f ? -1.0f : mix(a.line_height_px, b.line_height_px, t, c);
}

void mix_perspective(S& out, const S& a, const S& b, float t, const MixContext& c) {
    if (a.perspective < 0.0f || b.perspective < 0.0f) out.perspective = c.jump() && t < 0.5f ? a.perspective : b.perspective;
    else out.perspective = std::max(0.0f, mix(a.perspective, b.perspective, t, c));
}

// CSS Display 4, 2.9: all but `none` as long as one of both is not
void mix_display(S& out, const S& a, const S& b, float t, const MixContext& c) {
    const bool shown = t > 0.0f && t < 1.0f && (a.display == Display::None) != (b.display == Display::None);
    c.jump();
    out.display = (shown ? a.display != Display::None : t < 0.5f) ? a.display : b.display;
}

// CSS Grid 2, 7.2.5: track by track if both lists have the same form
GridTrack mix(const GridTrack& a, const GridTrack& b, float t, const MixContext& c) {
    const auto fits = [](const GridTrack& x) { return !x.is_minmax && x.max_len.unit == Length::Unit::FitContent; };
    if (a.is_minmax != b.is_minmax || fits(a) != fits(b)) return t < 0.5f ? a : b;
    const auto length = [&](const Length& x, const Length& y) {
        Length l = mix(x, y, t, c);
        if (l.unit != Length::Unit::Calc) l.value = std::max(0.0f, l.value);
        return l;
    };
    return {length(a.min_len, b.min_len), length(a.max_len, b.max_len), a.is_minmax};
}

template <bool Rows>
struct TrackList {
    static constexpr auto tracks = Rows ? &GridStyle::rows : &GridStyle::cols;
    static constexpr auto lines = Rows ? &GridStyle::row_lines : &GridStyle::col_lines;
    static constexpr auto repeat = Rows ? &GridStyle::rows_repeat : &GridStyle::cols_repeat;
    static constexpr auto subgrid = Rows ? &GridStyle::subgrid_rows : &GridStyle::subgrid_cols;
};

template <bool Rows>
bool same_tracks(const S& a, const S& b) {
    using L = TrackList<Rows>;
    const GridStyle &x = *a.grid, &y = *b.grid;
    return &x == &y || (x.*L::tracks == y.*L::tracks && x.*L::lines == y.*L::lines && x.*L::repeat == y.*L::repeat && x.*L::subgrid == y.*L::subgrid);
}

template <bool Rows>
void mix_tracks(S& out, const S& a, const S& b, float t, const MixContext& c) {
    using L = TrackList<Rows>;
    const GridStyle &x = *a.grid, &y = *b.grid, &near = t < 0.5f ? x : y;
    const bool same = same_tracks<Rows>(a, b), pairs = !same && !(x.*L::tracks).empty() && (x.*L::tracks).size() == (y.*L::tracks).size() &&
        (x.*L::repeat).tracks.empty() && (y.*L::repeat).tracks.empty() && (x.*L::repeat).fixed == (y.*L::repeat).fixed;
    if (!same && !pairs) c.jump();
    GridStyle g = *out.grid;
    g.*L::tracks = near.*L::tracks;
    g.*L::lines = near.*L::lines;
    g.*L::repeat = near.*L::repeat;
    g.*L::subgrid = near.*L::subgrid;
    MixContext each = c; // single tracks may jump
    each.discrete = nullptr;
    for (size_t i = 0; pairs && i < (g.*L::tracks).size(); ++i) (g.*L::tracks)[i] = mix((x.*L::tracks)[i], (y.*L::tracks)[i], t, each);
    out.grid = std::move(g);
}

// Visible as long as one of both is
void mix_visibility(S& out, const S& a, const S& b, float t, const MixContext&) {
    out.visible = (t < 1.0f && a.visible) || (t > 0.0f && b.visible);
}

// CSS Shapes 1, 3.1.1.2: steps with the same commands. False if they do not fit
bool mix_steps(std::vector<ShapeStep>& to, const std::vector<ShapeStep>& a, const std::vector<ShapeStep>& b, float t, const MixContext& c) {
    if (a.size() != b.size()) return false;
    to = a;
    for (size_t i = 0; i < a.size(); ++i) {
        const ShapeStep &p = a[i], &q = b[i];
        ShapeStep& s = to[i];
        if (p.kind != q.kind || p.by != q.by || p.controls.size() != q.controls.size()) return false;
        s.x = mix(p.x, q.x, t, c);
        s.y = mix(p.y, q.y, t, c);
        for (size_t k = 0; k < s.controls.size(); ++k) {
            if (p.controls[k].from != q.controls[k].from) return false;
            s.controls[k].x = mix(p.controls[k].x, q.controls[k].x, t, c);
            s.controls[k].y = mix(p.controls[k].y, q.controls[k].y, t, c);
        }
        if (p.kind != ShapeStep::Kind::Arc) continue;
        s.rx = mix(p.rx, q.rx, t, c);
        if (!p.ry.is_auto() || !q.ry.is_auto()) s.ry = mix(p.ry.is_auto() ? p.rx : p.ry, q.ry.is_auto() ? q.rx : q.ry, t, c);
        s.angle = mix(p.angle, q.angle, t, c);
        s.clockwise = p.clockwise || q.clockwise;
        s.large = p.large || q.large;
    }
    return true;
}

void mix_clip_path(S& out, const S& a, const S& b, float t, const MixContext& c) {
    using Kind = ClipPath::Kind;
    const ClipPath &p = *a.clip_path, &q = *b.clip_path;
    ClipPath to = t < 0.5f ? p : q;
    const auto drawn = [](const ClipPath& s) { return s.kind == Kind::Path || s.kind == Kind::Shape; };
    bool fits = p.box == q.box && p.even_odd == q.even_odd && (p.kind == q.kind || (drawn(p) && drawn(q)));
    if (fits && t != 0.0f && t != 1.0f) {
        ClipPath by = p;
        if (drawn(p)) {
            const bool text = p.kind == Kind::Path && q.kind == Kind::Path;
            const auto steps = [&](const ClipPath& s) { return s.kind == Kind::Path ? shape_steps(s.path, text ? 1.0f : s.path_scale) : s.steps; };
            by.kind = text ? Kind::Path : Kind::Shape;
            fits = mix_steps(by.steps, steps(p), steps(q), t, c);
            by.path = fits && text ? shape_path(by.steps, 0.0f, 0.0f, 0.0f) : "";
            if (text) by.steps.clear();
        } else if (p.kind == Kind::Inset) {
            for (Length ClipPath::*m : {&ClipPath::inset_t, &ClipPath::inset_r, &ClipPath::inset_b, &ClipPath::inset_l}) by.*m = mix(p.*m, q.*m, t, c);
            CornerStyle corners = p.inset_corners.get();
            const CornerStyle other = q.inset_corners.get();
            for (size_t i = 0; i < 4; ++i) corners.x[i] = mix(corners.x[i], other.x[i], t, c), corners.y[i] = mix(corners.y[i], other.y[i], t, c);
            by.inset_corners.set(corners);
        } else if (p.kind == Kind::Circle || p.kind == Kind::Ellipse) {
            // Keywords of a radius have nothing in between
            fits = !p.rx.is_auto() && !p.ry.is_auto() && !q.rx.is_auto() && !q.ry.is_auto();
            for (Length ClipPath::*m : {&ClipPath::rx, &ClipPath::ry, &ClipPath::cx, &ClipPath::cy}) if (fits) by.*m = mix(p.*m, q.*m, t, c);
            by.placed = p.placed || q.placed;
        } else if (p.kind == Kind::Polygon) {
            fits = p.points.size() == q.points.size();
            for (size_t i = 0; fits && i < by.points.size(); ++i)
                by.points[i] = {mix(p.points[i].first, q.points[i].first, t, c), mix(p.points[i].second, q.points[i].second, t, c)};
        } else {
            fits = p == q;
        }
        if (fits) to = std::move(by);
    }
    if (!fits) c.jump();
    out.clip_path = std::move(to);
}

bool same_fill(const S& a, const S& b) {
    const std::string *x = a.svg.find("fill"), *y = b.svg.find("fill");
    return same_members<&S::svg_fill, &S::svg_fill_current>(a, b) && (x == y || (x && y && *x == *y));
}

// A gradient, a pattern or `none` has nothing between it and something else
void mix_fill(S& out, const S& a, const S& b, float t, const MixContext& c) {
    const auto plain = [](const S& s) { return !s.svg.find("fill") && (s.svg_fill_current || !s.svg_fill.transparent()); };
    if (t != 0.0f && t != 1.0f && plain(a) && plain(b) && !same_fill(a, b)) {
        out.svg_fill = mix(a.svg_fill_current ? a.color : a.svg_fill, b.svg_fill_current ? b.color : b.svg_fill, t, c);
        out.svg_fill_current = false;
        out.svg.set("fill", nullptr);
        return;
    }
    if (!same_fill(a, b)) c.jump();
    const S& s = t < 0.5f ? a : b;
    const std::string* of = s.svg.find("fill");
    const std::string url = of ? *of : std::string(); // `out` may be one of both
    out.svg_fill = s.svg_fill;
    out.svg_fill_current = s.svg_fill_current;
    out.svg.set("fill", url.empty() ? nullptr : &url);
}

std::string length_text(const Length& l, float font) { return computed_length_text(l, font, 16.0f, 0.0f, 0.0f); }

// Joins two values of a property that is kept as text, if both are colors, numbers or lengths
template <typename F>
bool join_items(std::string_view a, std::string_view b, const MixContext& c, std::string& out, F&& join) {
    Color x, y;
    if (parse_css_color_with_current(a, Color::black(), x) && parse_css_color_with_current(b, Color::black(), y)) {
        out = css_color_text(join(x, y));
        return true;
    }
    float v = 0.0f, w = 0.0f;
    if (parse_number(a, v) && parse_number(b, w)) {
        out = number_text(join(v, w));
        return true;
    }
    Length l, m;
    if (!parse_css_length(a, l) || !parse_css_length(b, m) || l.is_auto() || m.is_auto()) return false;
    out = length_text(join(l, m), c.font);
    return true;
}

bool mix_item(std::string_view a, std::string_view b, float t, const MixContext& c, std::string& out) {
    return join_items(a, b, c, out, [&](const auto& x, const auto& y) { return mix(x, y, t, c); });
}

size_t common_multiple(size_t a, size_t b) {
    size_t x = a, y = b;
    while (y) x = std::exchange(y, x % y);
    return a / x * b;
}

void mix_text(std::string_view name, S& out, const S& a, const S& b, float t, const MixContext& c) {
    const std::string *x = a.svg.find(name), *y = b.svg.find(name);
    const auto take = [&](const std::string* from) {
        const std::string copy = from ? *from : std::string(); // `out` may be one of both
        out.svg.set(name, from ? &copy : nullptr);
    };
    if (t == 0.0f || t == 1.0f || x == y || (x && y && *x == *y)) return take(t < 1.0f ? x : y);
    const auto value = [&](const S& s, const std::string* own) { // the current color is another one on each side
        std::string text = own ? *own : std::string(svg_initial_value(name));
        return text == "currentcolor" ? css_color_text(s.color) : text;
    };
    const std::string from = value(a, x), to = value(b, y);
    const auto p = split_items(from, ','), q = split_items(to, ',');
    const bool dashes = name == "stroke-dasharray"; // both start again until they end together
    std::string mixed, valid;
    bool ok = dashes || p.size() == q.size();
    for (size_t i = 0, n = dashes ? common_multiple(p.size(), q.size()) : p.size(); ok && i < n; ++i) {
        std::string one;
        ok = mix_item(p[i % p.size()], q[i % q.size()], t, c, one);
        mixed += (i ? ", " : "") + one;
    }
    const SvgLengthText length = [&](std::string_view s, std::string& text) {
        Length l;
        if (!parse_css_length(s, l)) return false;
        text = length_text(l, c.font);
        return true;
    };
    if (!ok) c.jump();
    else if (parse_svg_value(name, mixed, length, valid)) return out.svg.set(name, &valid);
    take(t < 0.5f ? x : y); // easing may also leave the range of the property
}

// Transforms as text: a matrix would only be right for one size of the box
std::string angle_text(float rad) { return number_text(rad * 180.0f / kPi) + "deg"; }

template <typename T>
std::string numbers_text(const T* v, size_t n, const char* sep) {
    std::string out;
    for (size_t i = 0; i < n; ++i) out += (i ? sep : "") + number_text(static_cast<float>(v[i]));
    return out;
}

// One argument for X, Y and Z where the others are `rest`; two at most if the third is
std::string axes_text(const char* name, TransformOp::Form form, const std::string (&v)[3], const char* rest) {
    using F = TransformOp::Form;
    const bool x = v[0] != rest, y = v[1] != rest, z = v[2] != rest;
    if (form == F::X && !y && !z) return std::string(name) + "X(" + v[0] + ")";
    if (form == F::Y && !x && !z) return std::string(name) + "Y(" + v[1] + ")";
    if (form == F::Z && !x && !y) return std::string(name) + "Z(" + v[2] + ")";
    if (form != F::Solid && !z) return std::string(name) + "(" + v[0] + (v[1] == (*rest == '1' ? v[0] : rest) ? "" : ", " + v[1]) + ")";
    return std::string(name) + "3d(" + v[0] + ", " + v[1] + ", " + v[2] + ")";
}

std::string transform_list_text(const std::vector<TransformOp>& ops, float font) {
    using K = TransformOp::Kind;
    using F = TransformOp::Form;
    std::string out;
    for (const TransformOp& op : ops) {
        out += out.empty() ? "" : " ";
        const float* const v = op.v;
        switch (op.kind) {
        case K::Translate: out += axes_text("translate", op.form, {length_text(op.tx, font), length_text(op.ty, font), number_text(v[2]) + "px"}, "0px"); break;
        case K::Scale: out += axes_text("scale", op.form, {number_text(v[0]), number_text(v[1]), number_text(v[2])}, "1"); break;
        case K::Rotate: out += op.form == F::Solid ? "rotate3d(0, 0, " + number_text(v[1]) + ", " + angle_text(v[2]) + ")" : (op.form == F::Z ? "rotateZ(" : "rotate(") + angle_text(v[0]) + ")"; break;
        case K::Skew:
            if (op.form == F::X && v[1] == 0.0f) out += "skewX(" + angle_text(v[0]) + ")";
            else if (op.form == F::Y && v[0] == 0.0f) out += "skewY(" + angle_text(v[1]) + ")";
            else out += "skew(" + angle_text(v[0]) + ", " + angle_text(v[1]) + ")";
            break;
        case K::Matrix:
            if (op.form == F::Solid) out += "matrix3d(" + numbers_text(v, 2, ", ") + ", 0, 0, " + numbers_text(v + 2, 2, ", ") + ", 0, 0, 0, 0, 1, 0, " + numbers_text(v + 4, 2, ", ") + ", 0, 1)";
            else out += "matrix(" + numbers_text(v, 6, ", ") + ")";
            break;
        case K::Rotate3d:
            if (op.form == F::X && v[0] == 1.0f && v[1] == 0.0f && v[2] == 0.0f) out += "rotateX(" + angle_text(v[3]) + ")";
            else if (op.form == F::Y && v[0] == 0.0f && v[1] == 1.0f && v[2] == 0.0f) out += "rotateY(" + angle_text(v[3]) + ")";
            else out += "rotate3d(" + numbers_text(v, 3, ", ") + ", " + angle_text(v[3]) + ")";
            break;
        case K::Perspective: out += std::isfinite(v[0]) ? "perspective(" + number_text(v[0]) + "px)" : std::string("perspective(none)"); break;
        case K::Matrix3d: {
            double m[16] = {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0};
            if (op.m4) for (size_t i = 0; i < 16; ++i) m[i] = op.m4->m[i % 4][i / 4]; // by columns
            out += "matrix3d(" + numbers_text(m, 16, ", ") + ")";
            break;
        }
        }
    }
    return out.empty() ? "none" : out;
}

// The sum of two values, where there is one; otherwise the new value (CSS Values 4, 3)
template <typename T>
T add(const T&, const T& b, bool, const MixContext&) { return b; }

float add(const float& a, const float& b, bool, const MixContext&) { return a + b; }
int add(const int& a, const int& b, bool, const MixContext&) { return a + b; }

Color add(const Color& a, const Color& b, bool, const MixContext&) {
    const float alpha = std::min(255.0f, static_cast<float>(a.a + b.a));
    if (alpha <= 0.0f) return Color::clear();
    const auto channel = [&](int x, int y) { return static_cast<uint8_t>(std::clamp(std::lround(static_cast<float>(x * a.a + y * b.a) / alpha), 0l, 255l)); };
    return {channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), static_cast<uint8_t>(alpha)};
}

Length add(const Length& a, const Length& b, bool, const MixContext& c) {
    bool none = false;
    MixContext own = c;
    own.discrete = &none;
    const Length zero = Length::px(0.0f), twice = mix(zero, a, 2.0f, own), other = mix(zero, b, 2.0f, own);
    const Length sum = mix(twice, other, 0.5f, own);
    return none ? b : sum;
}

std::vector<BoxShadow> add(const std::vector<BoxShadow>& a, const std::vector<BoxShadow>& b, bool accumulate, const MixContext& c) {
    const bool pairs = accumulate && std::equal(a.begin(), a.begin() + static_cast<ptrdiff_t>(std::min(a.size(), b.size())), b.begin(),
                                                [](const BoxShadow& x, const BoxShadow& y) { return x.inset == y.inset; });
    std::vector<BoxShadow> out = a;
    if (!pairs) {
        out.insert(out.end(), b.begin(), b.end());
        return out;
    }
    for (size_t i = 0; i < b.size(); ++i) {
        if (i >= out.size()) {
            out.push_back(b[i]);
            continue;
        }
        for (float BoxShadow::*m : {&BoxShadow::offset_x, &BoxShadow::offset_y, &BoxShadow::blur, &BoxShadow::spread}) out[i].*m += b[i].*m;
        out[i].color = add(a[i].color, b[i].color, true, c);
    }
    return out;
}

std::shared_ptr<const FilterList> add(const std::shared_ptr<const FilterList>& a, const std::shared_ptr<const FilterList>& b, bool accumulate, const MixContext& c) {
    if (!a || !b) return a ? a : b;
    FilterList out = *a;
    bool pairs = accumulate;
    for (size_t i = 0; pairs && i < b->size(); ++i) {
        const FilterOp& more = (*b)[i];
        if (i >= out.size()) {
            out.push_back(more);
            continue;
        }
        using K = FilterOp::Kind;
        FilterOp& op = out[i];
        pairs = op.kind == more.kind && op.current_color == more.current_color && op.kind != FilterOp::Kind::Url;
        op.amount += more.amount - (op.kind == K::Brightness || op.kind == K::Contrast || op.kind == K::Opacity || op.kind == K::Saturate ? 1.0f : 0.0f);
        op.dx += more.dx;
        op.dy += more.dy;
        op.color = add(op.color, more.color, true, c);
    }
    if (pairs) return std::make_shared<const FilterList>(std::move(out));
    out = *a;
    out.insert(out.end(), b->begin(), b->end());
    return std::make_shared<const FilterList>(std::move(out));
}

// One function of a transform more of the same kind; false where a matrix would be needed
bool add_op(TransformOp& to, const TransformOp& b, const MixContext& c) {
    using K = TransformOp::Kind;
    if (to.kind != b.kind || to.kind == K::Matrix || to.kind == K::Matrix3d || to.kind == K::Perspective) return false;
    if (to.kind == K::Rotate) {
        to = turned(to, b, to.v[0] + b.v[0]);
        return true;
    }
    if (to.kind == K::Rotate3d) {
        if (!std::equal(to.v, to.v + 3, b.v)) return false;
        to.v[3] += b.v[3];
        return true;
    }
    to.tx = add(to.tx, b.tx, true, c);
    to.ty = add(to.ty, b.ty, true, c);
    for (int i = 0; i < 3; ++i) to.v[i] += b.v[i] - (to.kind == K::Scale ? 1.0f : 0.0f);
    return true;
}

std::vector<TransformOp> add(const std::vector<TransformOp>& a, const std::vector<TransformOp>& b, bool accumulate, const MixContext& c) {
    std::vector<TransformOp> out = a;
    bool pairs = accumulate;
    for (size_t i = 0; pairs && i < b.size(); ++i) {
        if (i < out.size()) pairs = add_op(out[i], b[i], c);
        else out.push_back(b[i]);
    }
    if (pairs) return out;
    out = a;
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

// translate, rotate and scale are one function each
template <auto M>
void add_own_op(S& out, const S& a, const S& b, bool accumulate, const MixContext& c) {
    const std::vector<TransformOp> &x = a.*M, &y = b.*M;
    if (x.empty() || y.empty()) {
        out.*M = x.empty() ? y : x;
        return;
    }
    TransformOp op = x[0];
    if (!accumulate && op.kind == TransformOp::Kind::Scale && y[0].kind == op.kind) for (int i = 0; i < 3; ++i) op.v[i] *= y[0].v[i];
    else if (!add_op(op, y[0], c)) op = y[0];
    out.*M = {op};
}

// Lists of dashes and the like are not added
void add_text(std::string_view name, S& out, const S& a, const S& b, const MixContext& c) {
    const std::string *x = a.svg.find(name), *y = b.svg.find(name);
    const auto value = [&](const S& s, const std::string* own) { return !own ? std::string(svg_initial_value(name)) : *own == "currentcolor" ? css_color_text(s.color) : *own; };
    std::string sum = y ? *y : std::string();
    if (name != "stroke-dasharray") join_items(value(a, x), value(b, y), c, sum, [&](const auto& v, const auto& w) { return add(v, w, true, c); });
    out.svg.set(name, sum.empty() ? nullptr : &sum);
}

void add_opacity(S& out, const S& a, const S& b, bool, const MixContext&) { out.opacity = std::min(1.0f, a.opacity + b.opacity); }

template <auto... M>
void add_members(S& out, const S& a, const S& b, bool accumulate, const MixContext& c) { ((out.*M = add(a.*M, b.*M, accumulate, c)), ...); }

struct FieldOps {
    const char* name; // the property, or one of several, as events tell it
    void (*mix)(S&, const S&, const S&, float, const MixContext&);
    bool (*same)(const S&, const S&);
    void (*add)(S&, const S&, const S&, bool, const MixContext&) = nullptr; // the new value counts alone without it
};

template <auto M> bool same_filters(const S& a, const S& b) {
    return a.*M == b.*M || (a.*M && b.*M && *(a.*M) == *(b.*M));
}

template <auto... M>
constexpr FieldOps field(const char* name) { return {name, mix_members<M...>, same_members<M...>, add_members<M...>}; }

template <auto Box, auto Side>
constexpr FieldOps edge(const char* name) {
    return {name, [](S& out, const S& a, const S& b, float t, const MixContext& c) { (out.*Box).*Side = t == 0.0f ? (a.*Box).*Side : t == 1.0f ? (b.*Box).*Side : mix((a.*Box).*Side, (b.*Box).*Side, t, c); },
            [](const S& a, const S& b) { return (a.*Box).*Side == (b.*Box).*Side; },
            [](S& out, const S& a, const S& b, bool accumulate, const MixContext& c) { (out.*Box).*Side = add((a.*Box).*Side, (b.*Box).*Side, accumulate, c); }};
}

// One of the corners, clockwise
template <size_t I>
constexpr FieldOps corner(const char* name) {
    return {name, [](S& out, const S& a, const S& b, float t, const MixContext& c) {
                const CornerStyle from = a.corners.get(), to = b.corners.get();
                CornerStyle all = out.corners.get();
                for (std::array<Length, 4> CornerStyle::*m : {&CornerStyle::x, &CornerStyle::y})
                    (all.*m)[I] = t == 0.0f ? (from.*m)[I] : t == 1.0f ? (to.*m)[I] : mix((from.*m)[I], (to.*m)[I], t, c);
                out.corners.set(all);
            },
            [](const S& a, const S& b) {
                if (a.corners.p == b.corners.p) return true;
                const CornerStyle x = a.corners.get(), y = b.corners.get();
                return x.x[I] == y.x[I] && x.y[I] == y.y[I];
            },
            [](S& out, const S& a, const S& b, bool accumulate, const MixContext& c) {
                const CornerStyle from = a.corners.get(), to = b.corners.get();
                CornerStyle all = out.corners.get();
                for (std::array<Length, 4> CornerStyle::*m : {&CornerStyle::x, &CornerStyle::y}) (all.*m)[I] = add((from.*m)[I], (to.*m)[I], accumulate, c);
                out.corners.set(all);
            }};
}

// Properties that only make sense together share a field
enum Field : uint8_t {
    kOpacity, kBackgroundColor, kBackgroundImage, kColor, kTransform, kTranslate, kRotate, kScale, kTransformOrigin, kPerspective, kPerspectiveOrigin, kClipPath, kFilter, kBackdrop, kMask,
    kShadow, kBorderTopColor, kBorderRightColor, kBorderBottomColor, kBorderLeftColor, kBorderTopWidth, kBorderRightWidth, kBorderBottomWidth,
    kBorderLeftWidth, kTopLeftRadius, kTopRightRadius, kBottomRightRadius, kBottomLeftRadius, kOutline, kOutlineWidth, kOutlineOffset, kWidth, kHeight, kMinWidth, kMaxWidth, kMinHeight, kMaxHeight, kTop, kRight, kBottom, kLeft,
    kMarginTop, kMarginRight, kMarginBottom, kMarginLeft, kPaddingTop, kPaddingRight, kPaddingBottom, kPaddingLeft,
    kVisibility, kLetterSpacing, kWordSpacing, kTextIndent, kFontSize, kLineHeight, kFontWeight, kZIndex, kFill, kFlexGrow, kFlexShrink,
    kFlexBasis, kRowGap, kColGap, kPointerEvents, kDisplay, kGridColumns, kGridRows, kFields
};
static_assert(kFields <= FieldSet::kTextField);

constexpr FieldOps kOps[] = {
    {"opacity", mix_opacity, same_members<&S::opacity>, add_opacity},
    field<&S::background>("background-color"),
    field<&S::bg>("background-image"),
    field<&S::color>("color"),
    field<&S::transforms>("transform"),
    {"translate", mix_members<&S::own_translate>, same_members<&S::own_translate>, add_own_op<&S::own_translate>},
    {"rotate", mix_members<&S::own_rotate>, same_members<&S::own_rotate>, add_own_op<&S::own_rotate>},
    {"scale", mix_members<&S::own_scale>, same_members<&S::own_scale>, add_own_op<&S::own_scale>},
    field<&S::transform_origin_x, &S::transform_origin_y, &S::transform_origin_z>("transform-origin"),
    {"perspective", mix_perspective, same_members<&S::perspective>},
    field<&S::perspective_origin_x, &S::perspective_origin_y>("perspective-origin"),
    {"clip-path", mix_clip_path, same_members<&S::clip_path>},
    {"filter", mix_members<&S::filters>, same_filters<&S::filters>, add_members<&S::filters>},
    {"backdrop-filter", mix_members<&S::backdrop_filters>, same_filters<&S::backdrop_filters>, add_members<&S::backdrop_filters>},
    field<&S::mask>("mask"),
    field<&S::shadows>("box-shadow"),
    field<&S::border_top_color>("border-top-color"),
    field<&S::border_right_color>("border-right-color"),
    field<&S::border_bottom_color>("border-bottom-color"),
    field<&S::border_left_color>("border-left-color"),
    field<&S::border_top>("border-top-width"),
    field<&S::border_right>("border-right-width"),
    field<&S::border_bottom>("border-bottom-width"),
    field<&S::border_left>("border-left-width"),
    corner<0>("border-top-left-radius"),
    corner<1>("border-top-right-radius"),
    corner<2>("border-bottom-right-radius"),
    corner<3>("border-bottom-left-radius"),
    field<&S::outline_color>("outline-color"),
    field<&S::outline_width, &S::outline_style>("outline-width"),
    field<&S::outline_offset>("outline-offset"),
    field<&S::width>("width"),
    field<&S::height>("height"),
    field<&S::min_width>("min-width"),
    field<&S::max_width>("max-width"),
    field<&S::min_height>("min-height"),
    field<&S::max_height>("max-height"),
    field<&S::top>("top"),
    field<&S::right>("right"),
    field<&S::bottom>("bottom"),
    field<&S::left>("left"),
    edge<&S::margin, &Edges::top>("margin-top"),
    edge<&S::margin, &Edges::right>("margin-right"),
    edge<&S::margin, &Edges::bottom>("margin-bottom"),
    edge<&S::margin, &Edges::left>("margin-left"),
    edge<&S::padding, &Edges::top>("padding-top"),
    edge<&S::padding, &Edges::right>("padding-right"),
    edge<&S::padding, &Edges::bottom>("padding-bottom"),
    edge<&S::padding, &Edges::left>("padding-left"),
    {"visibility", mix_visibility, same_members<&S::visible>},
    field<&S::letter_spacing>("letter-spacing"),
    field<&S::word_spacing>("word-spacing"),
    field<&S::text_indent>("text-indent"),
    field<&S::font_size>("font-size"),
    {"line-height", mix_line_height, same_members<&S::line_height, &S::line_height_px>},
    field<&S::font_weight>("font-weight"),
    field<&S::z_index, &S::z_index_auto>("z-index"),
    {"fill", mix_fill, same_fill},
    field<&S::flex_grow>("flex-grow"),
    field<&S::flex_shrink>("flex-shrink"),
    field<&S::flex_basis>("flex-basis"),
    field<&S::row_gap>("row-gap"),
    field<&S::col_gap>("column-gap"),
    field<&S::pointer_events_none>("pointer-events"),
    {"display", mix_display, same_members<&S::display>},
    {"grid-template-columns", mix_tracks<false>, same_tracks<false>},
    {"grid-template-rows", mix_tracks<true>, same_tracks<true>},
};
static_assert(std::size(kOps) == kFields);

void mix_field(size_t f, S& out, const S& a, const S& b, float t, const MixContext& c) {
    if (f < kFields) kOps[f].mix(out, a, b, t, c);
    else mix_text(text_property_name(f - FieldSet::kTextField), out, a, b, t, c);
}

void add_field(size_t f, S& out, const S& a, const S& b, bool accumulate, const MixContext& c) {
    if (f >= kFields) add_text(text_property_name(f - FieldSet::kTextField), out, a, b, c);
    else if (kOps[f].add) kOps[f].add(out, a, b, accumulate, c);
    else mix_field(f, out, b, b, 0.0f, c);
}

bool same_field(size_t f, const S& a, const S& b) {
    if (f < kFields) return kOps[f].same(a, b);
    if (a.svg.p == b.svg.p) return true;
    const std::string_view name = text_property_name(f - FieldSet::kTextField);
    const std::string *x = a.svg.find(name), *y = b.svg.find(name);
    return x == y || (x && y && *x == *y);
}

template <typename F>
void for_each_field(const FieldSet& fields, F&& f) {
    for (size_t i = 0; i < std::size(fields.bits); ++i)
        for (uint64_t left = fields.bits[i]; left; left &= left - 1) f(i * 64 + static_cast<size_t>(__builtin_ctzll(left)));
}

FieldSet fields_of(PropId pid, std::string_view name, const ComputedStyle& st) {
    if (const PhysicalProp physical = physical_prop(pid, st); physical.first != pid)
        return fields_of(physical.first, {}, st) | (physical.second != PropId::Unknown ? fields_of(physical.second, {}, st) : FieldSet{});
    if (const size_t text = text_property_index(name); text < text_property_count() && pid != PropId::Visibility && pid != PropId::PointerEvents)
        return FieldSet::of(FieldSet::kTextField + text);
    auto bits = [](auto... f) { return (FieldSet::of(f) | ...); };
    using P = PropId;
    switch (pid) {
    case P::Opacity: return bits(kOpacity);
    case P::Background: return bits(kBackgroundColor, kBackgroundImage);
    case P::BackgroundColor: return bits(kBackgroundColor);
    case P::BackgroundImage: case P::BackgroundSize: case P::BackgroundPosition: case P::BackgroundPositionX: case P::BackgroundPositionY:
    case P::BackgroundRepeat: case P::BackgroundOrigin: case P::BackgroundClip: case P::BackgroundAttachment: case P::BackgroundBlendMode: return bits(kBackgroundImage);
    case P::Color: return bits(kColor);
    case P::Transform: return bits(kTransform);
    case P::Translate: return bits(kTranslate);
    case P::Rotate: return bits(kRotate);
    case P::Scale: return bits(kScale);
    case P::TransformOrigin: return bits(kTransformOrigin);
    case P::Perspective: return bits(kPerspective);
    case P::PerspectiveOrigin: return bits(kPerspectiveOrigin);
    case P::ClipPath: return bits(kClipPath);
    case P::Filter: return bits(kFilter);
    case P::BackdropFilter: return bits(kBackdrop);
    case P::SvgStyle: return bits(kMask);
    case P::BoxShadow: return bits(kShadow);
    case P::Border: return bits(kBorderTopColor, kBorderRightColor, kBorderBottomColor, kBorderLeftColor, kBorderTopWidth, kBorderRightWidth, kBorderBottomWidth,
                                kBorderLeftWidth);
    case P::BorderColor: return bits(kBorderTopColor, kBorderRightColor, kBorderBottomColor, kBorderLeftColor);
    case P::BorderTopColor: return bits(kBorderTopColor);
    case P::BorderRightColor: return bits(kBorderRightColor);
    case P::BorderBottomColor: return bits(kBorderBottomColor);
    case P::BorderLeftColor: return bits(kBorderLeftColor);
    case P::BorderWidth: return bits(kBorderTopWidth, kBorderRightWidth, kBorderBottomWidth, kBorderLeftWidth);
    case P::BorderTop: return bits(kBorderTopColor, kBorderTopWidth);
    case P::BorderRight: return bits(kBorderRightColor, kBorderRightWidth);
    case P::BorderBottom: return bits(kBorderBottomColor, kBorderBottomWidth);
    case P::BorderLeft: return bits(kBorderLeftColor, kBorderLeftWidth);
    case P::BorderTopWidth: return bits(kBorderTopWidth);
    case P::BorderRightWidth: return bits(kBorderRightWidth);
    case P::BorderBottomWidth: return bits(kBorderBottomWidth);
    case P::BorderLeftWidth: return bits(kBorderLeftWidth);
    case P::BorderRadius: return bits(kTopLeftRadius, kTopRightRadius, kBottomRightRadius, kBottomLeftRadius);
    case P::BorderTopLeftRadius: return bits(kTopLeftRadius);
    case P::BorderTopRightRadius: return bits(kTopRightRadius);
    case P::BorderBottomRightRadius: return bits(kBottomRightRadius);
    case P::BorderBottomLeftRadius: return bits(kBottomLeftRadius);
    case P::Outline: return bits(kOutline, kOutlineWidth);
    case P::OutlineColor: return bits(kOutline);
    case P::OutlineWidth: case P::OutlineStyle: return bits(kOutlineWidth);
    case P::OutlineOffset: return bits(kOutlineOffset);
    case P::Width: return bits(kWidth);
    case P::Height: return bits(kHeight);
    case P::MinWidth: return bits(kMinWidth);
    case P::MaxWidth: return bits(kMaxWidth);
    case P::MinHeight: return bits(kMinHeight);
    case P::MaxHeight: return bits(kMaxHeight);
    case P::Top: return bits(kTop);
    case P::Bottom: return bits(kBottom);
    case P::Right: return bits(kRight);
    case P::Left: return bits(kLeft);
    case P::Inset: return bits(kTop, kRight, kBottom, kLeft);
    case P::Margin: return bits(kMarginTop, kMarginRight, kMarginBottom, kMarginLeft);
    case P::MarginTop: return bits(kMarginTop);
    case P::MarginBottom: return bits(kMarginBottom);
    case P::MarginRight: return bits(kMarginRight);
    case P::MarginLeft: return bits(kMarginLeft);
    case P::Padding: return bits(kPaddingTop, kPaddingRight, kPaddingBottom, kPaddingLeft);
    case P::PaddingTop: return bits(kPaddingTop);
    case P::PaddingBottom: return bits(kPaddingBottom);
    case P::PaddingRight: return bits(kPaddingRight);
    case P::PaddingLeft: return bits(kPaddingLeft);
    case P::Visibility: return bits(kVisibility);
    case P::LetterSpacing: return bits(kLetterSpacing);
    case P::WordSpacing: return bits(kWordSpacing);
    case P::TextIndent: return bits(kTextIndent);
    case P::FontSize: return bits(kFontSize);
    case P::LineHeight: return bits(kLineHeight);
    case P::FontWeight: return bits(kFontWeight);
    case P::ZIndex: return bits(kZIndex);
    case P::Fill: return bits(kFill);
    case P::Flex: return bits(kFlexGrow, kFlexShrink, kFlexBasis);
    case P::FlexGrow: return bits(kFlexGrow);
    case P::FlexShrink: return bits(kFlexShrink);
    case P::FlexBasis: return bits(kFlexBasis);
    case P::Gap: return bits(kRowGap, kColGap);
    case P::RowGap: return bits(kRowGap);
    case P::ColumnGap: return bits(kColGap);
    case P::PointerEvents: return bits(kPointerEvents);
    case P::GridTemplateColumns: return bits(kGridColumns);
    case P::GridTemplateRows: return bits(kGridRows);
    case P::Grid: case P::GridTemplate: return bits(kGridColumns, kGridRows);
    default: return {};
    }
}

} // namespace

KeyframeEffect make_keyframe_effect(const KeyframesRule& rule, const TimingFunction& timing, AnimationComposition composition, const ComputedStyle& base, const ComputedStyle* parent,
                                    float root_font, const MediaEnv& env) {
    KeyframeEffect out;
    out.timing = timing;
    for (const KeyframeStop& s : rule.stops) {
        // Rules for the same place add up
        const bool more = !out.stops.empty() && out.stops.back().offset == s.offset;
        KeyframeEffect::Stop stop = more ? out.stops.back() : KeyframeEffect::Stop{s.offset, {}, timing, composition, nullptr, false};
        ComputedStyle st = more ? *stop.style : base;
        std::vector<const Declaration*> decls;
        for (const Declaration& d : s.declarations) {
            if (d.important) continue;
            if (d.prop_id == PropId::AnimationTimingFunction) {
                parse_timing_function(trim_view(d.value), stop.timing);
            } else if (d.prop_id == PropId::AnimationComposition) {
                stop.own_composition |= parse_composition(trim_view(d.value), stop.composition);
            } else if (d.prop_id == PropId::Custom) {
                std::string value;
                if (!contains_var(d.value)) value = trim_view(d.value);
                else if (!replace_vars(trim_view(d.value), base.custom_props.get(), value)) continue;
                auto it = std::find_if(out.customs.begin(), out.customs.end(), [&](const KeyframeEffect::Custom& c) { return c.name == d.property; });
                if (it == out.customs.end()) it = out.customs.insert(it, {d.property, false, false, {}});
                it->stops.push_back({s.offset, stop.timing, std::move(value)});
            } else if (const FieldSet f = fields_of(d.prop_id, d.property, base)) {
                stop.fields |= f;
                decls.push_back(&d);
            }
        }
        apply_declarations(st, parent, decls, root_font, env);
        stop.style = std::make_shared<const ComputedStyle>(std::move(st));
        out.fields |= stop.fields;
        if (more) out.stops.back() = std::move(stop);
        else out.stops.push_back(std::move(stop));
    }
    return out;
}

// The eased way from one stop to the next. The easing of a whole animation may leave its range.
static float way_between(float x0, float x1, const TimingFunction& timing, float progress) {
    const float way = (progress - x0) / (x1 - x0);
    return progress < 0.0f || progress > 1.0f ? way : timing.at(std::clamp(way, 0.0f, 1.0f));
}

std::string custom_value(const KeyframeEffect& effect, const KeyframeEffect::Custom& custom, const std::string& base, float progress, const ComputedStyle& st,
                         float root_font, const MediaEnv& env) {
    const KeyframeEffect::Custom::Stop *from = nullptr, *to = nullptr;
    for (const auto& s : custom.stops) {
        if (s.offset <= std::max(progress, 0.0f) && s.offset < 1.0f) from = &s;
        else if (!to || to->offset == s.offset) to = &s;
    }
    const float t = way_between(from ? from->offset : 0.0f, to ? to->offset : 1.0f, from ? from->timing : effect.timing, progress);
    const std::string &a = from ? from->value : base, &b = to ? to->value : base;
    std::string out;
    if (custom.typed && a != b) {
        const MixContext c{st.font_size, root_font, env.vw, env.vh};
        float x = 0.0f, y = 0.0f;
        if (parse_number(a, x) && parse_number(b, y)) return number_text(custom.whole ? std::round(mix(x, y, t, c)) : mix(x, y, t, c));
        if (parse_degrees(a, x) && parse_degrees(b, y)) return number_text(mix(x, y, t, c)) + "deg";
        if (mix_item(a, b, t, c, out)) return out;
    }
    return t < 0.5f ? a : b;
}

void apply_keyframes(ComputedStyle& st, const KeyframeEffect& effect, const ComputedStyle& base, float progress, float root_font, const MediaEnv& env) {
    const MixContext c{base.font_size, root_font, env.vw, env.vh};
    for_each_field(effect.fields, [&](size_t f) {
        // The neighbours that set this property; without one it is the style without the animation
        const KeyframeEffect::Stop *from = nullptr, *to = nullptr;
        for (const KeyframeEffect::Stop& s : effect.stops) {
            if (!s.fields.has(f)) continue;
            if (s.offset <= std::max(progress, 0.0f) && s.offset < 1.0f) from = &s;
            else if (!to) to = &s;
        }
        const float x0 = from ? from->offset : 0.0f, x1 = to ? to->offset : 1.0f;
        const TimingFunction& timing = from ? from->timing : effect.timing;
        const float t = way_between(x0, x1, timing, progress);
        if (from && to && from->composition != AnimationComposition::Replace && from->composition == to->composition) { // in one, so that nothing in between is cut off
            ComputedStyle between = base;
            mix_field(f, between, *from->style, *to->style, t, c);
            return add_field(f, st, base, between, from->composition == AnimationComposition::Accumulate, c);
        }
        // What is added to the value below
        std::optional<ComputedStyle> sum[2];
        const auto joined = [&](const KeyframeEffect::Stop* s, std::optional<ComputedStyle>& own) -> const ComputedStyle& {
            if (!s) return base;
            if (s->composition == AnimationComposition::Replace) return *s->style;
            own = base;
            add_field(f, *own, base, *s->style, s->composition == AnimationComposition::Accumulate, c);
            return *own;
        };
        mix_field(f, st, joined(from, sum[0]), joined(to, sum[1]), t, c);
    });
}

void reset_animated(ComputedStyle& st, const ComputedStyle& base, const FieldSet& fields) {
    for_each_field(fields, [&](size_t f) { mix_field(f, st, base, base, 0.0f, {}); });
}

bool are_effects(const FieldSet& fields) {
    constexpr FieldSet effects = FieldSet::of(kOpacity) | FieldSet::of(kTransform) | FieldSet::of(kTranslate) | FieldSet::of(kRotate) | FieldSet::of(kScale);
    return !(fields & ~effects);
}

void copy_effects(ComputedStyle& to, const ComputedStyle& from) {
    to.opacity = from.opacity;
    for (const size_t f : {kTransform, kTranslate, kRotate, kScale}) kOps[f].mix(to, from, from, 0.0f, {});
}

bool same_transform(const ComputedStyle& a, const ComputedStyle& b) {
    for (const size_t f : {kTransform, kTranslate, kRotate, kScale}) if (!kOps[f].same(a, b)) return false;
    return true;
}

bool same_place(const ComputedStyle& a, const ComputedStyle& b) {
    for (size_t f = kWidth; f <= kPaddingLeft; ++f) if (!kOps[f].same(a, b)) return false;
    return kOps[kFlexBasis].same(a, b);
}

FieldSet transition_fields(std::string_view property, const ComputedStyle& st) {
    if (ascii_ieq(property, "all")) return FieldSet::all();
    const std::string name = ascii_lower(property);
    if (name == "display") return FieldSet::of(kDisplay);
    return fields_of(lookup_prop_id(name), name, st);
}

FieldSet differing_fields(const ComputedStyle& a, const ComputedStyle& b) {
    FieldSet out;
    for (size_t f = 0; f < kFields; ++f) if (!kOps[f].same(a, b)) out |= FieldSet::of(f);
    if (a.svg.p != b.svg.p)
        for (size_t f = FieldSet::kTextField; f < FieldSet::kTextField + text_property_count(); ++f) if (!same_field(f, a, b)) out |= FieldSet::of(f);
    return out;
}

std::string_view field_name(size_t field) { return field < kFields ? kOps[field].name : text_property_name(field - FieldSet::kTextField); }

bool mix_fields(ComputedStyle& st, const ComputedStyle& from, const ComputedStyle& to, const FieldSet& fields, float t, float root_font, const MediaEnv& env) {
    bool discrete = false;
    const MixContext c{to.font_size, root_font, env.vw, env.vh, &discrete};
    for_each_field(fields, [&](size_t f) { mix_field(f, st, from, to, t, c); });
    return !discrete;
}

void svg_field_values(const ComputedStyle& st, const FieldSet& fields, std::vector<std::pair<std::string, std::string>>& out) {
    const auto length = [&](const Length& l) { return length_text(l, st.font_size); };
    for_each_field(fields, [&](size_t f) {
        std::string value;
        switch (f) {
        case kOpacity: value = number_text(st.opacity); break;
        case kColor: value = css_color_text(st.color); break;
        case kTransform: value = transform_list_text(st.transforms, st.font_size); break;
        case kTranslate: case kRotate: case kScale: painted_property_text(st, field_name(f), nullptr, [](std::string_view url) { return std::string(url); }, value); break;
        case kTransformOrigin: value = length(st.transform_origin_x) + " " + length(st.transform_origin_y); break;
        case kVisibility: value = st.visible ? "visible" : "hidden"; break;
        case kFill:
            if (const std::string* url = st.svg.find("fill")) value = *url;
            else value = st.svg_fill_current ? "currentcolor" : st.svg_fill.transparent() ? "none" : css_color_text(st.svg_fill);
            break;
        default: {
            if (f < kFields) return; // nothing that is painted there
            const std::string* own = st.svg.find(field_name(f));
            value = own ? *own : std::string(svg_initial_value(field_name(f)));
        }
        }
        out.emplace_back(field_name(f), std::move(value));
    });
}

void field_values(const ComputedStyle& st, const FieldSet& fields, std::vector<std::pair<std::string, std::string>>& out) {
    const std::pair<size_t, const Length*> lengths[] = {
        {kWidth, &st.width}, {kHeight, &st.height}, {kMinWidth, &st.min_width}, {kMaxWidth, &st.max_width}, {kMinHeight, &st.min_height}, {kMaxHeight, &st.max_height},
        {kTop, &st.top}, {kRight, &st.right}, {kBottom, &st.bottom}, {kLeft, &st.left}, {kMarginTop, &st.margin.top}, {kMarginRight, &st.margin.right},
        {kMarginBottom, &st.margin.bottom}, {kMarginLeft, &st.margin.left}, {kPaddingTop, &st.padding.top}, {kPaddingRight, &st.padding.right},
        {kPaddingBottom, &st.padding.bottom}, {kPaddingLeft, &st.padding.left}, {kTextIndent, &st.text_indent}, {kFlexBasis, &st.flex_basis},
        {kRowGap, &st.row_gap}, {kColGap, &st.col_gap}};
    const auto text = [&](size_t f) -> std::string {
        for (const auto& [field, l] : lengths)
            if (field == f) return l->is_auto() && (f == kMaxWidth || f == kMaxHeight) ? "none" : l->is_auto() && (f == kRowGap || f == kColGap) ? "normal" : length_text(*l, st.font_size);
        switch (f) {
        case kBackgroundColor: return css_color_text(st.background);
        case kBorderTopColor: return css_color_text(st.border_top_color);
        case kBorderRightColor: return css_color_text(st.border_right_color);
        case kBorderBottomColor: return css_color_text(st.border_bottom_color);
        case kBorderLeftColor: return css_color_text(st.border_left_color);
        case kBorderTopWidth: return css_px_text(st.border_top);
        case kBorderRightWidth: return css_px_text(st.border_right);
        case kBorderBottomWidth: return css_px_text(st.border_bottom);
        case kBorderLeftWidth: return css_px_text(st.border_left);
        case kTopLeftRadius: case kTopRightRadius: case kBottomRightRadius: case kBottomLeftRadius: {
            const CornerStyle c = st.corners.get();
            const std::string x = length_text(c.x[f - kTopLeftRadius], st.font_size), y = length_text(c.y[f - kTopLeftRadius], st.font_size);
            return x == y ? x : x + " " + y;
        }
        case kFontSize: return css_px_text(st.font_size);
        case kLineHeight: return st.line_height < 0.0f ? "normal" : st.line_height_px >= 0.0f ? css_px_text(st.line_height_px) : css_px_text(st.line_height * st.font_size);
        case kFontWeight: return number_text(static_cast<float>(st.font_weight));
        case kZIndex: return st.z_index_auto ? "auto" : std::to_string(st.z_index);
        case kFlexGrow: return number_text(st.flex_grow);
        case kFlexShrink: return number_text(st.flex_shrink);
        case kPointerEvents: return st.pointer_events_none ? "none" : "auto";
        case kDisplay: return std::string(display_name(st.display));
        case kGridColumns: case kGridRows: return grid_tracks_text(st, f == kGridRows, nullptr);
        default: {
            std::string out;
            painted_property_text(st, f == kMask ? "mask-image" : field_name(f), nullptr, [](std::string_view url) { return std::string(url); }, out);
            return out;
        }
        }
    };
    for_each_field(fields, [&](size_t f) {
        const size_t count = out.size();
        svg_field_values(st, FieldSet::of(f), out);
        if (out.size() == count) out.emplace_back(field_name(f), text(f));
        if (f < kFields && st.zoom != 1.0f) out.back().second = unzoomed_text(out.back().second, st.zoom);
    });
}

std::vector<KeyframeText> keyframe_texts(const KeyframeEffect& effect, const ComputedStyle& base) {
    std::vector<KeyframeText> out;
    const std::string easing = effect.timing.str();
    for (const KeyframeEffect::Stop& s : effect.stops) {
        KeyframeText& k = out.emplace_back(KeyframeText{s.offset, s.timing.str(), s.own_composition ? std::string(kCompositions[static_cast<size_t>(s.composition)]) : "auto", {}});
        field_values(*s.style, s.fields, k.values);
        for (const KeyframeEffect::Custom& c : effect.customs)
            for (const auto& v : c.stops) if (v.offset == s.offset) k.values.emplace_back(c.name, v.value);
    }
    for (const float end : {0.0f, 1.0f}) {
        FieldSet there;
        for (const KeyframeEffect::Stop& s : effect.stops) if (s.offset == end) there |= s.fields;
        std::vector<std::pair<std::string, std::string>> missing;
        field_values(base, effect.fields & ~there, missing);
        for (const KeyframeEffect::Custom& c : effect.customs) {
            if (std::any_of(c.stops.begin(), c.stops.end(), [&](const auto& v) { return v.offset == end; })) continue;
            const std::string* v = base.custom_props ? base.custom_props->lookup(c.name) : nullptr;
            missing.emplace_back(c.name, v ? *v : std::string());
        }
        if (missing.empty()) continue;
        auto at = std::find_if(out.begin(), out.end(), [&](const KeyframeText& k) { return k.offset == end && k.composite == "auto" && k.easing == easing; });
        if (at == out.end()) at = out.insert(std::find_if(out.begin(), out.end(), [&](const KeyframeText& k) { return k.offset > end; }), {end, easing, "replace", {}});
        at->values.insert(at->values.end(), missing.begin(), missing.end());
    }
    return out;
}

bool inherited_values_differ(const ComputedStyle& a, const ComputedStyle& b) {
    return a.visible != b.visible || a.letter_spacing != b.letter_spacing || a.word_spacing != b.word_spacing || a.text_indent != b.text_indent || a.font_size != b.font_size ||
           a.line_height != b.line_height || a.line_height_px != b.line_height_px || a.font_weight != b.font_weight ||
           a.svg_fill != b.svg_fill || a.svg_fill_current != b.svg_fill_current || (a.svg.p != b.svg.p && a.svg.inherited() != b.svg.inherited());
}

} // namespace brwsr
