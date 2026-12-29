// CSS3 stylesheet parser, selector engine, and specificity matcher
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

struct Specificity {
    uint16_t a = 0; // #id
    uint16_t b = 0; // .class, [attr], :pseudo
    uint16_t c = 0; // tag

    uint32_t packed() const {
        return (static_cast<uint32_t>(a) << 20) |
               (static_cast<uint32_t>(b) << 10) |
               static_cast<uint32_t>(c);
    }
};

struct AttrMatcher {
    enum class Op : uint8_t { Exists, Equals, Includes, Prefix, Suffix, Substring };
    std::string name;
    std::string value;
    Op op = Op::Exists;
};

struct SimpleSelector {
    std::string tag; // empty or "*" matches any
    std::string id;
    std::vector<std::string> classes;
    std::vector<AttrMatcher> attrs;
    std::vector<std::string> pseudos;
};

enum class Combinator : uint8_t {
    None,
    Descendant, // ' '
    Child,      // '>'
    Adjacent,   // '+'
    Sibling,    // '~'
};

struct ComplexSelector {
    // Parts stored left-to-right; combinators[i] sits between parts[i] and parts[i+1]
    std::vector<SimpleSelector> parts;
    std::vector<Combinator> combinators;
    Specificity specificity;
};

struct Declaration {
    std::string property;
    std::string value;
    bool important = false;
};

struct StyleRule {
    std::vector<ComplexSelector> selectors;
    std::vector<Declaration> declarations;
    uint32_t order = 0;
};

struct Stylesheet {
    std::vector<StyleRule> rules;
};

Stylesheet parse_css(std::string_view css, float viewport_w = 1280.0f, float viewport_h = 800.0f);
std::vector<Declaration> parse_inline_style(std::string_view decls);
std::vector<ComplexSelector> parse_selector_list(std::string_view input);

bool matches_selector(const Node* node, const ComplexSelector& sel);
bool matches_selector_list(const Node* node, const std::vector<ComplexSelector>& sels);
Node* query_selector(Node* root, std::string_view selector);
std::vector<Node*> query_selector_all(Node* root, std::string_view selector);

} // namespace brwsr
