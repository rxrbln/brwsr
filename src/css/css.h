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

// Preorder walk of an inclusive subtree without recursion. `f(N*)` returns false to skip a node's
// descendants; `shadow` also enters shadow roots (before the light children).
template <class N, class F>
void visit_tree(N* root, bool shadow, F&& f) {
    std::vector<N*> work;
    if (root) work.push_back(root);
    while (!work.empty()) {
        N* n = work.back();
        work.pop_back();
        if (!f(n)) continue;
        for (size_t i = n->children.size(); i-- > 0;) work.push_back(n->children[i].get());
        if (shadow && n->shadow_root) work.push_back(n->shadow_root.get());
    }
}

struct Specificity {
    uint16_t a = 0; // #id
    uint16_t b = 0; // .class, [attr], :pseudo
    uint16_t c = 0; // tag

    // Saturates at the 10 bits per component that packed() can represent.
    static uint16_t add(unsigned x, unsigned y) { return static_cast<uint16_t>(x + y < 1023u ? x + y : 1023u); }
    void add(const Specificity& o) {
        a = add(a, o.a);
        b = add(b, o.b);
        c = add(c, o.c);
    }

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

enum class PropId : uint16_t {
    Unknown = 0,
    Custom,
    SvgStyle,
    Display,
    Position,
    Float,
    Clear,
    Visibility,
    PointerEvents,
    ListStyle,
    ListStyleType,
    BoxSizing,
    Overflow,
    OverflowX,
    OverflowY,
    ObjectFit,
    AspectRatio,
    Clip,
    ClipPath,
    Filter,
    BackdropFilter,
    WebkitBackdropFilter,
    MixBlendMode,
    Isolation,
    Contain,
    WillChange,
    ZIndex,
    CounterReset,
    CounterIncrement,
    Content,
    Width,
    Height,
    InlineSize,
    BlockSize,
    MinWidth,
    MaxWidth,
    MinHeight,
    MaxHeight,
    MinInlineSize,
    MaxInlineSize,
    MinBlockSize,
    MaxBlockSize,
    Top,
    Right,
    Bottom,
    Left,
    Inset,
    InsetInline,
    InsetBlock,
    InsetBlockStart,
    InsetInlineEnd,
    InsetBlockEnd,
    InsetInlineStart,
    Margin,
    MarginTop,
    MarginRight,
    MarginBottom,
    MarginLeft,
    MarginInline,
    MarginBlock,
    MarginBlockStart,
    MarginInlineEnd,
    MarginBlockEnd,
    MarginInlineStart,
    Padding,
    PaddingTop,
    PaddingRight,
    PaddingBottom,
    PaddingLeft,
    PaddingInline,
    PaddingBlock,
    PaddingBlockStart,
    PaddingInlineEnd,
    PaddingBlockEnd,
    PaddingInlineStart,
    Border,
    BorderTop,
    BorderRight,
    BorderBottom,
    BorderLeft,
    BorderBlock,
    BorderInline,
    BorderBlockStart,
    BorderInlineEnd,
    BorderBlockEnd,
    BorderInlineStart,
    BorderStyle,
    BorderTopStyle,
    BorderRightStyle,
    BorderBottomStyle,
    BorderLeftStyle,
    BorderColor,
    BorderTopColor,
    BorderRightColor,
    BorderBottomColor,
    BorderLeftColor,
    BorderWidth,
    BorderTopWidth,
    BorderRightWidth,
    BorderBottomWidth,
    BorderLeftWidth,
    BorderRadius,
    BorderTopLeftRadius,
    BorderTopRightRadius,
    BorderBottomLeftRadius,
    BorderBottomRightRadius,
    BorderSpacing,
    Outline,
    OutlineWidth,
    OutlineStyle,
    OutlineColor,
    OutlineOffset,
    Transform,
    TransformOrigin,
    BackgroundImage,
    BackgroundClip,
    WebkitBackgroundClip,
    WebkitTextFillColor,
    BackgroundRepeat,
    BackgroundSize,
    BackgroundPosition,
    BackgroundPositionX,
    BackgroundPositionY,
    Background,
    BackgroundColor,
    Color,
    Fill,
    AnimationName,
    AnimationDuration,
    AnimationDelay,
    AnimationIterationCount,
    AnimationDirection,
    Animation,
    TransitionProperty,
    TransitionDuration,
    Transition,
    Opacity,
    BoxShadow,
    Font,
    FontSize,
    FontWeight,
    FontStyle,
    FontFamily,
    LineHeight,
    TextAlign,
    Direction,
    WritingMode,
    TextOverflow,
    WebkitLineClamp,
    LineClamp,
    LetterSpacing,
    WordBreak,
    OverflowWrap,
    WordWrap,
    VerticalAlign,
    TextTransform,
    TextIndent,
    TextDecoration,
    TextDecorationLine,
    WhiteSpace,
    FlexDirection,
    FlexWrap,
    FlexFlow,
    JustifyContent,
    AlignContent,
    PlaceContent,
    AlignItems,
    JustifyItems,
    PlaceItems,
    AlignSelf,
    JustifySelf,
    PlaceSelf,
    Order,
    Flex,
    FlexGrow,
    FlexShrink,
    FlexBasis,
    Gap,
    GridGap,
    RowGap,
    GridRowGap,
    ColumnGap,
    GridColumnGap,
    ColumnCount,
    Columns,
    GridTemplateColumns,
    GridTemplateRows,
    GridTemplateAreas,
    GridAutoFlow,
    GridAutoColumns,
    GridColumn,
    GridColumnStart,
    GridColumnEnd,
    GridRow,
    GridRowStart,
    GridRowEnd,
    GridArea,
};

PropId lookup_prop_id(std::string_view prop);

inline uint64_t selector_bloom_bits(char kind, std::string_view s) {
    uint64_t h = 14695981039346656037ull ^ static_cast<unsigned char>(kind);
    h *= 1099511628211ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return (1ull << (h & 63u)) | (1ull << ((h >> 6) & 63u));
}

struct SiblingInfo {
    const Node* node = nullptr;
    int elem_index = 0;    // 1-based element index among parent's element children
    int total_elems = 0;   // total element children of parent
    int of_type_index = 0; // 1-based index among same-tag element siblings (0 if not computed)
    int total_of_type = 0; // total same-tag element children of parent (0 if not computed)
};

enum class PseudoElement : uint8_t {
    None,
    Before,
    After,
    Slotted,
    Other,
};

enum class Combinator : uint8_t {
    None,
    Descendant, // ' '
    Child,      // '>'
    Adjacent,   // '+'
    Sibling,    // '~'
};

struct ComplexSelector;

struct HasBranch {
    Combinator lead = Combinator::Descendant;
    std::shared_ptr<const std::vector<ComplexSelector>> selectors;
};

struct ParsedPseudo {
    enum class Kind : uint8_t {
        Unknown = 0,
        Hover,
        Active,
        Focus,
        FocusWithin,
        Root,
        FirstChild,
        LastChild,
        OnlyChild,
        Empty,
        FirstOfType,
        LastOfType,
        OnlyOfType,
        PlaceholderShown,
        Required,
        Optional,
        ReadOnly,
        ReadWrite,
        Target,
        Indeterminate,
        Default,
        Link,
        Visited,
        Checked,
        Disabled,
        Enabled,
        Defined,
        Scope,
        Host,
        HostFn,
        SlottedFn,
        DirLtr,
        DirRtl,
        DirOther,
        Lang,
        Has,
        Not,
        IsOrWhere,
        NthChild,
        NthLastChild,
        NthOfType,
        NthLastOfType,
    };
    Kind kind = Kind::Unknown;
    bool nth_valid = false;
    int nth_a = 0;
    int nth_b = 0;
    std::string arg; // lowercased/unquoted argument for :lang(...)
    bool memoize = false; // `&` whose parent list refers to `&` again: cost would multiply per level
};

struct HasCacheKey {
    const Node* node = nullptr;
    const void* branches_ptr = nullptr; // :has() branches or `&` parent selector list
    const Node* scope_root = nullptr;
    bool operator==(const HasCacheKey& o) const noexcept {
        return node == o.node && branches_ptr == o.branches_ptr && scope_root == o.scope_root;
    }
};

struct HasCacheKeyHash {
    size_t operator()(const HasCacheKey& k) const noexcept {
        size_t h = reinterpret_cast<uintptr_t>(k.node);
        h ^= reinterpret_cast<uintptr_t>(k.branches_ptr) * 11400714819323198485ull;
        h ^= reinterpret_cast<uintptr_t>(k.scope_root) * 14029467366897019727ull;
        return h ^ (h >> 27);
    }
};

// Stack-scoped per-restyle memoization cache for :has(...) selector evaluation
struct ScopedHasMemo {
    using Map = std::unordered_map<HasCacheKey, bool, HasCacheKeyHash>;
    Map cache;
    Map* prev = nullptr;
    ScopedHasMemo();
    ~ScopedHasMemo();
    ScopedHasMemo(const ScopedHasMemo&) = delete;
    ScopedHasMemo& operator=(const ScopedHasMemo&) = delete;
};

struct SimpleSelector {
    std::string tag; // empty or "*" matches any
    std::string id;
    std::vector<std::string> classes;
    std::vector<AttrMatcher> attrs;
    std::vector<std::string> pseudos;
    // Pre-parsed compact pseudo-class descriptors indexed parallel to `pseudos`
    std::vector<ParsedPseudo> parsed_pseudos;
    // Pre-parsed nested selector lists indexed parallel to `pseudos` (avoids per-element mutex/parse)
    std::vector<std::shared_ptr<const std::vector<ComplexSelector>>> pseudo_selectors;
    // Pre-parsed :has(...) relative selector branches (empty unless `:has(...)` is present)
    std::vector<std::vector<HasBranch>> pseudo_has_branches;
    PseudoElement pseudo_element = PseudoElement::None;
    bool has_scope_pseudo = false;
    bool has_nth_of_type = false;
    bool has_host_pseudo = false; // may match the shadow host
    bool host_only = false;       // matches nothing but the shadow host
    uint16_t nest_refs = 0;       // number of `&` in this compound
};

struct ComplexSelector {
    std::vector<SimpleSelector> parts;
    std::vector<Combinator> combinators;
    Specificity specificity;
    uint64_t ancestor_bloom = 0; // 64-bit bloom filter of mandatory ancestor tags/IDs/classes
    uint64_t subject_bloom = 0;  // same filter for what the subject itself must have
    bool has_nest_ref = false;   // contains the nesting selector `&`
};

struct Declaration {
    std::string property;
    std::string value;
    bool important = false;
    PropId prop_id = PropId::Unknown;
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
    std::vector<std::string> imports;     // resolved @import URLs (matching active media query)
    std::string base_url;                 // base URL of this stylesheet for relative url() resolution
    uint64_t sheet_id = 0;
    uint64_t source_hash = 0; // FNV-1a hash of original CSS source text
};

struct MediaEnv {
    float vw = 1280.0f;
    float vh = 800.0f;
    float dpr = 1.0f;
    bool  coarse_pointer = false; // smartphones & tablets (pointer: coarse, hover: none)
};

bool eval_media_query(std::string_view mq, const MediaEnv& env);
bool eval_media_query(std::string_view mq, float viewport_w, float viewport_h);
Stylesheet parse_css(std::string_view css, const MediaEnv& env, std::string_view base_url = {});
Stylesheet parse_css(std::string_view css, float viewport_w = 1280.0f, float viewport_h = 800.0f,
                     std::string_view base_url = {});
std::vector<Declaration> parse_inline_style(std::string_view decls);
std::vector<Declaration> parse_inline_style(std::string_view decls, bool drop_unknown);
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
bool matches_rightmost_simple(const Node* node, const ComplexSelector& sel,
                              PseudoElement pe = PseudoElement::None,
                              const Node* shadow_host = nullptr,
                              std::string_view doc_hash = {},
                              const SiblingInfo* sib = nullptr);
bool matches_selector_ex(const Node* node, const ComplexSelector& sel,
                         const Node* scope_root = nullptr,
                         const Node* shadow_host = nullptr,
                         PseudoElement pe = PseudoElement::None,
                         std::string_view doc_hash = {},
                         const SiblingInfo* sib = nullptr);
bool matches_slotted_selector(const Node* slotted_node, const Node* slot_node,
                              const ComplexSelector& sel, const Node* shadow_host,
                              std::string_view doc_hash = {});
bool matches_selector_list(const Node* node, const std::vector<ComplexSelector>& sels, std::string_view doc_hash = {});
Node* query_selector(Node* root, std::string_view selector);
std::vector<Node*> query_selector_all(Node* root, std::string_view selector);

} // namespace brwsr
