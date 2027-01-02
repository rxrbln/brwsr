// Time and values of CSS animations (CSS Animations 1, CSS Easing 2); included by css/style.h
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/css.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

struct ComputedStyle;
struct AnimationTimelines; // css/style.h

// animation-timeline and animation-range-*, null for the initial values; compared by value
struct TimelinesRef {
    std::shared_ptr<const AnimationTimelines> p;
    bool operator==(const TimelinesRef& o) const;
};

// Items between `sep` outside of brackets
std::vector<std::string_view> split_items(std::string_view s, char sep);

struct TimingFunction {
    enum class Kind : uint8_t { Cubic, Steps, Linear };
    float p[4] = {0.25f, 0.1f, 0.25f, 1.0f}; // `ease`
    std::vector<std::pair<float, float>> points; // of linear(), none for the straight line
    int  steps = 1;
    Kind kind = Kind::Cubic;
    bool jump_start = false, jump_end = true;

    float at(float t) const;
    std::string str() const;
    bool operator==(const TimingFunction&) const = default;
};
bool parse_timing_function(std::string_view s, TimingFunction& out);

enum class AnimationDirection : uint8_t { Normal, Reverse, Alternate, AlternateReverse };
enum class AnimationFill : uint8_t { None, Forwards, Backwards, Both };

// The names give the number of animations; shorter lists of the other properties start again.
struct AnimationStyle {
    std::vector<std::string> names;
    static constexpr double kAutoDuration = -1.0; // 0, or with a timeline of a scroller what fills the range
    std::vector<double> durations, delays, iterations; // seconds, seconds, times
    double duration_at(size_t i) const { return std::max(0.0, at(durations, i, kAutoDuration)); }
    std::vector<AnimationDirection> directions;
    std::vector<AnimationFill> fills;
    std::vector<AnimationComposition> compositions;
    std::vector<bool> paused;
    std::vector<TimingFunction> timings;
    TimelinesRef timelines;
    static constexpr uint32_t kTreeOfElement = UINT32_MAX;
    uint32_t tree = kTreeOfElement; // the one of the rule, in which the names count: the id of its host, 0 for the document

    template <typename T>
    static T at(const std::vector<T>& list, size_t i, std::type_identity_t<T> initial) { return list.empty() ? initial : T(list[i % list.size()]); }
    bool operator==(const AnimationStyle&) const = default;
};
bool parse_animation_property(AnimationStyle& a, PropId pid, std::string_view value);
void copy_animation_property(AnimationStyle& to, const AnimationStyle& from, PropId pid);

// Likewise for transitions; no name stands for `all`
struct TransitionStyle {
    std::vector<std::string> properties;
    std::vector<double> durations, delays;
    std::vector<TimingFunction> timings;
    std::vector<bool> discrete; // transition-behavior: allow-discrete

    bool operator==(const TransitionStyle&) const = default;
};
bool parse_transition_property(TransitionStyle& a, PropId pid, std::string_view value);
void copy_transition_property(TransitionStyle& to, const TransitionStyle& from, PropId pid);

// Shared between copies of a style, compared by value
struct TransitionStyleRef {
    std::shared_ptr<const TransitionStyle> p;

    explicit operator bool() const { // whether anything takes time
        auto positive = [](float v) { return v > 0.0f; };
        return p && (std::any_of(p->durations.begin(), p->durations.end(), positive) || std::any_of(p->delays.begin(), p->delays.end(), positive));
    }
    bool operator==(const TransitionStyleRef& o) const { return p == o.p || (p ? *p : TransitionStyle{}) == (o.p ? *o.p : TransitionStyle{}); }
};

struct AnimationStyleRef {
    std::shared_ptr<const AnimationStyle> p;

    explicit operator bool() const { return p && std::any_of(p->names.begin(), p->names.end(), [](const std::string& n) { return !n.empty(); }); }
    const AnimationStyle* operator->() const { return p.get(); }
    bool operator==(const AnimationStyleRef& o) const { return p == o.p || (p ? *p : AnimationStyle{}) == (o.p ? *o.p : AnimationStyle{}); }
};

// Computed value of an animation or transition property; false for others
bool animation_property_text(const ComputedStyle& st, PropId pid, std::string& out);

// Where an animation is after `local` seconds, which count from the end of its delay
struct AnimationMoment {
    enum class Phase : uint8_t { Before, Active, After };
    Phase phase = Phase::Before;
    bool  in_effect = false;
    float progress = 0.0f; // of the keyframes
    float iteration = 0.0f;
    double elapsed = 0.0;
};
// `length`: of one iteration, if it is not that of the style
AnimationMoment animation_moment(const AnimationStyle& a, size_t index, double local, bool backwards = false, // `backwards`: time goes to 0
                                 double first_iteration = 0.0, double length = -1.0);

// A set of numbered parts of a style: its fields, and from kTextField on the properties of svg_values.h
struct FieldSet {
    static constexpr size_t kTextField = 72, kWords = 3, kSize = kWords * 64;
    std::array<uint64_t, kWords> bits = {};

    static constexpr FieldSet of(size_t f) { FieldSet s; s.bits[f / 64] = uint64_t{1} << (f % 64); return s; }
    static constexpr FieldSet all() { FieldSet s; for (uint64_t& w : s.bits) w = ~uint64_t{0}; return s; }
    constexpr bool has(size_t f) const { return bits[f / 64] >> (f % 64) & 1u; }
    constexpr explicit operator bool() const { for (const uint64_t w : bits) if (w) return true; return false; }
    constexpr FieldSet& operator|=(const FieldSet& o) { for (size_t i = 0; i < kWords; ++i) bits[i] |= o.bits[i]; return *this; }
    constexpr FieldSet& operator&=(const FieldSet& o) { for (size_t i = 0; i < kWords; ++i) bits[i] &= o.bits[i]; return *this; }
    constexpr FieldSet operator|(FieldSet o) const { return o |= *this; }
    constexpr FieldSet operator&(FieldSet o) const { return o &= *this; }
    constexpr FieldSet operator~() const { FieldSet s; for (size_t i = 0; i < kWords; ++i) s.bits[i] = ~bits[i]; return s; }
};

// What the keyframes make of the style of one element
struct KeyframeEffect {
    struct Stop {
        float offset = 0.0f;
        FieldSet fields; // what it sets
        TimingFunction timing;
        AnimationComposition composition = AnimationComposition::Replace;
        std::shared_ptr<const ComputedStyle> style;
        bool own_composition = false; // the keyframe tells it, not the animation
    };
    // A custom property; what is declared with a syntax may have values in between
    struct Custom {
        struct Stop { float offset = 0.0f; TimingFunction timing; std::string value; };
        std::string name;
        bool typed = false, whole = false; // whole numbers
        std::vector<Stop> stops;
    };
    TimingFunction timing; // up to the first stop
    std::vector<Stop> stops;
    FieldSet fields;
    std::vector<Custom> customs;
};
std::string custom_value(const KeyframeEffect& effect, const KeyframeEffect::Custom& custom, const std::string& base, float progress, const ComputedStyle& st,
                         float root_font, const MediaEnv& env);
KeyframeEffect make_keyframe_effect(const KeyframesRule& rule, const TimingFunction& timing, AnimationComposition composition, const ComputedStyle& base, const ComputedStyle* parent,
                                    float root_font, const MediaEnv& env);
void apply_keyframes(ComputedStyle& st, const KeyframeEffect& effect, const ComputedStyle& base, float progress, float root_font, const MediaEnv& env);
// Takes the values that were animated from `base`.
void reset_animated(ComputedStyle& st, const ComputedStyle& base, const FieldSet& fields);
// Opacity and transforms: they show the same box in another way
bool are_effects(const FieldSet& fields);
void copy_effects(ComputedStyle& to, const ComputedStyle& from);
bool same_transform(const ComputedStyle& a, const ComputedStyle& b);
bool same_place(const ComputedStyle& a, const ComputedStyle& b); // and size

// The parts of a style that change over time are numbered; those of a property that `transition-property` names.
FieldSet transition_fields(std::string_view property, const ComputedStyle& st);
FieldSet differing_fields(const ComputedStyle& a, const ComputedStyle& b);
std::string_view field_name(size_t field);
// Sets the fields to a value between two styles; false if there is none, so that one of both was taken.
bool mix_fields(ComputedStyle& st, const ComputedStyle& from, const ComputedStyle& to, const FieldSet& fields, float t, float root_font, const MediaEnv& env);
// The values of some fields as an element inside an <svg> is painted with them
void svg_field_values(const ComputedStyle& st, const FieldSet& fields, std::vector<std::pair<std::string, std::string>>& out);

// The same for all fields
void field_values(const ComputedStyle& st, const FieldSet& fields, std::vector<std::pair<std::string, std::string>>& out);

// Keyframes as scripts see them, with the values of the style itself where the first or the last one lacks something (CSS Animations 2, 4.2)
struct KeyframeText {
    float offset = 0.0f;
    std::string easing, composite;
    std::vector<std::pair<std::string, std::string>> values;
};
std::vector<KeyframeText> keyframe_texts(const KeyframeEffect& effect, const ComputedStyle& base);
// Whether children that inherit get other values
bool inherited_values_differ(const ComputedStyle& a, const ComputedStyle& b);

} // namespace brwsr
