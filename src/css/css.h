// CSS3/4 stylesheet parser, selector engine, and media query evaluator
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"

#include <cstdint>
#include <memory>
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
    enum class Op : uint8_t { Exists, Equals, Includes, Prefix, Suffix, Substring, DashMatch };
    std::string name;
    std::string value;
    Op   op = Op::Exists;
    bool case_insensitive = false;
};

enum class PseudoElement : uint8_t {
    None,
    Before,
    After,
    Slotted,
    Other,
};

struct ComplexSelector;

struct SimpleSelector {
    std::string tag; // empty or "*" matches any
    std::string id;
    std::vector<std::string> classes;
    std::vector<AttrMatcher> attrs;
    std::vector<std::string> pseudos;
    // Pre-parsed nested selector lists indexed parallel to `pseudos` (avoids per-element mutex/parse)
    std::vector<std::shared_ptr<const std::vector<ComplexSelector>>> pseudo_selectors;
    PseudoElement pseudo_element = PseudoElement::None;
};

enum class Combinator : uint8_t {
    None,
    Descendant, // ' '
    Child,      // '>'
    Adjacent,   // '+'
    Sibling,    // '~'
};

struct ComplexSelector {
    std::vector<SimpleSelector> parts;
    std::vector<Combinator> combinators;
    Specificity specificity;
};

struct Declaration {
    std::string property;
    std::string value;
    bool important = false;
};

struct ScopeCondition {
    std::vector<ComplexSelector> root;  // @scope (<root>)
    std::vector<ComplexSelector> limit; // optional to (<limit>)
};

struct StyleRule {
    std::vector<ComplexSelector> selectors;
    std::vector<Declaration> declarations;
    uint32_t order = 0;
    std::string layer; // cascade layer name (empty = unlayered)
    std::vector<ScopeCondition> scopes; // enclosing @scope blocks (outermost to innermost)
};

struct PropertyRule {
    std::string name;          // custom property name (e.g. "--accent")
    std::string syntax;        // e.g. "<color>", "<length>", "*"
    bool        inherits = true;
    std::string initial_value; // empty if omitted (valid only for syntax: "*")
};

struct KeyframeStop {
    float offset = 0.0f; // 0.0 .. 1.0
    std::vector<Declaration> declarations;
};

struct KeyframesRule {
    std::string name;
    std::vector<KeyframeStop> stops;
};

struct FontFaceRule {
    std::string family;
    std::string src_url;
    int         weight = 400;
    bool        italic = false;
};

struct Stylesheet {
    std::vector<StyleRule> rules;
    std::vector<KeyframesRule> keyframes;
    std::vector<FontFaceRule> font_faces;
    std::vector<PropertyRule> properties;
    std::vector<std::string> layer_order; // ordered cascade layers (earliest = lowest normal priority)
};

struct MediaEnv {
    float vw = 1280.0f;
    float vh = 800.0f;
    float dpr = 1.0f;
    bool  coarse_pointer = false; // smartphones & tablets (pointer: coarse, hover: none)
};

bool eval_media_query(std::string_view mq, const MediaEnv& env);
bool eval_media_query(std::string_view mq, float viewport_w, float viewport_h);
Stylesheet parse_css(std::string_view css, const MediaEnv& env);
Stylesheet parse_css(std::string_view css, float viewport_w = 1280.0f, float viewport_h = 800.0f);
std::vector<Declaration> parse_inline_style(std::string_view decls);
std::vector<ComplexSelector> parse_selector_list(std::string_view input);

bool matches_selector(const Node* node, const ComplexSelector& sel, std::string_view doc_hash = {});
bool matches_selector_pseudo(const Node* node, const ComplexSelector& sel, PseudoElement pe, std::string_view doc_hash = {});
bool matches_selector_in_shadow(const Node* node, const ComplexSelector& sel, const Node* shadow_host,
                                PseudoElement pe = PseudoElement::None, std::string_view doc_hash = {});
bool matches_rule_scopes(const Node* node, const std::vector<ScopeCondition>& scopes,
                         const Node*& out_scope_root, uint32_t& out_proximity,
                         std::string_view doc_hash = {});
bool matches_selector_scoped(const Node* node, const ComplexSelector& sel, const Node* scope_root,
                             const Node* shadow_host = nullptr, PseudoElement pe = PseudoElement::None,
                             std::string_view doc_hash = {});
bool matches_slotted_selector(const Node* slotted_node, const Node* slot_node,
                              const ComplexSelector& sel, const Node* shadow_host,
                              std::string_view doc_hash = {});
bool matches_selector_list(const Node* node, const std::vector<ComplexSelector>& sels, std::string_view doc_hash = {});
Node* query_selector(Node* root, std::string_view selector);
std::vector<Node*> query_selector_all(Node* root, std::string_view selector);

} // namespace brwsr
