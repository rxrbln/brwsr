// Values of form controls: their numbers and dates, and what is valid (HTML 4.10.5.1, 4.10.20)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace brwsr {

struct Node;

enum class InputType : uint8_t {
    Text, Search, Tel, Url, Email, Password, Number, Range, Date, Month, Week, Time, DateTimeLocal,
    Color, Checkbox, Radio, File, Hidden, Submit, Image, Reset, Button
};
InputType input_type(const Node& input);
std::string_view name_of(InputType type);

// A number, or milliseconds since 1970; for <input type=month> months since January 1970
std::optional<double> value_number(InputType type, std::string_view value);
std::string number_value(InputType type, double number);

// The value sanitization algorithm of the type of an <input>
std::string sanitize_value(const Node& input, std::string_view raw);

enum class StepResult : uint8_t { Done, NoSteps, AnyStep };
StepResult step_value(const Node& input, int count, std::string& value); // stepUp() and stepDown()

// In the order of the names in `_validityFlags` of js_engine.cc
enum ValidityFlag : uint16_t {
    kValueMissing = 1, kTypeMismatch = 2, kPatternMismatch = 4, kTooLong = 8, kTooShort = 16,
    kRangeUnderflow = 32, kRangeOverflow = 64, kStepMismatch = 128, kBadInput = 256, kCustomError = 512
};
uint16_t validity(const Node& control); // 0 if it is valid
bool will_validate(const Node& control);
bool is_invalid(const Node& n); // a control, or a <form> or <fieldset> that has an invalid one
// The part of `text` that a user may still add to `value`, by maxlength
std::string_view room_for(const Node& control, std::string_view value, std::string_view text);
bool has_range(const Node& n);  // for :in-range and :out-of-range
std::string validation_message(const Node& control);

// Whether all of the value matches a pattern of JavaScript; a pattern with an error matches everything
using PatternMatcher = bool (*)(std::string_view pattern, std::string_view value);
void set_pattern_matcher(PatternMatcher fn);

} // namespace brwsr
