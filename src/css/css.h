// CSS3/4 stylesheet parser, selector engine, and media query evaluator
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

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
    All,
    Display,
    Position,
    Float,
    Clear,
    Visibility,
    PointerEvents,
    ListStyle,
    ListStyleType,
    ListStylePosition,
    ListStyleImage,
    Appearance,
    BoxSizing,
    Overflow,
    OverflowX,
    OverflowY,
    ObjectFit,
    ObjectPosition,
    AspectRatio,
    Clip,
    ClipPath,
    Filter,
    BackdropFilter,
    MixBlendMode,
    Isolation,
    Contain,
    WillChange,
    ZIndex,
    Zoom,
    CounterReset,
    CounterIncrement,
    CounterSet,
    Quotes,
    AnchorName,
    AnchorScope,
    PositionAnchor,
    PositionArea,
    PositionTry,
    PositionTryFallbacks,
    PositionTryOrder,
    Hyphens,
    HyphenateCharacter,
    ScrollSnapType,
    ScrollSnapAlign,
    ScrollSnapStop,
    OverscrollBehavior,
    OverscrollBehaviorX,
    OverscrollBehaviorY,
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
    BorderBlockWidth,
    BorderBlockStartWidth,
    BorderBlockEndWidth,
    BorderBlockStyle,
    BorderBlockStartStyle,
    BorderBlockEndStyle,
    BorderBlockColor,
    BorderBlockStartColor,
    BorderBlockEndColor,
    BorderInlineWidth,
    BorderInlineStartWidth,
    BorderInlineEndWidth,
    BorderInlineStyle,
    BorderInlineStartStyle,
    BorderInlineEndStyle,
    BorderInlineColor,
    BorderInlineStartColor,
    BorderInlineEndColor,
    BorderStartStartRadius,
    BorderStartEndRadius,
    BorderEndStartRadius,
    BorderEndEndRadius,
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
    BorderImage,
    BorderImageSource,
    BorderImageSlice,
    BorderImageWidth,
    BorderImageOutset,
    BorderImageRepeat,
    BorderCollapse,
    TableLayout,
    Outline,
    OutlineWidth,
    OutlineStyle,
    OutlineColor,
    OutlineOffset,
    Transform,
    TransformOrigin,
    TransformStyle,
    Perspective,
    PerspectiveOrigin,
    BackfaceVisibility,
    Translate,
    Rotate,
    Scale,
    BackgroundImage,
    BackgroundClip,
    BackgroundOrigin,
    BackgroundAttachment,
    BackgroundBlendMode,
    ScrollbarColor,
    ScrollbarGutter,
    Resize,
    FieldSizing,
    EmptyCells,
    WebkitTextFillColor,
    WebkitTextStroke,
    WebkitTextStrokeWidth,
    WebkitTextStrokeColor,
    TextShadow,
    ColorScheme,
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
    AnimationFillMode,
    AnimationComposition,
    AnimationPlayState,
    AnimationTimingFunction,
    AnimationTimeline,
    AnimationRangeStart,
    AnimationRangeEnd,
    AnimationRange,
    Animation,
    ScrollTimelineName,
    ScrollTimelineAxis,
    ScrollTimeline,
    ViewTimelineName,
    ViewTimelineAxis,
    ViewTimelineInset,
    ViewTimeline,
    TimelineScope,
    TransitionProperty,
    TransitionDuration,
    TransitionDelay,
    TransitionBehavior,
    TransitionTimingFunction,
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
    TextAlignLast,
    TextWrapMode,
    WhiteSpaceCollapse,
    Direction,
    UnicodeBidi,
    WritingMode,
    TextOverflow,
    WebkitLineClamp,
    LineClamp,
    LetterSpacing,
    WordSpacing,
    FontVariant,
    FontSynthesis,
    FontSynthesisWeight,
    FontSynthesisStyle,
    FontSynthesisSmallCaps,
    FontStretch,
    FontVariationSettings,
    FontOpticalSizing,
    FontFeatureSettings,
    FontVariantLigatures,
    FontVariantNumeric,
    FontVariantCaps,
    FontVariantEastAsian,
    FontKerning,
    WordBreak,
    OverflowWrap,
    VerticalAlign,
    TextTransform,
    TextIndent,
    TabSize,
    CaptionSide,
    TextDecoration,
    TextDecorationLine,
    TextDecorationColor,
    TextDecorationThickness,
    TextDecorationStyle,
    TextDecorationSkipInk,
    TextUnderlineOffset,
    TextBox,
    TextBoxTrim,
    TextBoxEdge,
    WhiteSpace,
    TextWrap,
    TextWrapStyle,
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
    RowGap,
    ColumnGap,
    ColumnCount,
    ColumnWidth,
    Columns,
    ColumnRule,
    ColumnRuleWidth,
    ColumnRuleStyle,
    ColumnRuleColor,
    ColumnSpan,
    BreakInside,
    ContainerType,
    ContentVisibility,
    ContainIntrinsicSize,
    ContainIntrinsicWidth,
    ContainIntrinsicHeight,
    ContainerName,
    ContainerShorthand,
    ViewTransitionName,
    ViewTransitionClass,
    ScrollBehavior,
    ScrollbarWidth,
    ScrollPadding, // each group in this order: all, top, right, bottom, left, block, inline
    ScrollPaddingTop,
    ScrollPaddingRight,
    ScrollPaddingBottom,
    ScrollPaddingLeft,
    ScrollPaddingBlock,
    ScrollPaddingInline,
    ScrollMargin,
    ScrollMarginTop,
    ScrollMarginRight,
    ScrollMarginBottom,
    ScrollMarginLeft,
    ScrollMarginBlock,
    ScrollMarginInline,
    GridTemplateColumns,
    GridTemplateRows,
    GridTemplateAreas,
    GridTemplate,
    Grid,
    GridAutoRows,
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
std::vector<std::string> property_names(); // all that lookup_prop_id() knows, with the old names that Chromium has too
bool zoom_seen(); // some page has used this property, which few do
std::string_view separate_tokens(std::string_view value, std::string& buf); // puts spaces where they were left out
std::string_view standard_name(std::string_view prop); // -webkit-filter: filter
std::string_view standard_value(std::string_view old_prop, std::string_view val); // page-break-before: always

// Of a tag ('t'), an id ('#') or a class ('.')
inline uint64_t selector_hash(char kind, std::string_view s) {
    uint64_t h = 14695981039346656037ull ^ static_cast<unsigned char>(kind);
    h *= 1099511628211ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

inline uint64_t selector_bloom_bits(char kind, std::string_view s) {
    const uint64_t h = selector_hash(kind, s);
    return (1ull << (h & 63u)) | (1ull << ((h >> 6) & 63u));
}

// The tags, ids and classes of all ancestors of an element
struct AncestorFilter {
    static constexpr size_t kSlots = 4096;
    std::array<uint64_t, kSlots / 64> bits{};
    static uint16_t key(uint64_t hash) { return static_cast<uint16_t>(1 + (hash >> 12) % kSlots); }
    void set(uint16_t k) { bits[(k - 1u) / 64] |= 1ull << ((k - 1u) % 64); }
    bool has(uint16_t k) const { return bits[(k - 1u) / 64] >> ((k - 1u) % 64) & 1; }
    void add(const Node* n);
};

// Some of what a match demands; those left out only cost a closer look
struct SelectorKeys {
    std::array<uint16_t, 4> keys{}; // AncestorFilter::key(), 0: none
    void add(uint16_t k) {
        for (uint16_t& have : keys) {
            if (have == k) return;
            if (!have) { have = k; return; }
        }
    }
    void keep_common(const SelectorKeys& o) {
        const auto all = std::exchange(keys, {});
        for (const uint16_t k : all)
            if (k && std::find(o.keys.begin(), o.keys.end(), k) != o.keys.end()) add(k);
    }
    bool may_match(const AncestorFilter* f) const {
        for (const uint16_t k : keys) {
            if (!k) break;
            if (!f || !f->has(k)) return false;
        }
        return true;
    }
};

struct SiblingInfo {
    const Node* node = nullptr;
    int elem_index = 0;    // 1-based element index among parent's element children
    int total_elems = 0;   // total element children of parent
    int of_type_index = 0; // 1-based index among same-tag element siblings (0 if not computed)
    int total_of_type = 0; // total same-tag element children of parent (0 if not computed)
};

// The element whose rules are looked for; the elements whose place decides are told that while one is set
struct MatchSubject {
    explicit MatchSubject(const Node* n);
    ~MatchSubject();
    MatchSubject(const MatchSubject&) = delete;
    MatchSubject& operator=(const MatchSubject&) = delete;

private:
    const Node* _before;
};

enum class PseudoElement : uint8_t {
    None,
    Before,
    After,
    Placeholder,
    FirstLetter,
    Marker,
    Backdrop,
    FileButton, // ::file-selector-button
    Scrollbar, // ::-webkit-scrollbar
    Slotted,
    ViewTransition, // one of its pseudo-elements, which are elements of a tree of their own: Document::transition
    Other,
};

enum class Combinator : uint8_t {
    None,
    Descendant, // ' '
    Child,      // '>'
    Adjacent,   // '+'
    Sibling,    // '~'
    Part,       // from the host to what ::part() names in its shadow tree
};

struct ComplexSelector;

struct HasBranch {
    Combinator lead = Combinator::Descendant;
    std::shared_ptr<const std::vector<ComplexSelector>> selectors;
    std::vector<ComplexSelector> anchored; // the same selectors tied to the element :has() is evaluated for
};

struct ParsedPseudo {
    enum class Kind : uint8_t {
        Unknown = 0,
        Hover,
        Active,
        Focus,
        FocusVisible,
        Modal,
        Open,
        PopoverOpen,
        Fullscreen,
        ViewTransition, // `types` is empty for :active-view-transition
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
        Valid,
        Invalid,
        UserValid,
        UserInvalid,
        InRange,
        OutOfRange,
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
        NoPicture, // of the built-in sheet
        State,
        Scope,
        Host,
        HostFn,
        HostContextFn,
        SlottedFn,
        DirLtr,
        DirRtl,
        Never, // valid, but matches nothing here
        Namespace, // `arg` is its URL
        Lang,
        Has,
        Not,
        IsOrWhere,
        NthChild,
        NthLastChild,
        NthOfType,
        NthLastOfType,
        HasAnchor, // the element a :has() is evaluated for
    };
    Kind kind = Kind::Unknown;
    bool nth_valid = false;
    int nth_a = 0;
    int nth_b = 0;
    std::string arg; // lowercased/unquoted argument for :lang(...)
    std::vector<std::string> types; // of :active-view-transition-type()
    bool memoize = false; // inner list nests further lists: cost would multiply per level
};

// Caches that keep selector matching linear while the DOM does not change, e.g. during one restyle or query:
// sibling positions, sibling scans, :nth-child(of S), nested selector lists and :has().
struct MatchMemo;
// Elements a :has() selector may visit by plain walks per restyle; then an index of its matches is built.
extern size_t has_direct_visits;

struct ScopedMatchMemo {
    std::unique_ptr<MatchMemo> memo;
    MatchMemo* prev = nullptr;
    ScopedMatchMemo();
    ~ScopedMatchMemo();
    ScopedMatchMemo(const ScopedMatchMemo&) = delete;
    ScopedMatchMemo& operator=(const ScopedMatchMemo&) = delete;
};

// CSS View Transitions 1, 3.2: ::view-transition-group(name.class)
struct TransitionPart {
    std::string tag;  // as that of the node
    std::string name; // or *, or empty for classes alone
    std::vector<std::string> classes;
    bool only_child = false;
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
    std::vector<std::string> part_names; // of ::part(), which begins a compound of its own
    std::shared_ptr<TransitionPart> transition; // what PseudoElement::ViewTransition stands for
    bool has_scope_pseudo = false;
    bool has_nth_of_type = false;
    bool has_host_pseudo = false; // may match the shadow host
    bool host_only = false;       // matches nothing but the shadow host
    uint16_t nest_refs = 0;       // number of `&` in this compound
    uint64_t bloom = 0;           // filter of the tag, id and classes that a match must have
};

struct ComplexSelector {
    std::vector<SimpleSelector> parts;
    std::vector<Combinator> combinators;
    Specificity specificity;
    SelectorKeys ancestor_keys;  // of what the ancestors must have
    SelectorKeys subject_keys;   // of what the subject itself must have
    uint64_t subject_bloom = 0;  // selector_bloom_bits() of the same
    bool has_nest_ref = false;   // contains the nesting selector `&`
    bool has_inner_list = false; // contains :is(), :where(), :not() or `&`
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

// CSS Containment 3: @container <name>? <query>?
struct ContainerCondition {
    std::string name;
    std::string query;
    bool needs_inline = false, needs_block = false; // asks for that size
    bool operator==(const ContainerCondition&) const = default;
};
using ContainerConditions = std::vector<std::shared_ptr<const ContainerCondition>>; // outermost to innermost

struct StyleRule {
    std::vector<ComplexSelector> selectors;
    std::vector<Declaration> declarations;
    uint32_t order = 0;
    std::string layer; // cascade layer name (empty = unlayered)
    std::vector<ScopeCondition> scopes; // enclosing @scope blocks (outermost to innermost)
    ContainerConditions containers;     // enclosing @container blocks
    bool starting = false;              // within @starting-style
    uint64_t source = 0;                // fingerprint of its text, and of the rules and conditions around it without the layer
};

struct PropertyRule {
    std::string name;          // custom property name (e.g. "--accent")
    std::string syntax;        // e.g. "<color>", "<length>", "*"
    bool        inherits = true;
    std::string initial_value; // empty if omitted (valid only for syntax: "*")
};

// How a value joins the one below it
enum class AnimationComposition : uint8_t { Replace, Add, Accumulate };

struct KeyframeStop {
    float offset = 0.0f; // 0.0 .. 1.0
    std::vector<Declaration> declarations;
};

struct KeyframesRule {
    std::string name;
    std::vector<KeyframeStop> stops;
};

struct PositionTryRule {
    std::string name;
    std::vector<Declaration> declarations; // only those that count in it
};

// Before the name of an installed font among the URLs of a rule, src: local()
inline constexpr char kLocalFont = '=';
inline bool is_local_font(const std::string& url) { return !url.empty() && url[0] == kLocalFont; }

struct FontFaceRule {
    std::string family;
    std::string src_url;                               // the first of `srcs`
    std::vector<std::string> srcs;                     // in the order to try them, formats that cannot be used are left out
    float       weight_min = 400.0f, weight_max = 400.0f;
    float       stretch_min = 100.0f, stretch_max = 100.0f; // percent
    bool        italic = false, upright = true;
    bool        auto_weight = true, auto_stretch = true, auto_style = true;
    std::vector<std::pair<uint32_t, uint32_t>> ranges; // unicode-range, empty for all characters
    float       size = 1.0f, ascent = -1.0f, descent = -1.0f, line_gap = -1.0f; // as in FontFaceDecl
    std::shared_ptr<const std::vector<Declaration>> descriptors; // as written, without `src`
    bool        valid = true;                          // false if one of them cannot be read
};

struct SheetImport {
    std::string url;         // resolved, its media query and supports() hold
    bool layered = false;
    std::string layer;       // empty is a nameless one
    size_t layers_before = 0; // of layer_order, those named in front of it
};

// The rules of a sheet. Its copies have them in common until one is changed
class RuleList {
public:
    const StyleRule* data() const { return _rules ? _rules->data() : nullptr; }
    size_t size() const { return _rules ? _rules->size() : 0; }
    bool empty() const { return size() == 0; }
    const StyleRule* begin() const { return data(); }
    const StyleRule* end() const { return data() + size(); }
    const StyleRule& operator[](size_t i) const { return (*_rules)[i]; }
    const StyleRule& front() const { return _rules->front(); }
    const StyleRule& back() const { return _rules->back(); }
    std::vector<StyleRule>& edit() {
        if (!_rules) _rules = std::make_shared<std::vector<StyleRule>>();
        else if (_rules.use_count() > 1) _rules = std::make_shared<std::vector<StyleRule>>(*_rules);
        return *_rules;
    }
private:
    std::shared_ptr<std::vector<StyleRule>> _rules;
};

struct Stylesheet {
    RuleList rules;
    std::vector<KeyframesRule> keyframes;
    std::vector<FontFaceRule> font_faces;
    std::vector<PositionTryRule> position_tries;
    std::vector<PropertyRule> properties;
    std::vector<std::string> layer_order; // ordered cascade layers (earliest = lowest normal priority)
    std::vector<SheetImport> imports;
    std::string base_url;                 // base URL of this stylesheet for relative url() resolution
    Encoding encoding = Encoding::None;   // of the file, None for one that is part of a document
    uint64_t sheet_id = 0;
    uint64_t source_hash = 0; // FNV-1a hash of original CSS source text
    uint64_t other_rules = 0; // fingerprint of all that are no style rules, 0 without any
};

// The sheet as it counts when it is imported into a layer
void put_into_layer(Stylesheet& sheet, const std::string& layer);

struct ComputedStyle;

// What ch, ex, cap and ic are in px
struct GlyphUnits {
    float ch = 0.0f, ex = 0.0f, cap = 0.0f, ic = 0.0f;
    bool operator==(const GlyphUnits&) const = default;
};

struct GlyphSizes {
    virtual GlyphUnits of(const ComputedStyle& font) = 0;

protected:
    ~GlyphSizes() = default;
};

struct MediaEnv {
    float vw = 1280.0f;
    float vh = 800.0f;
    float dpr = 1.0f;
    bool  coarse_pointer = false; // smartphones & tablets (pointer: coarse, hover: none)
    uint32_t frame = 0;           // the <iframe> of the document, 0 for the page
    float em = 16.0f, rem = 16.0f; // of a container query
    GlyphSizes* glyphs = nullptr; // of the fonts of the page; null: those of an ordinary font
    bool  virtual_screen = false; // headless or emulated device: device-width/height use viewport
    uint32_t page = 0;            // its number in the font engine
};

// CSS Conditional 3: the condition of @supports, and one declaration in it, in lower case
bool eval_supports_condition(std::string_view cond);
// A length other than 0 without a unit, which is valid in quirks mode only
bool lacks_unit(std::string_view prop, std::string_view val);
bool takes_lengths(PropId id); // and no numbers
bool has_length_quirk(PropId id); // a number is a length in quirks mode
bool supports_declaration(std::string_view prop, std::string_view val);
// The "width", "style" or "color" in the value of a border, an outline or a column rule; "initial" without one, empty if invalid
std::string line_part(std::string_view value, std::string_view part);

// `custom` gives the value of a custom property of the container, or null
bool eval_container_condition(const ContainerCondition& c, const MediaEnv& size, const std::function<const std::string*(std::string_view)>& custom);

bool eval_media_query(std::string_view mq, const MediaEnv& env);
bool eval_media_query(std::string_view mq, float viewport_w, float viewport_h);
// A length of a media feature or of `sizes`, where em is the initial font size. False for anything else.
bool media_length(std::string_view s, const MediaEnv& env, float& px);
// Width of an image by its `sizes` attribute (HTML 4.8.4.2.2), in CSS pixels
float source_size(std::string_view sizes, const MediaEnv& env);
// Reads the number at the start of `s` (CSS Syntax L3 §4.3.12), such as the 1e3 of `1e3px`, limited to the range of
// float. Returns its length, 0 for none.
size_t scan_css_number(std::string_view s, float& out);

Stylesheet parse_css(std::string_view css, const MediaEnv& env, std::string_view base_url = {});
Stylesheet parse_css(std::string_view css, float viewport_w = 1280.0f, float viewport_h = 800.0f,
                     std::string_view base_url = {});
// Ends the strings and functions that are still open at the end of `s`, as CSS Syntax does; `buf` holds a changed text.
std::string_view close_blocks(std::string_view s, std::string& buf);
std::vector<Declaration> parse_declarations(std::string_view decls, bool drop_unknown); // of a rule
bool cut_important(std::string_view& val); // takes the priority off the value
std::vector<Declaration> parse_inline_style(std::string_view decls);
struct Url;
FontFaceRule font_face_rule(std::vector<Declaration> descriptors, const Url& base);
std::vector<Declaration> parse_inline_style(std::string_view decls, bool drop_unknown);
std::vector<ComplexSelector> parse_selector_list(std::string_view input);
bool is_valid_selector(std::string_view input, bool nested = false); // nested: in a style rule or @scope, may begin with a combinator

std::string_view language_of(const Node* node); // by the lang attributes
// :scope is `scope_root`, or the root element without one
bool matches_selector(const Node* node, const ComplexSelector& sel, std::string_view doc_hash = {}, const Node* scope_root = nullptr);
bool matches_transition_part(const Node& part, const TransitionPart& want);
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
// `host` is the one in the tree of the rule that shows all the named parts of `node`; the names are the caller's business
bool matches_part_selector(const Node* node, const Node* host, const ComplexSelector& sel, const Node* scope_root,
                           const Node* shadow_host, PseudoElement pe, std::string_view doc_hash);
bool matches_slotted_selector(const Node* slotted_node, const Node* slot_node,
                              const ComplexSelector& sel, const Node* shadow_host,
                              std::string_view doc_hash = {});
bool matches_selector_list(const Node* node, const std::vector<ComplexSelector>& sels, std::string_view doc_hash = {}, const Node* scope_root = nullptr);
Node* query_selector(Node* root, std::string_view selector, const Node* scope_root = nullptr);
std::vector<Node*> query_selector_all(Node* root, std::string_view selector, const Node* scope_root = nullptr);

// The place of the first `stop` without a backslash before it, or the size
size_t find_unescaped(std::string_view s, char stop, size_t from);
// Resolves the escapes of a string or an url()
std::string unescape_css_string(std::string_view s);
// The pseudo-element of a view transition that a script names, like ::view-transition-old(x); null for others and if it is not there
Node* named_transition_part(const Document& doc, std::string_view pseudo, bool* names_one = nullptr);
std::string serialize_identifier(std::string_view name); // CSSOM 2.1

} // namespace brwsr
