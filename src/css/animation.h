// Time and values of CSS animations (CSS Animations 1, CSS Easing 2); included by css/style.h
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/css.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

struct ComputedStyle;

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
    std::vector<float> durations, delays, iterations; // seconds, seconds, times
    std::vector<AnimationDirection> directions;
    std::vector<AnimationFill> fills;
    std::vector<bool> paused;
    std::vector<TimingFunction> timings;

    template <typename T>
    static T at(const std::vector<T>& list, size_t i, T initial) { return list.empty() ? initial : T(list[i % list.size()]); }
    bool operator==(const AnimationStyle&) const = default;
};
bool parse_animation_property(AnimationStyle& a, PropId pid, std::string_view value);
void copy_animation_property(AnimationStyle& to, const AnimationStyle& from, PropId pid);

// Likewise for transitions; no name stands for `all`
struct TransitionStyle {
    std::vector<std::string> properties;
    std::vector<float> durations, delays;
    std::vector<TimingFunction> timings;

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
AnimationMoment animation_moment(const AnimationStyle& a, size_t index, double local, bool backwards = false); // `backwards`: time goes to 0

// What the keyframes make of the style of one element
struct KeyframeEffect {
    struct Stop {
        float offset = 0.0f;
        uint64_t fields = 0; // what it sets
        TimingFunction timing;
        std::shared_ptr<const ComputedStyle> style;
    };
    TimingFunction timing; // up to the first stop
    std::vector<Stop> stops;
    uint64_t fields = 0;
};
KeyframeEffect make_keyframe_effect(const KeyframesRule& rule, const TimingFunction& timing, const ComputedStyle& base, const ComputedStyle* parent,
                                    float root_font, const MediaEnv& env);
void apply_keyframes(ComputedStyle& st, const KeyframeEffect& effect, const ComputedStyle& base, float progress, float root_font, const MediaEnv& env);
// Takes the values that were animated from `base`.
void reset_animated(ComputedStyle& st, const ComputedStyle& base, uint64_t fields);
// Opacity and transforms: they show the same box in another way
bool are_effects(uint64_t fields);
void copy_effects(ComputedStyle& to, const ComputedStyle& from);
bool same_transform(const ComputedStyle& a, const ComputedStyle& b);

// The parts of a style that change over time are numbered; those of a property that `transition-property` names.
uint64_t transition_fields(std::string_view property);
uint64_t differing_fields(const ComputedStyle& a, const ComputedStyle& b);
const char* field_name(size_t field);
// Sets the fields to a value between two styles; false if there is none, so that one of both was taken.
bool mix_fields(ComputedStyle& st, const ComputedStyle& from, const ComputedStyle& to, uint64_t fields, float t, float root_font, const MediaEnv& env);
// Whether children that inherit get other values
bool inherited_values_differ(const ComputedStyle& a, const ComputedStyle& b);

} // namespace brwsr
