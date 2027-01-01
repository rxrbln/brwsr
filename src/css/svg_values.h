// Properties of SVG: their names, initial values and the text of their values
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

// What an element has of them, computed: its own and the inherited ones; no entry is the initial value
struct SvgValues {
    std::vector<std::pair<std::string_view, std::string>> list; // names of the table in svg_values.cc
    bool own = false;                                          // some are not inherited

    const std::string* find(std::string_view name) const {
        for (const auto& v : list) if (v.first == name) return &v.second;
        return nullptr;
    }
    bool operator==(const SvgValues&) const = default;
};

struct SvgValuesRef {
    std::shared_ptr<const SvgValues> p;

    bool operator==(const SvgValuesRef& o) const { return p == o.p || (p ? *p : SvgValues{}) == (o.p ? *o.p : SvgValues{}); }
    const std::string* find(std::string_view name) const { return p ? p->find(name) : nullptr; }
    void set(std::string_view name, const std::string* value); // nullptr: the initial value
    SvgValuesRef inherited() const;
    SvgValuesRef drawn() const; // those that the picture of an <svg> can depend on
};

bool is_svg_property(std::string_view name);
size_t text_property_count();
std::string_view text_property_name(size_t index);
size_t text_property_index(std::string_view name); // the count if there is no such property
void add_text_properties(std::vector<std::string_view>& names); // all that the table has
std::string_view svg_initial_value(std::string_view name); // empty if there is no such property

using SvgLengthText = std::function<bool(std::string_view, std::string&)>;
// Computed text of a value without var(); currentcolor stays. False if it is invalid
bool parse_svg_value(std::string_view name, std::string_view val, const SvgLengthText& length, std::string& out);

} // namespace brwsr
