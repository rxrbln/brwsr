// Values of form controls: their numbers and dates, and what is valid (HTML 4.10.5.1, 4.10.20)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/form_values.h"
#include "core/str.h"
#include "core/text.h"
#include "core/url.h"
#include "html/dom.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>

namespace brwsr {

namespace {

constexpr double kDay = 86400000.0;
constexpr double kLastDay = 8.64e15; // of the dates in JavaScript
PatternMatcher g_pattern_matcher = nullptr;

bool digit(char c) { return c >= '0' && c <= '9'; }
bool letter_or_digit(char c) { return digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// Reads digits from the front of s, at least `least` and at most `most` of them
bool eat_digits(std::string_view& s, size_t least, size_t most, int& out) {
    size_t n = 0;
    out = 0;
    for (; n < s.size() && n < most && digit(s[n]); ++n) out = out * 10 + (s[n] - '0');
    s.remove_prefix(n);
    return n >= least;
}

bool eat(std::string_view& s, char c) {
    if (s.empty() || s[0] != c) return false;
    s.remove_prefix(1);
    return true;
}

// Days since 1970-01-01 in the proleptic Gregorian calendar
int64_t days_of(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = y / 400, yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

struct Day { int64_t y; int m, d; };
Day day_of(int64_t days) {
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097, doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    return {yoe + era * 400 + (m <= 2), m, static_cast<int>(doy - (153 * mp + 2) / 5 + 1)};
}

int weekday(int64_t days) { return static_cast<int>(((days + 3) % 7 + 7) % 7); } // 0 = Monday
int64_t first_week(int64_t year) { // the Monday of week 1, which has January 4 in it
    const int64_t jan4 = days_of(year, 1, 4);
    return jan4 - weekday(jan4);
}

std::optional<int64_t> eat_date(std::string_view& s) {
    int y = 0, m = 0, d = 0;
    if (!eat_digits(s, 4, 6, y) || !eat(s, '-') || !eat_digits(s, 2, 2, m) || !eat(s, '-') || !eat_digits(s, 2, 2, d)) return {};
    if (y < 1 || m < 1 || m > 12 || d < 1 || d > days_in_month(y, m)) return {};
    return days_of(y, m, d);
}

std::optional<double> eat_time(std::string_view& s) {
    int h = 0, m = 0, sec = 0, ms = 0;
    if (!eat_digits(s, 2, 2, h) || !eat(s, ':') || !eat_digits(s, 2, 2, m) || h > 23 || m > 59) return {};
    if (eat(s, ':')) {
        if (!eat_digits(s, 2, 2, sec) || sec > 59) return {};
        if (eat(s, '.')) {
            const size_t before = s.size();
            if (!eat_digits(s, 1, 3, ms)) return {};
            for (size_t n = before - s.size(); n < 3; ++n) ms *= 10;
        }
    }
    return ((h * 60.0 + m) * 60.0 + sec) * 1000.0 + ms;
}

// "valid floating-point number"
std::optional<double> float_of(std::string_view s) {
    std::string_view r = s;
    eat(r, '-');
    size_t whole = 0, part = 0;
    while (!r.empty() && digit(r[0])) r.remove_prefix(1), ++whole;
    if (eat(r, '.')) {
        while (!r.empty() && digit(r[0])) r.remove_prefix(1), ++part;
        if (!part) return {};
    }
    if (!whole && !part) return {};
    if (!r.empty() && (r[0] == 'e' || r[0] == 'E')) {
        r.remove_prefix(1);
        if (!eat(r, '-')) eat(r, '+');
        if (r.empty() || !digit(r[0])) return {};
        while (!r.empty() && digit(r[0])) r.remove_prefix(1);
    }
    if (!r.empty()) return {};
    const double v = std::strtod(std::string(s).c_str(), nullptr);
    if (!std::isfinite(v)) return {};
    return v;
}

std::string float_text(double v) {
    if (v == 0.0) return "0";
    const double a = std::fabs(v);
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof(buf), v, a >= 1e-6 && a < 1e21 ? std::chars_format::fixed : std::chars_format::scientific);
    return std::string(buf, r.ptr);
}

std::string format(const char* pattern, auto... args) {
    char buf[96];
    const int n = std::snprintf(buf, sizeof(buf), pattern, args...);
    return std::string(buf, static_cast<size_t>(std::clamp(n, 0, static_cast<int>(sizeof(buf)) - 1)));
}

std::string time_text(double ms) {
    const int64_t t = static_cast<int64_t>(ms), sec = t / 1000 % 60, milli = t % 1000;
    std::string s = format("%02d:%02d", static_cast<int>(t / 3600000), static_cast<int>(t / 60000 % 60));
    if (sec || milli) s += format(":%02d", static_cast<int>(sec));
    if (milli) {
        s += format(".%03d", static_cast<int>(milli));
        while (s.back() == '0') s.pop_back();
    }
    return s;
}

bool is_dated(InputType t) { return t >= InputType::Date && t <= InputType::DateTimeLocal; }
bool is_numeric(InputType t) { return t >= InputType::Number && t <= InputType::DateTimeLocal; }
bool is_texty(InputType t) { return t <= InputType::Password; }

std::optional<double> attr_number(const Node& n, InputType type, std::string_view name) {
    const std::string* v = n.find_attr_lower(name);
    return v ? value_number(type, is_dated(type) ? std::string_view(*v) : trim_view(*v)) : std::nullopt;
}

struct Limits {
    std::optional<double> min, max;
    std::optional<double> step; // none for step=any
    double base = 0.0;
    int digits = 0; // after the point, of the step and its base
};

int decimals(double v) {
    const std::string s = float_text(v);
    if (const size_t e = s.find('e'); e != std::string::npos) {
        int ex = 0;
        std::from_chars(s.data() + e + 2, s.data() + s.size(), ex);
        const size_t dot = s.find('.');
        return s[e + 1] == '-' ? ex + static_cast<int>(dot < e ? e - dot - 1 : 0) : 0;
    }
    const size_t dot = s.find('.');
    return dot == std::string::npos ? 0 : static_cast<int>(s.size() - dot - 1);
}

Limits limits_of(const Node& n, InputType type) {
    Limits l;
    l.min = attr_number(n, type, "min");
    l.max = attr_number(n, type, "max");
    if (type == InputType::Range) {
        if (!l.min) l.min = 0.0;
        if (!l.max) l.max = 100.0;
    }
    const bool timed = type == InputType::Time || type == InputType::DateTimeLocal;
    const double scale = type == InputType::Date ? kDay : type == InputType::Week ? 7 * kDay : timed ? 1000.0 : 1.0;
    const std::string_view step = trim_view(n.attr_lower("step"));
    if (!ascii_ieq(step, "any")) {
        const auto v = float_of(step);
        double units = v && *v > 0.0 ? *v : timed ? 60.0 : 1.0;
        if (is_dated(type) && !timed) units = std::max(1.0, std::round(units));
        l.step = units * scale;
    }
    const auto base = type == InputType::Range || n.has_attr_lower("min") ? attr_number(n, type, "min") : std::nullopt;
    const auto value = attr_number(n, type, "value");
    l.base = base ? *base : value ? *value : type == InputType::Week ? -3 * kDay : 0.0;
    l.digits = std::min(std::max(l.step ? decimals(*l.step) : 0, decimals(l.base)), 300);
    return l;
}

double at_step(const Limits& l, double k) {
    const double v = l.base + k * *l.step;
    if (!l.digits) return v;
    const double rounded = float_of(format("%.*f", std::min(l.digits, 60), v)).value_or(v);
    return std::isfinite(rounded) ? rounded : v;
}

// The steps from the base to v, and whether v is one
double steps_to(const Limits& l, double v, bool& whole) {
    const double k = (v - l.base) / *l.step, near = std::round(k);
    whole = std::fabs(k - near) < 1.0 / (1 << 24) || at_step(l, near) == v;
    return whole ? near : k;
}

std::string range_value(const Node& n, std::string_view raw) {
    const Limits l = limits_of(n, InputType::Range);
    const double min = *l.min, max = std::max(min, *l.max);
    const auto given = float_of(raw);
    double v = std::clamp(given ? *given : min + (max - min) / 2.0, min, max);
    if (l.step) {
        bool whole = false;
        const double k = steps_to(l, v, whole);
        if (!whole) {
            const double low = at_step(l, std::floor(k)), high = at_step(l, std::ceil(k));
            v = (high - v <= v - low && high <= max) || low < min ? high : low;
            if (v > max) v = low;
        }
    }
    return given && *given == v ? std::string(raw) : float_text(v);
}

std::string without_newlines(std::string_view s) {
    std::string r;
    r.reserve(s.size());
    for (const char c : s) if (c != '\n' && c != '\r') r.push_back(c);
    return r;
}

// Calls fn with each address of <input type=email multiple>
template <typename F> void for_each_address(std::string_view s, F fn) {
    for (;;) {
        const size_t comma = s.find(',');
        fn(trim_view(s.substr(0, comma)));
        if (comma == std::string_view::npos) return;
        s.remove_prefix(comma + 1);
    }
}

bool local_char(char c) { return letter_or_digit(c) || (c && std::string_view(".!#$%&'*+/=?^_`{|}~-").find(c) != std::string_view::npos); }

bool valid_domain(std::string_view d) {
    for (;;) {
        const size_t dot = d.find('.');
        const std::string_view label = d.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        if (!std::all_of(label.begin(), label.end(), [](char c) { return letter_or_digit(c) || c == '-'; })) return false;
        if (dot == std::string_view::npos) return true;
        d.remove_prefix(dot + 1);
    }
}

// The character of s at i
std::string_view char_at(std::string_view s, size_t i) { return s.substr(i, next_grapheme(s, i) - i); }

// What is wrong with an e-mail address, empty if nothing is
std::string address_error(std::string_view a) {
    const auto quoted = [](std::string_view s) { return "'" + std::string(s) + "'"; };
    if (a.empty()) return "Please enter a non-empty email address.";
    const size_t at = a.find('@');
    if (at == std::string_view::npos) return "Please include an '@' in the email address. " + quoted(a) + " is missing an '@'.";
    const std::string_view local = a.substr(0, at), domain = a.substr(at + 1);
    if (local.empty()) return "Please enter a part followed by '@'. " + quoted(a) + " is incomplete.";
    if (domain.empty()) return "Please enter a part following '@'. " + quoted(a) + " is incomplete.";
    for (size_t i = 0; i < local.size(); ++i)
        if (!local_char(local[i])) return "A part followed by '@' should not contain the symbol " + quoted(char_at(local, i)) + ".";
    for (size_t i = 0; i < domain.size(); ++i)
        if (!letter_or_digit(domain[i]) && domain[i] != '-' && domain[i] != '.') return "A part following '@' should not contain the symbol " + quoted(char_at(domain, i)) + ".";
    if (domain.front() == '.' || domain.back() == '.' || domain.find("..") != std::string_view::npos) return "'.' is used at a wrong position in " + quoted(domain) + ".";
    return valid_domain(domain) ? std::string() : std::string("Please enter an email address.");
}

std::string email_error(const Node& n, std::string_view value) {
    std::string error;
    if (!n.has_attr_lower("multiple")) return address_error(value);
    for_each_address(value, [&](std::string_view a) { if (error.empty()) error = address_error(a); });
    return error;
}

bool is_absolute_url(std::string_view s) {
    const size_t colon = s.find(':');
    if (colon == std::string_view::npos || !letter_or_digit(s[0]) || digit(s[0])) return false;
    for (const char c : s.substr(0, colon))
        if (!letter_or_digit(c) && c != '+' && c != '-' && c != '.') return false;
    for (const std::string_view hosted : {"http", "https", "ws", "wss", "ftp"})
        if (ascii_ieq(s.substr(0, colon), hosted)) return Url::parse(s).valid;
    return true;
}

std::optional<size_t> length_attr(const Node& n, std::string_view name) {
    std::string_view s = trim_view(n.attr_lower(name));
    eat(s, '+');
    size_t v = 0, count = 0;
    while (count < s.size() && digit(s[count])) ++count;
    if (!count || std::from_chars(s.data(), s.data() + count, v).ec != std::errc{}) return {};
    return v;
}

bool is_radio_missing(const Node& n) {
    if (n.attr_lower("name").empty()) return false;
    std::vector<Node*> group = radio_group(&n);
    bool required = n.has_attr_lower("required"), checked = n.is_checked();
    for (const Node* o : group) {
        required |= o->has_attr_lower("required");
        checked |= o->is_checked();
    }
    return required && !checked;
}

bool is_select_missing(const Node& n) {
    const bool multiple = n.has_attr_lower("multiple");
    if (multiple) {
        bool any = false;
        walk_nodes(const_cast<Node*>(&n), false, [&](Node* o) { any |= o->is_element() && o->tag == "option" && o->option_selected(); });
        return !any;
    }
    const Node* sel = n.selected_option();
    if (!sel) return true;
    // The "placeholder label option"
    if (n.list_rows() > 1 || sel->parent != &n || !n.get_control_value().empty()) return false;
    return n.selected_option_index() == 0;
}

bool is_missing(const Node& n, InputType type, const std::string& value) {
    if (n.is_disabled() || (n.tag != "select" && n.has_attr_lower("readonly"))) return false;
    if (n.tag == "input" && type == InputType::Radio) return is_radio_missing(n);
    if (!n.has_attr_lower("required")) return false;
    if (n.tag == "select") return is_select_missing(n);
    if (n.tag == "textarea") return value.empty();
    if (type == InputType::Checkbox) return !n.is_checked();
    if (type == InputType::Range || type == InputType::Color || type >= InputType::Hidden) return false;
    return value.empty();
}

const char* const kMonths[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};

// A value as people read it
std::string shown(InputType type, double v) {
    const auto clock = [](double ms) {
        const int64_t t = static_cast<int64_t>(ms) / 1000;
        const int h = static_cast<int>(t / 3600), m = static_cast<int>(t / 60 % 60), s = static_cast<int>(t % 60);
        return format("%d:%02d", h % 12 ? h % 12 : 12, m) + (s ? format(":%02d", s) : std::string()) + "\u202f" + (h < 12 ? "AM" : "PM");
    };
    const auto date = [](double ms) {
        const Day d = day_of(static_cast<int64_t>(std::floor(ms / kDay)));
        return format("%02d/%02d/%04lld", d.m, d.d, static_cast<long long>(d.y));
    };
    switch (type) {
    case InputType::Date: return date(v);
    case InputType::Time: return clock(v);
    case InputType::DateTimeLocal: return date(v) + ", " + clock(v - std::floor(v / kDay) * kDay);
    case InputType::Month: {
        const int64_t m = static_cast<int64_t>(v), y = m >= 0 ? m / 12 : (m - 11) / 12;
        return format("%s %lld", kMonths[m - y * 12], static_cast<long long>(1970 + y));
    }
    case InputType::Week: {
        const std::string w = number_value(type, v);
        const size_t dash = w.find("-W");
        return "Week " + w.substr(dash + 2 + (w[dash + 2] == '0')) + ", " + w.substr(0, dash);
    }
    default: return number_value(type, v);
    }
}

} // namespace

static constexpr std::string_view kTypeNames[] = {"text", "search", "tel", "url", "email", "password", "number", "range", "date", "month", "week", "time",
                                                  "datetime-local", "color", "checkbox", "radio", "file", "hidden", "submit", "image", "reset", "button"};

InputType input_type(const Node& input) {
    const std::string_view type = input.attr_lower("type");
    for (size_t i = 0; i < std::size(kTypeNames); ++i)
        if (ascii_ieq(type, kTypeNames[i])) return static_cast<InputType>(i);
    return InputType::Text;
}

std::string_view name_of(InputType type) { return kTypeNames[static_cast<size_t>(type)]; }

std::optional<double> value_number(InputType type, std::string_view s) {
    std::optional<double> v;
    switch (type) {
    case InputType::Number:
    case InputType::Range: return float_of(s);
    case InputType::Date:
        if (const auto d = eat_date(s)) v = static_cast<double>(*d) * kDay;
        break;
    case InputType::Time: v = eat_time(s); break;
    case InputType::DateTimeLocal: {
        const auto d = eat_date(s);
        if (!d || (!eat(s, 'T') && !eat(s, ' '))) return {};
        if (const auto t = eat_time(s)) v = static_cast<double>(*d) * kDay + *t;
        break;
    }
    case InputType::Month: {
        int y = 0, m = 0;
        if (!eat_digits(s, 4, 6, y) || !eat(s, '-') || !eat_digits(s, 2, 2, m) || y < 1 || m < 1 || m > 12) return {};
        v = (y - 1970) * 12.0 + m - 1;
        break;
    }
    case InputType::Week: {
        int y = 0, w = 0;
        if (!eat_digits(s, 4, 6, y) || !eat(s, '-') || !eat(s, 'W') || !eat_digits(s, 2, 2, w) || y < 1 || w < 1) return {};
        const int64_t day = first_week(y) + (w - 1) * 7;
        if (day >= first_week(y + 1)) return {};
        v = static_cast<double>(day) * kDay;
        break;
    }
    default: return {};
    }
    if (!s.empty() || (v && type != InputType::Month && *v > kLastDay)) return {};
    return v;
}

std::string number_value(InputType type, double v) {
    if (!std::isfinite(v)) return {};
    if (type == InputType::Number || type == InputType::Range) return float_text(v);
    if (std::fabs(v) > kLastDay) return {};
    const int64_t days = static_cast<int64_t>(std::floor(v / kDay));
    const double in_day = std::floor(v - static_cast<double>(days) * kDay);
    const Day d = day_of(days);
    switch (type) {
    case InputType::Time: return time_text(in_day);
    case InputType::Month: {
        const int64_t m = static_cast<int64_t>(std::floor(v)), y = m >= 0 ? m / 12 : (m - 11) / 12;
        if (1970 + y < 1 || 1970 + y > 275760) return {};
        return format("%04lld-%02d", static_cast<long long>(1970 + y), static_cast<int>(m - y * 12 + 1));
    }
    case InputType::Week: {
        // The year of a week is that of its Thursday
        const int64_t monday = days - weekday(days), y = day_of(monday + 3).y;
        if (y < 1) return {};
        return format("%04lld-W%02d", static_cast<long long>(y), static_cast<int>((monday - first_week(y)) / 7 + 1));
    }
    case InputType::Date:
    case InputType::DateTimeLocal: {
        if (d.y < 1) return {};
        const std::string date = format("%04lld-%02d-%02d", static_cast<long long>(d.y), d.m, d.d);
        return type == InputType::Date ? date : date + "T" + time_text(in_day);
    }
    default: return {};
    }
}

std::string sanitize_value(const Node& input, std::string_view raw) {
    const InputType type = input_type(input);
    switch (type) {
    case InputType::Text:
    case InputType::Search:
    case InputType::Tel:
    case InputType::Password: return without_newlines(raw);
    case InputType::Url: return std::string(trim_view(without_newlines(raw)));
    case InputType::Email: {
        const std::string s = without_newlines(raw);
        if (!input.has_attr_lower("multiple")) return std::string(trim_view(s));
        std::string out;
        bool first = true;
        for_each_address(s, [&](std::string_view a) {
            if (!first) out.push_back(',');
            first = false;
            out += a;
        });
        return out;
    }
    case InputType::Range: return range_value(input, raw);
    case InputType::Number:
    case InputType::Date:
    case InputType::Month:
    case InputType::Week:
    case InputType::Time: return value_number(type, raw) ? std::string(raw) : std::string();
    case InputType::DateTimeLocal: {
        const auto v = value_number(type, raw);
        return v ? number_value(type, *v) : std::string();
    }
    case InputType::Color: {
        std::string norm;
        return normalize_hex_color(raw, norm) ? norm : std::string("#000000");
    }
    default: return std::string(raw);
    }
}

StepResult step_value(const Node& input, int count, std::string& value) {
    const InputType type = input_type(input);
    if (!is_numeric(type)) return StepResult::NoSteps;
    const Limits l = limits_of(input, type);
    if (!l.step) return StepResult::AnyStep;
    value = input.control_value();
    if (!count || (l.min && l.max && *l.min > *l.max)) return StepResult::Done;
    if (l.min && l.max) { // no step between the two
        bool whole = false;
        if (at_step(l, std::ceil(steps_to(l, *l.min, whole))) > *l.max) return StepResult::Done;
    }
    const double was = value_number(type, value).value_or(0.0);
    bool whole = false;
    const double k = steps_to(l, was, whole);
    double v = at_step(l, whole ? k + count : count > 0 ? std::floor(k) + count : std::ceil(k) + count);
    if (l.min && v < *l.min) v = at_step(l, std::ceil(steps_to(l, *l.min, whole)));
    if (l.max && v > *l.max) v = at_step(l, std::floor(steps_to(l, *l.max, whole)));
    if (count > 0 ? v < was : v > was) return StepResult::Done;
    value = number_value(type, v);
    return StepResult::Done;
}

bool will_validate(const Node& n) {
    if (!n.is_element() || n.is_disabled()) return false;
    if (n.tag == "input") {
        const InputType type = input_type(n);
        if (type == InputType::Hidden || type == InputType::Reset || type == InputType::Button || type == InputType::Image) return false;
    } else if (n.tag == "button") {
        const std::string_view type = n.attr_lower("type");
        if (ascii_ieq(type, "reset") || ascii_ieq(type, "button")) return false;
    } else if (n.tag != "select" && n.tag != "textarea" && !n.is_custom_control()) {
        return false;
    }
    if (n.tag != "select" && n.tag != "button" && n.has_attr_lower("readonly")) return false;
    for (const Node* p = n.parent; p; p = p->parent) if (p->is_element() && p->tag == "datalist") return false;
    return true;
}

uint16_t validity(const Node& n) {
    if (!n.is_element()) return 0;
    if (n.is_custom_control()) return n.custom->invalid ? kCustomError : 0;
    uint16_t flags = n._form_state && !n._form_state->custom_error.empty() ? kCustomError : 0;
    const bool input = n.tag == "input", area = n.tag == "textarea";
    if (!input && !area && n.tag != "select") return flags;
    const InputType type = input ? input_type(n) : InputType::Text;
    const std::string value = n.control_value();
    if (is_missing(n, type, value)) flags |= kValueMissing;
    if (!input && !area) return flags;
    if (input && type == InputType::Number && value.empty() && !n.get_control_value().empty()) flags |= kBadInput;
    if (value.empty()) return flags;

    if (area || is_texty(type)) {
        if (n._form_state && n._form_state->user_edited) {
            const size_t length = utf16_length(value);
            if (const auto max = length_attr(n, "maxlength"); max && length > *max) flags |= kTooLong;
            if (const auto min = length_attr(n, "minlength"); min && length < *min) flags |= kTooShort;
        }
        if (area) return flags;
        if (type == InputType::Email && !email_error(n, value).empty()) flags |= kTypeMismatch;
        if (type == InputType::Url && !is_absolute_url(value)) flags |= kTypeMismatch;
        if (const std::string* pattern = n.find_attr_lower("pattern"); pattern && g_pattern_matcher) {
            bool matches = true;
            if (type == InputType::Email && n.has_attr_lower("multiple")) for_each_address(value, [&](std::string_view a) { matches = matches && g_pattern_matcher(*pattern, a); });
            else matches = g_pattern_matcher(*pattern, value);
            if (!matches) flags |= kPatternMismatch;
        }
    } else if (is_numeric(type)) {
        const auto v = value_number(type, value);
        if (!v) return flags;
        const Limits l = limits_of(n, type);
        if (type == InputType::Time && l.min && l.max && *l.min > *l.max) { // over midnight
            if (*v < *l.min && *v > *l.max) flags |= kRangeUnderflow | kRangeOverflow;
        } else {
            if (l.min && *v < *l.min) flags |= kRangeUnderflow;
            if (l.max && *v > *l.max) flags |= kRangeOverflow;
        }
        bool whole = true;
        if (l.step) steps_to(l, *v, whole);
        if (!whole) flags |= kStepMismatch;
    }
    return flags;
}

bool is_invalid(const Node& n) {
    const auto bad = [](const Node* c) { return will_validate(*c) && validity(*c); };
    if (n.tag == "form") {
        const auto controls = form_controls(&n);
        return std::any_of(controls.begin(), controls.end(), bad);
    }
    if (n.tag != "fieldset") return bad(&n);
    bool any = false;
    walk_nodes(const_cast<Node*>(&n), false, [&](Node* c) { any = any || (c->is_element() && bad(c)); });
    return any;
}

bool has_text_selection(InputType type) {
    return type == InputType::Text || type == InputType::Search || type == InputType::Url || type == InputType::Tel || type == InputType::Password;
}

std::string_view room_for(const Node& control, std::string_view value, std::string_view text) {
    const auto max = length_attr(control, "maxlength");
    if (!max) return text;
    return cut_text(text, byte_offset(text, *max - std::min(*max, utf16_length(value))));
}

bool has_range(const Node& n) {
    if (!n.is_element() || n.tag != "input" || !will_validate(n)) return false;
    const InputType type = input_type(n);
    if (!is_numeric(type)) return false;
    return type == InputType::Range || attr_number(n, type, "min") || attr_number(n, type, "max");
}

std::string validation_message(const Node& n) {
    const uint16_t flags = validity(n);
    if (!flags || !will_validate(n)) return {};
    if (flags & kCustomError) return n._form_state ? n._form_state->custom_error : std::string();
    const InputType type = n.tag == "input" ? input_type(n) : InputType::Text;
    const std::string value = n.control_value();
    if (flags & kValueMissing) {
        if (n.tag == "select") return "Please select an item in the list.";
        if (type == InputType::Checkbox) return "Please tick this box if you want to proceed.";
        if (type == InputType::Radio) return "Please select one of these options.";
        return type == InputType::File ? "Please select a file." : "Please fill in this field.";
    }
    if (flags & kTypeMismatch) return type == InputType::Email ? email_error(n, value) : std::string("Please enter a URL.");
    if (flags & kPatternMismatch) return "Please match the format requested.";
    if (flags & kTooLong)
        return format("Please shorten this text to %zu characters or less (you are currently using %zu characters).", length_attr(n, "maxlength").value_or(0), utf16_length(value));
    if (flags & kTooShort)
        return format("Please lengthen this text to %zu characters or more (you are currently using %zu characters).", length_attr(n, "minlength").value_or(0), utf16_length(value));
    if (flags & kBadInput) return "Please enter a number.";

    const Limits l = limits_of(n, type);
    const bool dated = is_dated(type);
    if ((flags & (kRangeUnderflow | kRangeOverflow)) && l.min && l.max && *l.min > *l.max) {
        if (type == InputType::Time) return "Value must be between " + shown(type, *l.min) + " and " + shown(type, *l.max) + ".";
        return "Minimum value (" + shown(type, *l.min) + ") must be less than the maximum value (" + shown(type, *l.max) + ").";
    }
    if (flags & kRangeUnderflow) return dated ? "Value must be " + shown(type, *l.min) + " or later." : "Value must be greater than or equal to " + shown(type, *l.min) + ".";
    if (flags & kRangeOverflow) return dated ? "Value must be " + shown(type, *l.max) + " or earlier." : "Value must be less than or equal to " + shown(type, *l.max) + ".";

    bool whole = false;
    const double k = steps_to(l, value_number(type, value).value_or(0.0), whole), low = at_step(l, std::floor(k)), high = at_step(l, std::ceil(k));
    if (l.max && high > *l.max) return "Please enter a valid value. The nearest valid value is " + shown(type, low) + ".";
    return "Please enter a valid value. The two nearest valid values are " + shown(type, low) + " and " + shown(type, high) + ".";
}

bool is_submit_button(const Node& n) {
    if (n.tag == "input") return input_type(n) == InputType::Submit || input_type(n) == InputType::Image;
    return n.tag == "button" && !ascii_ieq(n.attr_lower("type"), "reset") && !ascii_ieq(n.attr_lower("type"), "button");
}

bool can_be_required(const Node& n) {
    if (n.tag == "select" || n.tag == "textarea") return true;
    if (n.tag != "input") return false;
    const InputType t = input_type(n);
    return t != InputType::Hidden && t != InputType::Range && t != InputType::Color && t < InputType::Submit;
}

bool can_be_edited(const Node& n) {
    if (n.tag != "input" && n.tag != "textarea") return is_contenteditable(&n);
    if (n.tag == "input") if (const InputType t = input_type(n); t == InputType::Range || t >= InputType::Color) return false;
    return !n.has_attr("readonly") && !n.is_disabled();
}

bool is_default(const Node& n) {
    if (n.tag == "option") return n.has_attr("selected");
    if (n.tag == "input") if (const InputType t = input_type(n); t == InputType::Checkbox || t == InputType::Radio) return n.has_attr("checked");
    if (!is_submit_button(n)) return false;
    const Node* form = form_owner(&n);
    if (!form) return false;
    const auto controls = form_controls(form);
    const auto first = std::find_if(controls.begin(), controls.end(), [](const Node* c) { return is_submit_button(*c); });
    return first != controls.end() && *first == &n;
}

std::vector<FormItem> form_items(const Node& form, const Node* submitter, std::string_view charset) {
    std::vector<FormItem> items;
    for (Node* n : form_controls(&form)) {
        if (n->is_disabled() || (is_submit_button(*n) && n != submitter)) continue;
        const Node* above = n->parent;
        while (above && above->tag != "datalist") above = above->parent;
        if (above) continue;
        std::string name(n->attr("name"));
        if (n->is_custom_control()) {
            items.push_back({std::move(name), {}, n});
            continue;
        }
        const bool input = n->tag == "input";
        const InputType type = input ? input_type(*n) : InputType::Text;
        if (input && type == InputType::Image) {
            const std::string prefix = name.empty() ? std::string() : name + ".";
            items.push_back({prefix + "x", "0"});
            items.push_back({prefix + "y", "0"});
            continue;
        }
        if (name.empty()) continue;
        if (n->tag == "select") {
            for (std::string& v : n->selected_values()) items.push_back({name, std::move(v)});
        } else if (n->tag == "textarea") {
            items.push_back({std::move(name), n->control_value()});
        } else if (n->tag == "button") {
            if (n == submitter) items.push_back({std::move(name), std::string(n->attr("value"))});
        } else if (type == InputType::Checkbox || type == InputType::Radio) {
            if (n->is_checked()) items.push_back({std::move(name), n->has_attr("value") ? std::string(n->attr("value")) : "on"});
        } else if (type == InputType::File) {
            items.push_back({std::move(name), {}, n});
        } else if (type == InputType::Hidden && ascii_ieq(name, "_charset_")) {
            items.push_back({std::move(name), std::string(charset)});
        } else if (input && type != InputType::Button && type != InputType::Reset) {
            items.push_back({std::move(name), n->control_value()});
        }
    }
    return items;
}

std::vector<FormEntry> form_entries_of(const Node& form, const Node* submitter, std::string_view charset) {
    std::vector<FormEntry> entries;
    for (FormItem& item : form_items(form, submitter, charset)) {
        if (!item.of) entries.push_back({std::move(item.name), std::move(item.value), false, {}, {}});
        else if (item.of->tag == "input") entries.push_back({std::move(item.name), {}, true, {}, "application/octet-stream"}); // no file chosen
    }
    return entries;
}

FormEncoding form_encoding(std::string_view enctype) {
    return ascii_ieq(enctype, "multipart/form-data") ? FormEncoding::Multipart : ascii_ieq(enctype, "text/plain") ? FormEncoding::Plain : FormEncoding::Url;
}

namespace {

std::string with_crlf(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\r' && s[i] != '\n') {
            out.push_back(s[i]);
            continue;
        }
        out += "\r\n";
        if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
    }
    return out;
}

std::string url_encoded(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 8);
    for (const char c : s) {
        if (letter_or_digit(c) || c == '-' || c == '_' || c == '.' || c == '*') out.push_back(c);
        else if (c == ' ') out.push_back('+');
        else out += {'%', kHex[(static_cast<unsigned char>(c) >> 4) & 0xF], kHex[static_cast<unsigned char>(c) & 0xF]};
    }
    return out;
}

std::string quoted_name(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '\n') out += "%0A";
        else if (c == '\r') out += "%0D";
        else if (c == '"') out += "%22";
        else out.push_back(c);
    }
    return out;
}

} // namespace

std::string encode_form(const std::vector<FormEntry>& entries, FormEncoding how, Encoding charset, std::string& content_type) {
    std::string out;
    const auto text = [&](std::string_view s) { return encode_text(with_crlf(s), charset); };
    if (how == FormEncoding::Multipart) {
        static std::random_device random;
        std::string mark = "----brwsrFormBoundary";
        for (int i = 0; i < 4; ++i) mark += format("%08x", static_cast<unsigned>(random()));
        for (const FormEntry& e : entries) {
            out += "--" + mark + "\r\nContent-Disposition: form-data; name=\"" + quoted_name(text(e.name)) + "\"";
            if (e.file) out += "; filename=\"" + quoted_name(encode_text(e.file_name, charset)) + "\"\r\nContent-Type: " + (e.type.empty() ? "application/octet-stream" : e.type);
            out += "\r\n\r\n";
            out += e.file ? e.value : text(e.value);
            out += "\r\n";
        }
        out += "--" + mark + "--\r\n";
        content_type = "multipart/form-data; boundary=" + mark;
        return out;
    }
    for (const FormEntry& e : entries) {
        const std::string name = text(e.name), value = text(e.file ? e.file_name : e.value);
        if (how == FormEncoding::Plain) {
            out += name + "=" + value + "\r\n";
            continue;
        }
        if (!out.empty()) out.push_back('&');
        out += url_encoded(name) + "=" + url_encoded(value);
    }
    content_type = how == FormEncoding::Plain ? "text/plain" : "application/x-www-form-urlencoded";
    return out;
}

void set_pattern_matcher(PatternMatcher fn) { g_pattern_matcher = fn; }

} // namespace brwsr
