// Which elements a DOM change can restyle, derived from the selectors in use
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/invalidation.h"
#include "html/form_values.h"

#include "core/str.h"

#include <algorithm>

namespace brwsr {

namespace {

// Per key; further entries are merged into broader ones.
constexpr size_t kMaxDepsPerKey = 32;

uint64_t demanded_bloom(const SimpleSelector& ss) {
    uint64_t bits = 0;
    if (!ss.tag.empty() && ss.tag != "*") bits |= selector_bloom_bits('t', ss.tag);
    if (!ss.id.empty()) bits |= selector_bloom_bits('#', ss.id);
    for (const auto& cls : ss.classes) bits |= selector_bloom_bits('.', cls);
    return bits;
}

bool is_structural(ParsedPseudo::Kind k) {
    using K = ParsedPseudo::Kind;
    switch (k) {
    case K::FirstChild: case K::LastChild: case K::OnlyChild: case K::Empty:
    case K::FirstOfType: case K::LastOfType: case K::OnlyOfType:
    case K::NthChild: case K::NthLastChild: case K::NthOfType: case K::NthLastOfType:
        return true;
    default:
        return false;
    }
}

// Sibling or structural conditions anywhere in a :has() argument: inserting one node can affect others.
bool depends_on_siblings(const std::vector<ComplexSelector>& list, int depth = 0) {
    for (const auto& sel : list) {
        for (Combinator c : sel.combinators)
            if (c == Combinator::Adjacent || c == Combinator::Sibling) return true;
        for (const auto& ss : sel.parts) {
            for (size_t i = 0; i < ss.parsed_pseudos.size(); ++i) {
                if (is_structural(ss.parsed_pseudos[i].kind)) return true;
                if (depth > 4 || (ss.pseudo_selectors[i] && depends_on_siblings(*ss.pseudo_selectors[i], depth + 1)))
                    return true;
            }
        }
    }
    return false;
}

template <class F>
void for_each_token(std::string_view s, F&& f) {
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && is_ascii_space(s[i])) ++i;
        const size_t b = i;
        while (i < s.size() && !is_ascii_space(s[i])) ++i;
        if (i > b) f(s.substr(b, i - b));
    }
}

bool has_token(std::string_view s, std::string_view want) {
    bool hit = false;
    for_each_token(s, [&](std::string_view t) { hit |= t == want; });
    return hit;
}

} // namespace

uint64_t node_bloom_bits(const Node* n) {
    if (!n || !n->is_element()) return 0;
    if (n->style_bits) return n->style_bits;
    uint64_t bits = selector_bloom_bits('t', n->tag);
    bool seen_id = false, seen_cls = false;
    for (const auto& kv : n->attrs) {
        if (!seen_id && ascii_ieq(kv.first, "id")) {
            seen_id = true;
            if (!kv.second.empty()) bits |= selector_bloom_bits('#', kv.second);
        } else if (!seen_cls && ascii_ieq(kv.first, "class")) {
            seen_cls = true;
            std::string_view cs = kv.second;
            size_t i = 0, len = cs.size();
            while (i < len) {
                while (i < len && is_ascii_space(cs[i])) ++i;
                size_t s = i;
                while (i < len && !is_ascii_space(cs[i])) ++i;
                if (i > s) bits |= selector_bloom_bits('.', cs.substr(s, i - s));
            }
        }
        if (seen_id && seen_cls) break;
    }
    n->style_bits = bits;
    return bits;
}

void AncestorFilter::add(const Node* n) {
    if (!n->is_element()) return;
    const auto put = [&](char kind, std::string_view s) { set(key(selector_hash(kind, s))); };
    put('t', n->tag);
    if (const auto& id = n->id_attr(); !id.empty()) put('#', id);
    for_each_token(n->attr_lower("class"), [&](std::string_view cls) { put('.', cls); });
}

// Reach of N when the compound to the right of combinator `c` has reach `after`.
SelectorDeps::Reach SelectorDeps::step(Combinator c, Reach after) {
    Reach r;
    r.flags = after.flags & Reach::Everything;
    if (c == Combinator::Descendant || c == Combinator::Child || c == Combinator::Part) {
        r.flags |= Reach::Subtree;
        return r;
    }
    const uint32_t own = c == Combinator::Adjacent ? 1u : Reach::kAll;
    r.next = static_cast<uint16_t>(std::min<uint32_t>(own + after.next, Reach::kAll));
    if (after.flags & (Reach::Self | Reach::Siblings)) r.flags |= Reach::Siblings;
    if (after.flags & (Reach::Subtree | Reach::SiblingTrees)) r.flags |= Reach::Siblings | Reach::SiblingTrees;
    if (after.flags & Reach::Family) r.flags |= Reach::Family;
    return r;
}

void SelectorDeps::add_dep(DepList& list, const Dep& dep) {
    Dep* same = nullptr;
    for (auto& d : list) {
        if (!(d.reach == dep.reach) || d.in_has != dep.in_has || d.has_siblings != dep.has_siblings) continue;
        if ((d.bloom & ~dep.bloom) == 0) return; // already covered by a less specific entry
        same = &d;
    }
    if (same && list.size() >= kMaxDepsPerKey) same->bloom &= dep.bloom;
    else list.push_back(dep);
}

void SelectorDeps::add_list(const std::vector<ComplexSelector>& list, Reach subject, const Dep* has, bool nested) {
    if (!_seen.emplace(&list, subject.key() | (nested ? 1u << 31 : 0u), has ? has->bloom : 0,
                       has ? has->reach.key() | (has->has_siblings ? 1u << 30 : 0u) | 1u << 31 : 0u).second) return;
    for (const auto& sel : list) {
        Dep outside;
        const Dep* ctx = has;
        if (has && nested && sel.parts.size() > 1) {
            // `:has(:is(.a .b))`: .a may sit above the anchor
            outside = *has;
            outside.reach.flags |= Reach::Everything;
            ctx = &outside;
        }
        Reach r = subject;
        for (size_t i = sel.parts.size(); i-- > 0;) {
            if (i + 1 < sel.parts.size()) r = step(sel.combinators[i], r);
            add_compound(sel.parts[i], r, ctx);
        }
    }
}

void SelectorDeps::add_compound(const SimpleSelector& ss, Reach reach, const Dep* has) {
    const Dep dep = has ? *has : Dep{demanded_bloom(ss), reach, false, false};
    auto attr = [&](std::string_view name) { add_dep(_attrs[std::string(name)], dep); };
    auto state = [&](StyleState s) { add_dep(_states[static_cast<size_t>(s)], dep); };
    auto from_around = [&](const char* name) { // decided by the nearest ancestor-or-self with the attribute
        Dep d = dep;
        d.bloom = 0;
        if (has) d.reach.flags |= Reach::Everything;
        else d.reach.flags |= Reach::Subtree | (reach.flags & (Reach::Siblings | Reach::SiblingTrees) ? Reach::SiblingTrees : 0);
        add_dep(_attrs[name], d);
    };

    for (const auto& cls : ss.classes) add_dep(_classes[cls], dep);
    if (!ss.id.empty()) add_dep(_ids[ss.id], dep);
    for (const auto& am : ss.attrs) attr(ascii_lower(am.name));
    if (!ss.part_names.empty()) {
        attr("part");
        add_dep(_attrs["exportparts"], {0, Reach{Reach::Subtree, 0}, false, false});
    }

    using K = ParsedPseudo::Kind;
    for (size_t i = 0; i < ss.parsed_pseudos.size(); ++i) {
        const K kind = ss.parsed_pseudos[i].kind;
        const auto* inner = ss.pseudo_selectors[i].get();
        switch (kind) {
        case K::Hover: state(StyleState::Hover); break;
        case K::Active: state(StyleState::Active); break;
        case K::Focus:
        case K::FocusVisible: state(StyleState::Focus); break;
        case K::FocusWithin: state(StyleState::FocusWithin); break;
        case K::Checked: state(StyleState::Checked); attr("checked"); attr("selected"); break;
        case K::Default: state(StyleState::DefaultButton); attr("checked"); attr("selected"); attr("type"); break;
        case K::Indeterminate: state(StyleState::Checked); for (const char* name : {"checked", "value", "type", "name"}) attr(name); break;
        case K::PlaceholderShown: state(StyleState::Value); attr("placeholder"); attr("value"); break;
        case K::Valid:
        case K::Invalid:
        case K::UserValid:
        case K::UserInvalid:
        case K::InRange:
        case K::OutOfRange: state(StyleState::Validity); break;
        case K::Required:
        case K::Optional: attr("required"); attr("type"); break;
        case K::ReadOnly:
        case K::ReadWrite: attr("readonly"); attr("disabled"); attr("type"); from_around("contenteditable"); break;
        case K::Disabled:
        case K::Enabled: attr("disabled"); break;
        case K::Link: attr("href"); attr("xlink:href"); break;
        case K::Target: attr("id"); break;
        case K::Defined: state(StyleState::Defined); break;
        case K::NoPicture: state(StyleState::Picture); break;
        case K::State: state(StyleState::Custom); break;
        case K::Open: attr("open"); break;
        case K::Modal:
        case K::PopoverOpen: state(StyleState::TopLayer); break;
        case K::Fullscreen: state(StyleState::Fullscreen); break;
        case K::ViewTransition: state(StyleState::Transition); break;
        case K::DirLtr:
        case K::DirRtl:
        case K::Lang: from_around(kind == K::Lang ? "lang" : "dir"); break;
        case K::Empty:
            if (!has) add_dep(_empty, dep);
            break;
        case K::Not:
        case K::IsOrWhere:
        case K::HostFn:
            if (inner) add_list(*inner, reach, has, true);
            break;
        case K::HostContextFn: // the argument is for something around the host
            if (inner) add_list(*inner, Reach{Reach::Self | Reach::Subtree, 0}, has, true);
            break;
        case K::SlottedFn:
            // The argument is matched against the slotted element itself
            if (inner) add_list(*inner, Reach{Reach::Self, 0}, has, true);
            break;
        case K::NthChild:
        case K::NthLastChild:
            if (inner) add_list(*inner, Reach{Reach::Family, 0}, has, true);
            break;
        case K::Has: {
            if (i >= ss.pseudo_has_branches.size()) break;
            for (const auto& br : ss.pseudo_has_branches[i]) {
                Dep anchor{demanded_bloom(ss), reach, true, br.lead == Combinator::Adjacent || br.lead == Combinator::Sibling};
                for (const auto& rel : *br.selectors)
                    for (Combinator c : rel.combinators) anchor.has_siblings |= c == Combinator::Adjacent || c == Combinator::Sibling;
                if (has) anchor.reach.flags |= Reach::Everything;
                add_list(*br.selectors, Reach{}, &anchor, false);
                add_dep(_has, anchor);
                const bool any = br.lead == Combinator::Adjacent || br.lead == Combinator::Sibling ||
                                 depends_on_siblings(*br.selectors);
                _has_any |= any;
                for (const auto& rel : *br.selectors) {
                    const uint64_t bloom = demanded_bloom(rel.parts.back());
                    if (std::find(_has_args.begin(), _has_args.end(), bloom) == _has_args.end()) _has_args.push_back(bloom);
                }
            }
            break;
        }
        default: break;
        }
    }
}

void SelectorDeps::add_sheet(const Stylesheet& sheet) {
    _seen.clear(); // addresses are only unique while the sheet exists
    for (const auto& rule : sheet.rules) {
        if (rule.source != 0 && !_known_rules.insert(rule.source).second) continue;
        ++_added;
        add_list(rule.selectors, Reach{Reach::Self, 0}, nullptr, false);
        for (const auto& scope : rule.scopes) {
            // Whether a rule applies inside a scope depends on its root and limits above
            const Reach inside{Reach::Self | Reach::Subtree, 0};
            add_list(scope.root, inside, nullptr, false);
            add_list(scope.limit, inside, nullptr, false);
        }
        // Values that show attributes, also through variables further down
        for (const auto& d : rule.declarations)
            for (size_t at = 0; (at = d.value.find("attr(", at)) != std::string::npos;) {
                const std::string_view arg = trim_view(std::string_view(d.value).substr(at += 5));
                add_dep(_attrs[ascii_lower(arg.substr(0, arg.find_first_of("), \t\n")))], Dep{0, Reach{Reach::Self | Reach::Subtree, 0}, false, false});
            }
    }
    _seen.clear();
}

void SelectorDeps::add_shadow_sheet(const Stylesheet& sheet) {
    const size_t of_document = _added;
    if (_shadow_sources.insert(sheet.source_hash).second) add_sheet(sheet);
    _added = of_document;
}

void SelectorDeps::spread(Node& n, Reach reach) {
    Document* doc = n.owner_doc;
    // The new styles decide whether a layout is needed
    if (reach.flags & Reach::Everything) return doc->mark_style_dirty();
    if (reach.flags & Reach::Family) {
        Node* p = n.parent;
        doc->mark_style_dirty(p && p->shadow_host ? p->shadow_host : p, false);
        return;
    }
    // Pictures of SVG take styles over in their own way
    const bool svg = namespace_of(&n) == Node::Ns::Svg;
    const auto mark = [&](Node* at, uint16_t below) {
        if ((reach.flags & below) || svg || at == doc->root.get()) doc->mark_style_dirty(at, false);
        else doc->mark_own_style_dirty(at);
    };
    if (reach.flags & (Reach::Self | Reach::Subtree)) mark(&n, Reach::Subtree);
    if (reach.flags & Reach::Siblings) {
        uint32_t left = reach.next;
        for (Node* s = n.next_element_sibling(); s && left > 0; s = s->next_element_sibling()) {
            mark(s, Reach::SiblingTrees);
            if (left != Reach::kAll) --left;
        }
    }
}

void SelectorDeps::apply(Node& n, const DepList& list, uint64_t bloom) const {
    for (const Dep& d : list) {
        if (d.reach.flags & Reach::Everything) return spread(n, d.reach); // the anchor can be anywhere
        if (!d.in_has) {
            if ((d.bloom & ~bloom) == 0) spread(n, d.reach);
            continue;
        }
        auto check = [&](Node* a) {
            if (a->is_element() && (d.bloom & ~node_bloom_bits(a)) == 0) spread(*a, d.reach);
        };
        for (Node* p = &n; p; p = p->parent ? p->parent : p->shadow_host) {
            if (p != &n) check(p);
            if (d.has_siblings)
                for (Node* s = p->prev_element_sibling(); s; s = s->prev_element_sibling()) check(s);
        }
    }
}

void SelectorDeps::attr_changed(Node& n, std::string_view name, const std::string* old_value,
                                const std::string* new_value) const {
    const std::string_view was = old_value ? std::string_view(*old_value) : std::string_view{};
    const std::string_view now = new_value ? std::string_view(*new_value) : std::string_view{};
    uint64_t bloom = node_bloom_bits(&n);
    auto lookup = [&](const DepMap& map, std::string_view key) {
        if (auto it = map.find(key); it != map.end()) apply(n, it->second, bloom);
    };
    if (name == "class") {
        // A compound may have matched with the old classes or match with the new ones
        for_each_token(was, [&](std::string_view t) { bloom |= selector_bloom_bits('.', t); });
        for_each_token(was, [&](std::string_view t) { if (!has_token(now, t)) lookup(_classes, t); });
        for_each_token(now, [&](std::string_view t) { if (!has_token(was, t)) lookup(_classes, t); });
    } else if (name == "id") {
        if (!was.empty()) bloom |= selector_bloom_bits('#', was);
        if (!was.empty()) lookup(_ids, was);
        if (!now.empty()) lookup(_ids, now);
    }
    lookup(_attrs, name);
    static constexpr std::string_view kOfValidity[] = {"checked", "disabled", "form", "max", "maxlength", "min", "minlength", "multiple", "name", "pattern",
                                                       "readonly", "required", "selected", "size", "step", "type", "value"};
    if (std::binary_search(std::begin(kOfValidity), std::end(kOfValidity), name)) {
        validity_changed(n);
        if (Node* form = name == "form" && old_value && n.owner_doc ? n.owner_doc->get_element_by_id(was) : nullptr) validity_changed(*form);
        if (name == "type" || name == "form") default_button_changed(n);
        if (Node* form = name == "form" && old_value && n.owner_doc ? n.owner_doc->get_element_by_id(was) : nullptr) default_button_changed(*form);
        if (name == "disabled" && n.tag == "fieldset" && !_states[static_cast<size_t>(StyleState::Validity)].empty()) spread(n, {Reach::Subtree});
    }
    if (name == "disabled" && (n.tag == "fieldset" || n.tag == "optgroup") && _attrs.find(name) != _attrs.end()) spread(n, {Reach::Subtree}); // :disabled
}

// Of a control, or of something inside one: with it change its radio buttons, fieldsets and form
void SelectorDeps::validity_changed(Node& n) const {
    const DepList& list = _states[static_cast<size_t>(StyleState::Validity)];
    if (list.empty()) return;
    const auto mark = [&](Node* c) { apply(*c, list, node_bloom_bits(c)); };
    if (n.is_element()) mark(&n);
    if (n.tag == "input" && ascii_ieq(n.attr_lower("type"), "radio"))
        for (Node* other : radio_group(&n)) mark(other);
    for (Node* p = n.parent; p; p = p->parent)
        if (p->tag == "fieldset" || p->tag == "form" || p->tag == "select" || p->tag == "textarea") mark(p);
    if (const std::string* id = n.owner_doc ? n.find_attr_lower("form") : nullptr)
        if (Node* form = n.owner_doc->get_element_by_id(*id)) mark(form);
}

// A button came, went or changed: another one may be the default button of its form
void SelectorDeps::default_button_changed(Node& n) const {
    const DepList& list = _states[static_cast<size_t>(StyleState::DefaultButton)];
    if (list.empty()) return;
    const Node* form = n.tag == "form" ? &n : form_owner(&n);
    for (const Node* p = n.parent; p && !form; p = p->parent) if (p->tag == "form") form = p;
    if (form) for (Node* c : form_controls(form)) if (is_submit_button(*c)) apply(*c, list, node_bloom_bits(c));
}

void SelectorDeps::state_changed(Node& n, StyleState state) const {
    if (state == StyleState::Value || state == StyleState::Checked || state == StyleState::Validity) validity_changed(n);
    if (state == StyleState::Validity) return;
    const DepList& list = _states[static_cast<size_t>(state)];
    if (!list.empty()) apply(n, list, node_bloom_bits(&n));
}

void SelectorDeps::structure_changed(Node& parent) {
    if (_structure_marked == parent.id) return;
    _structure_marked = parent.id;
    if (!_empty.empty()) apply(parent, _empty, node_bloom_bits(&parent));
    validity_changed(parent);
    default_button_changed(parent);
    if (!_has.empty() && (_has_args_changed || _has_any)) {
        // `parent` itself can be the anchor, too
        for (const Dep& d : _has)
            if (parent.is_element() && (d.bloom & ~node_bloom_bits(&parent)) == 0) spread(parent, d.reach);
        apply(parent, _has, 0);
    }
}

void SelectorDeps::connection_changed(Node& n) {
    if (n.is_element() && n.has_attr_lower("form")) validity_changed(n), default_button_changed(n);
    if (_has_args_changed || _has_args.empty() || !n.is_element()) return;
    const uint64_t bloom = node_bloom_bits(&n);
    if (std::none_of(_has_args.begin(), _has_args.end(), [&](uint64_t a) { return (a & ~bloom) == 0; })) return;
    _has_args_changed = true;
    _structure_marked = 0;
}

namespace {

// What only one of two lists of sheets has; false if that is more than style rules
bool differing_rules(const std::vector<Stylesheet>& was, const std::vector<Stylesheet>& now, std::vector<const StyleRule*>& out) {
    const auto same_sheet = [](const Stylesheet& a, const Stylesheet& b) { return a.sheet_id != 0 && a.sheet_id == b.sheet_id; };
    const size_t common = std::min(was.size(), now.size());
    size_t head = 0, tail = 0;
    while (head < common && same_sheet(was[head], now[head])) ++head;
    while (tail < common - head && same_sheet(was[was.size() - 1 - tail], now[now.size() - 1 - tail])) ++tail;
    struct Part {
        std::vector<const StyleRule*> rules;
        std::vector<std::string_view> layers;
        std::vector<uint64_t> others;
    };
    const auto part_of = [&](const std::vector<Stylesheet>& sheets) {
        Part p;
        for (size_t i = head; i < sheets.size() - tail; ++i) {
            for (const StyleRule& r : sheets[i].rules) p.rules.push_back(&r);
            p.layers.insert(p.layers.end(), sheets[i].layer_order.begin(), sheets[i].layer_order.end());
            if (sheets[i].other_rules) p.others.push_back(sheets[i].other_rules);
        }
        return p;
    };
    const Part a = part_of(was), b = part_of(now);
    if (a.layers != b.layers || a.others != b.others) return false;
    const auto same_rule = [](const StyleRule* x, const StyleRule* y) { return x->source != 0 && x->source == y->source && x->layer == y->layer; };
    const size_t both = std::min(a.rules.size(), b.rules.size());
    size_t first = 0, last = 0;
    while (first < both && same_rule(a.rules[first], b.rules[first])) ++first;
    while (last < both - first && same_rule(a.rules[a.rules.size() - 1 - last], b.rules[b.rules.size() - 1 - last])) ++last;
    for (const Part* p : {&a, &b})
        out.insert(out.end(), p->rules.begin() + static_cast<std::ptrdiff_t>(first), p->rules.end() - static_cast<std::ptrdiff_t>(last));
    return true;
}

} // namespace

bool mark_changed_rules(Document& doc, const std::vector<Stylesheet>& was, const std::vector<Stylesheet>& now) {
    constexpr size_t kMaxKeys = 64; // compared with every element
    struct Key {
        uint64_t bloom;
        std::string attr;
        bool operator==(const Key&) const = default;
    };
    std::vector<const StyleRule*> rules;
    if (!differing_rules(was, now, rules)) return false;
    std::vector<Key> keys;
    for (const StyleRule* rule : rules) {
        for (const ComplexSelector& sel : rule->selectors) {
            if (sel.parts.empty() || sel.parts.back().host_only) continue;
            const SimpleSelector& subject = sel.parts.back();
            Key key{sel.subject_bloom, sel.subject_bloom == 0 && !subject.attrs.empty() ? ascii_lower(subject.attrs[0].name) : std::string()};
            if (!subject.part_names.empty() || (key.bloom == 0 && key.attr.empty())) return false;
            if (std::find(keys.begin(), keys.end(), key) != keys.end()) continue;
            if (keys.size() == kMaxKeys) return false;
            keys.push_back(std::move(key));
        }
    }
    if (keys.empty()) return true;
    walk_nodes(doc.root.get(), false, [&](Node* n) {
        if (!n->is_element()) return true;
        const uint64_t bits = node_bloom_bits(n);
        if (std::none_of(keys.begin(), keys.end(), [&](const Key& k) { return (k.bloom & ~bits) == 0 && (k.attr.empty() || n->has_attr_lower(k.attr)); })) return true;
        if (namespace_of(n) == Node::Ns::Svg) {
            doc.mark_style_dirty(n, false);
            return false; // everything below is styled again as well
        }
        doc.mark_own_style_dirty(n);
        return true;
    });
    return true;
}

} // namespace brwsr
