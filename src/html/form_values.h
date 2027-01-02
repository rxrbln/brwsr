// Values of form controls: their numbers and dates, and what is valid (HTML 4.10.5.1, 4.10.20)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/encoding.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

struct Node;

enum class InputType : uint8_t {
    Text, Search, Tel, Url, Email, Password, Number, Range, Date, Month, Week, Time, DateTimeLocal,
    Color, Checkbox, Radio, File, Hidden, Submit, Image, Reset, Button
};
InputType input_type(const Node& input);
std::string_view name_of(InputType type);
inline bool value_is_attribute(InputType t) { // "default" and "default/on" mode of the value
    return t == InputType::Checkbox || t == InputType::Radio || t == InputType::Hidden || t >= InputType::Submit;
}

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
bool has_text_selection(InputType type); // text, search, url, tel and password
std::string_view room_for(const Node& control, std::string_view value, std::string_view text);
bool has_range(const Node& n);  // for :in-range and :out-of-range
std::string validation_message(const Node& control);

// Whether all of the value matches a pattern of JavaScript; a pattern with an error matches everything
using PatternMatcher = bool (*)(std::string_view pattern, std::string_view value);
void set_pattern_matcher(PatternMatcher fn);

// "Constructing the entry list" (HTML 4.10.21.4). charset: the value of hidden fields with the name _charset_
struct FormItem {
    std::string name, value;
    Node* of = nullptr; // files and custom elements: only scripts have their value
};
std::vector<FormItem> form_items(const Node& form, const Node* submitter, std::string_view charset);
bool is_submit_button(const Node& n);
bool can_be_required(const Node& n); // the attribute `required` applies to it
bool can_be_edited(const Node& n);   // HTML 4.16.3, :read-write
bool is_default(const Node& n);      // HTML 4.16.3, :default

struct FormEntry {
    std::string name, value; // of a file: its bytes
    bool file = false;
    std::string file_name, type;
};
// Without files and the values of custom elements, which only scripts have
std::vector<FormEntry> form_entries_of(const Node& form, const Node* submitter, std::string_view charset);
enum class FormEncoding : uint8_t { Url, Multipart, Plain };
FormEncoding form_encoding(std::string_view enctype);
// The text for the query of an address or the body of a request
std::string encode_form(const std::vector<FormEntry>& entries, FormEncoding how, Encoding charset, std::string& content_type);

} // namespace brwsr
