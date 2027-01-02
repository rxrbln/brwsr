// Which elements a DOM change can restyle, derived from the selectors in use
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "css/css.h"
#include "html/dom.h"

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace brwsr {

// Tag, id and classes of an element, as selector_bloom_bits()
uint64_t node_bloom_bits(const Node* n);

// Built once per rule set. For every class, id, attribute and state it knows which elements, relative to the
// changed one, a selector mentioning it can match; changes that no selector mentions mark nothing.
struct SelectorDeps {
    void add_sheet(const Stylesheet& sheet);
    // Shadow trees share one set with the document; a source is added once.
    void add_shadow_sheet(const Stylesheet& sheet);
    size_t added_rules() const { return _added; } // of the document, also those that are gone
    size_t shadow_sheets() const { return _shadow_sources.size(); }
    // Styles are up to date again.
    void restyled() { _has_args_changed = false; _structure_marked = 0; }

    // Null values mean that the attribute is absent. Call after the change.
    void attr_changed(Node& n, std::string_view name, const std::string* old_value, const std::string* new_value) const;
    void state_changed(Node& n, StyleState state) const;
    // Children or text of `parent` changed; its own subtree is the caller's business.
    void structure_changed(Node& parent);
    void connection_changed(Node& n);

    void validity_changed(Node& n) const;
    void default_button_changed(Node& n) const;

    std::shared_ptr<const void> rule_set; // the document rules these were built from

private:
    // The elements a selector can match differently when one of its compounds starts or stops matching N.
    struct Reach {
        enum : uint8_t {
            Self = 1,          // N
            Subtree = 2,       // descendants of N
            Siblings = 4,      // `next` siblings after N
            SiblingTrees = 8,  // and their descendants
            Family = 16,       // everything below N's parent
            Everything = 32,
        };
        static constexpr uint16_t kAll = 0xffff;
        uint8_t flags = 0;
        uint16_t next = 0;

        bool operator==(const Reach&) const = default;
        uint32_t key() const { return (static_cast<uint32_t>(flags) << 16) | next; }
    };
    struct Dep {
        uint64_t bloom = 0; // tag, id and classes the compound demands from N, or from the :has() anchor
        Reach reach;
        bool in_has = false;       // N is part of a :has() argument, `reach` starts at the anchor
        bool has_siblings = false; // the anchor may be a sibling of N or of its ancestors
    };
    using DepList = std::vector<Dep>;
    using DepMap = std::unordered_map<std::string, DepList, StringViewHash, StringViewEq>;

    static Reach step(Combinator c, Reach after);
    void add_list(const std::vector<ComplexSelector>& list, Reach subject, const Dep* has, bool nested);
    void add_compound(const SimpleSelector& ss, Reach reach, const Dep* has);
    static void add_dep(DepList& list, const Dep& dep);
    void apply(Node& n, const DepList& list, uint64_t node_bloom) const;
    static void spread(Node& n, Reach reach);

    DepMap _classes, _ids, _attrs;
    DepList _states[static_cast<size_t>(StyleState::Count)];
    DepList _empty; // compounds with :empty
    DepList _has;   // :has() anchors
    std::vector<uint64_t> _has_args; // what the last compound of each :has() argument demands
    bool _has_any = false;           // some argument has sibling or structural conditions: every node counts
    bool _has_args_changed = false;  // since the last restyle, a node that a :has() may look for came or went
    uint32_t _structure_marked = 0;  // last parent handled by structure_changed()
    std::unordered_set<uint64_t> _shadow_sources;
    std::unordered_set<uint64_t> _known_rules; // StyleRule::source
    size_t _added = 0;
    // Lists already covered; `&` makes many compounds share one list
    std::set<std::tuple<const void*, uint32_t, uint64_t, uint32_t>> _seen;
};

// Marks the elements that the rules can match that only one of two lists of sheets has; false when everything is concerned
bool mark_changed_rules(Document& doc, const std::vector<Stylesheet>& was, const std::vector<Stylesheet>& now);

} // namespace brwsr
