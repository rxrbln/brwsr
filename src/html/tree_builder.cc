// Tree construction of the HTML Standard (13.2.6)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/tree_builder.h"
#include "core/str.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace brwsr {

// The names that the algorithm knows, in alphabetical order
#define BRWSR_HTML_TAGS(X) \
    X(a) X(address) X(applet) X(area) X(article) X(aside) X(b) X(base) X(basefont) X(bgsound) X(big) X(blockquote) X(body) X(br) \
    X(button) X(caption) X(center) X(code) X(col) X(colgroup) X(dd) X(details) X(dialog) X(dir) X(div) X(dl) X(dt) X(em) X(embed) \
    X(fieldset) X(figcaption) X(figure) X(font) X(footer) X(form) X(frame) X(frameset) X(h1) X(h2) X(h3) X(h4) X(h5) X(h6) X(head) \
    X(header) X(hgroup) X(hr) X(html) X(i) X(iframe) X(image) X(img) X(input) X(keygen) X(li) X(link) X(listing) X(main) X(malignmark) \
    X(marquee) X(math) X(menu) X(meta) X(mglyph) X(nav) X(nobr) X(noembed) X(noframes) X(noscript) X(object) X(ol) X(optgroup) \
    X(option) X(output) X(p) X(param) X(plaintext) X(pre) X(rb) X(rp) X(rt) X(rtc) X(ruby) X(s) X(script) X(search) X(section) X(select) \
    X(small) X(source) X(span) X(strike) X(strong) X(style) X(sub) X(summary) X(sup) X(svg) X(table) X(tbody) X(td) X(template) \
    X(textarea) X(tfoot) X(th) X(thead) X(title) X(tr) X(track) X(tt) X(u) X(ul) X(var) X(wbr) X(xmp)

enum class TreeBuilder::Tag : uint8_t {
    other,
#define X(name) name##_,
    BRWSR_HTML_TAGS(X)
#undef X
};

struct TreeBuilder::Tags {
    static constexpr std::string_view names[] = {
#define X(name) #name,
        BRWSR_HTML_TAGS(X)
#undef X
    };
    static constexpr const std::string_view* names_end = names + sizeof names / sizeof names[0];
    static_assert(std::is_sorted(names, names_end) && names_end - names < 191);

    using enum Tag;
    static constexpr Set headings = {h1_, h2_, h3_, h4_, h5_, h6_};
    static constexpr Set cells = {td_, th_};
    static constexpr Set sections = {tbody_, tfoot_, thead_};
    static constexpr Set table_parts = {caption_, col_, colgroup_, tbody_, td_, tfoot_, th_, thead_, tr_};
    static constexpr Set fosters = {table_, tbody_, template_, tfoot_, thead_, tr_}; // hold no text
    static constexpr Set table_context = {table_, template_, html_};
    static constexpr Set section_context = {tbody_, tfoot_, thead_, template_, html_};
    static constexpr Set row_context = {tr_, template_, html_};
    static constexpr Set html_body_br = {head_, body_, html_, br_};
    static constexpr Set head_content = {base_, basefont_, bgsound_, link_, meta_, noframes_, script_, style_, template_, title_};
    static constexpr Set implied = {dd_, dt_, li_, optgroup_, option_, p_, rb_, rp_, rt_, rtc_};
    static constexpr Set implied_thoroughly = {caption_, colgroup_, dd_, dt_, li_, optgroup_, option_, p_, rb_, rp_, rt_, rtc_,
                                               tbody_, td_, tfoot_, th_, thead_, tr_};
    static constexpr Set scope = {applet_, caption_, html_, marquee_, object_, select_, table_, td_, template_, th_};
    static constexpr Set none = {};
    static constexpr Set list = {ol_, ul_};
    static constexpr Set button_only = {button_};
    static constexpr Set blocks = {address_, article_, aside_, blockquote_, center_, details_, dialog_, dir_, div_, dl_, fieldset_,
                                   figcaption_, figure_, footer_, header_, hgroup_, main_, menu_, nav_, ol_, search_, section_,
                                   summary_, ul_};
    static constexpr Set formatting = {b_, big_, code_, em_, font_, i_, s_, small_, strike_, strong_, tt_, u_};
    static constexpr Set form_controls = {button_, fieldset_, img_, input_, object_, output_, select_, textarea_};
    static constexpr Set special = {
        address_, applet_, area_, article_, aside_, base_, basefont_, bgsound_, blockquote_, body_, br_, button_, caption_, center_,
        col_, colgroup_, dd_, details_, dir_, div_, dl_, dt_, embed_, fieldset_, figcaption_, figure_, footer_, form_, frame_,
        frameset_, h1_, h2_, h3_, h4_, h5_, h6_, head_, header_, hgroup_, hr_, html_, iframe_, img_, input_, keygen_, li_, link_,
        listing_, main_, marquee_, menu_, meta_, nav_, noembed_, noframes_, noscript_, object_, ol_, p_, param_, plaintext_, pre_,
        script_, search_, section_, select_, source_, style_, summary_, table_, tbody_, td_, template_, textarea_, tfoot_, th_,
        thead_, title_, tr_, track_, ul_, wbr_, xmp_};
    // These end foreign content
    static constexpr Set breaks_out = {
        b_, big_, blockquote_, body_, br_, center_, code_, dd_, div_, dl_, dt_, em_, embed_, h1_, h2_, h3_, h4_, h5_, h6_, head_,
        hr_, i_, img_, li_, listing_, menu_, meta_, nobr_, ol_, p_, pre_, ruby_, s_, small_, span_, strong_, strike_, sub_, sup_,
        table_, tt_, u_, ul_, var_};
};

namespace {

// Elements below this depth become siblings, so that no page makes a tree that later walks cannot follow
constexpr size_t kMaxDepth = 512;

size_t leading_space(std::string_view s) {
    return static_cast<size_t>(std::find_if_not(s.begin(), s.end(), is_ascii_space) - s.begin());
}

bool is_space(std::string_view s) { return leading_space(s) == s.size(); }

// Without NUL characters, or with U+FFFD in their place
std::string_view handle_nulls(std::string_view s, std::string_view instead, std::string& storage) {
    if (s.find('\0') == std::string_view::npos) return s;
    for (char c : s) {
        if (c) storage += c;
        else storage += instead;
    }
    return storage;
}

} // namespace

void merge_attributes(Node& into, const Node& from) {
    for (const auto& [name, value] : from.attrs)
        if (!into.has_attr_lower(name)) into.set_attr(name, value);
}

TreeBuilder::Tag TreeBuilder::tag_of(std::string_view name) {
    const auto it = std::lower_bound(Tags::names, Tags::names_end, name);
    return it != Tags::names_end && *it == name ? static_cast<Tag>(it - Tags::names + 1) : Tag::other;
}

bool TreeBuilder::holds_mathml_text(const Open& o) {
    if (o.ns != Node::Ns::MathMl) return false;
    const std::string_view t = o.node->tag;
    return t == "mi" || t == "mo" || t == "mn" || t == "ms" || t == "mtext";
}

bool TreeBuilder::holds_html(const Open& o) {
    const std::string_view t = o.node->tag;
    if (o.ns == Node::Ns::Svg) return t == "foreignobject" || t == "desc" || t == "title";
    if (o.ns != Node::Ns::MathMl || t != "annotation-xml") return false;
    const std::string_view encoding = o.node->attr_lower("encoding");
    return ascii_ieq(encoding, "text/html") || ascii_ieq(encoding, "application/xhtml+xml");
}

bool TreeBuilder::ends_scope(const Open& o) {
    if (o.ns == Node::Ns::Html) return o.is(Tags::scope);
    return holds_mathml_text(o) || (o.ns == Node::Ns::MathMl ? o.node->tag == "annotation-xml" : holds_html(o));
}

bool TreeBuilder::is_special(const Open& o) {
    return o.ns == Node::Ns::Html ? o.is(Tags::special) : ends_scope(o);
}

Node* TreeBuilder::content_of(Node* n) const {
    if (n->template_content) return n->template_content.get();
    for (const auto& [node, root] : shadow_templates) if (node.get() == n) return root;
    return n;
}

bool TreeBuilder::in_foreign_content() const {
    return !open.empty() && adjusted_current().ns != Node::Ns::Html;
}

void TreeBuilder::start_document() {
    open.clear();
    mode = Mode::Initial;
}

TreeBuilder::Text TreeBuilder::start_fragment(Node* container, const Node* around) {
    using enum Tag;
    fragment = true;
    const Node::Ns ns = around->type == NodeType::Element && around->tag.front() != '#' ? namespace_of(around) : Node::Ns::Html;
    context = {const_cast<Node*>(around), ns == Node::Ns::Html ? tag_of(around->tag) : other, ns};
    open.push_back({container, html_, Node::Ns::Html}); // stands for the root element of the algorithm
    if (context.is(template_)) template_modes.push_back(Mode::InTemplate);
    reset_mode();
    for (const Node* n = around; n && !form; n = n->parent)
        if (n->is_element() && n->tag == "form") form = const_cast<Node*>(n);
    switch (context.tag) {
    case title_: case textarea_: return Text::Rcdata;
    case style_: case xmp_: case iframe_: case noembed_: case noframes_: return Text::Rawtext;
    case script_: return Text::Script;
    case noscript_: return scripting ? Text::Rawtext : Text::Data;
    case plaintext_: return Text::Plaintext;
    default: return Text::Data;
    }
}

// ---- The stack of open elements

bool TreeBuilder::has_open(Tag tag) const {
    return std::any_of(open.begin(), open.end(), [&](const Open& o) { return o.is(tag); });
}

bool TreeBuilder::is_open(const Node* n) const {
    return std::any_of(open.rbegin(), open.rend(), [&](const Open& o) { return o.node == n; });
}

bool TreeBuilder::in_scope(const Set& tags, const Set& more) const {
    for (size_t i = open.size(); i-- > 0;) {
        if (open[i].is(tags)) return true;
        if (ends_scope(open[i]) || open[i].is(more)) return false;
    }
    return false;
}

bool TreeBuilder::in_scope(const Set& tags) const { return in_scope(tags, Tags::none); }

bool TreeBuilder::in_table_scope(const Set& tags) const {
    for (size_t i = open.size(); i-- > 0;) {
        if (open[i].is(tags)) return true;
        if (open[i].is(Tags::table_context)) return false;
    }
    return false;
}

void TreeBuilder::pop_until(const Set& tags) {
    while (open.size() > 1) {
        const bool last = current().is(tags);
        open.pop_back();
        if (last) return;
    }
}

void TreeBuilder::pop_to(const Set& tags) {
    while (open.size() > 1 && !current().is(tags)) open.pop_back();
}

void TreeBuilder::pop_implied(Tag except) {
    while (current().is(Tags::implied) && !current().is(except)) open.pop_back();
}

void TreeBuilder::pop_implied_thoroughly() {
    while (current().is(Tags::implied_thoroughly)) open.pop_back();
}

void TreeBuilder::close_p_in_scope() {
    using enum Tag;
    if (!in_scope({p_}, Tags::button_only)) return;
    pop_implied(p_);
    pop_until({p_});
}

void TreeBuilder::close_cell() {
    pop_implied(Tag::other);
    pop_until(Tags::cells);
    clear_formatting();
    mode = Mode::InRow;
}

void TreeBuilder::reset_mode() {
    using enum Tag;
    for (size_t i = open.size(); i-- > 0;) {
        const bool last = i == 0;
        switch (last && fragment ? context.tag : open[i].tag) {
        case td_: case th_: if (last) break; mode = Mode::InCell; return;
        case tr_: mode = Mode::InRow; return;
        case tbody_: case thead_: case tfoot_: mode = Mode::InTableBody; return;
        case caption_: mode = Mode::InCaption; return;
        case colgroup_: mode = Mode::InColumnGroup; return;
        case table_: mode = Mode::InTable; return;
        case template_: mode = template_modes.back(); return;
        case head_: if (last) break; mode = Mode::InHead; return;
        case body_: mode = Mode::InBody; return;
        case frameset_: mode = Mode::InFrameset; return;
        case html_: mode = head ? Mode::AfterHead : Mode::BeforeHead; return;
        default: break;
        }
    }
    mode = Mode::InBody;
}

// ---- The list of active formatting elements

void TreeBuilder::add_formatting(Node* n, Tag tag) {
    auto same = [&](const Formatting& f) {
        return f.tag == tag && f.node->attrs.size() == n->attrs.size() &&
               std::all_of(n->attrs.begin(), n->attrs.end(), [&](const auto& a) {
                   const std::string* v = f.node->find_attr_lower(a.first);
                   return v && *v == a.second;
               });
    };
    size_t count = 0, earliest = 0;
    for (size_t i = formatting.size(); i-- > 0 && formatting[i].node;)
        if (same(formatting[i])) ++count, earliest = i;
    if (count >= 3) formatting.erase(formatting.begin() + static_cast<ptrdiff_t>(earliest));
    formatting.push_back({n, tag});
}

void TreeBuilder::reopen_formatting() {
    size_t i = formatting.size();
    while (i > 0 && formatting[i - 1].node && !is_open(formatting[i - 1].node)) --i;
    for (; i < formatting.size(); ++i) formatting[i].node = insert(clone_of(*formatting[i].node), formatting[i].tag);
}

void TreeBuilder::clear_formatting() {
    while (!formatting.empty()) {
        const bool marker = !formatting.back().node;
        formatting.pop_back();
        if (marker) return;
    }
}

bool TreeBuilder::adopt(Tag tag) {
    if (current().is(tag) && std::none_of(formatting.begin(), formatting.end(), [&](const Formatting& f) { return f.node == current().node; })) {
        open.pop_back();
        return true;
    }
    auto open_index = [&](const Node* n) {
        size_t i = open.size();
        while (i > 0 && open[i - 1].node != n) --i;
        return i; // one more than the index, 0 if it is not open
    };
    auto erase = [](auto& list, size_t i) { list.erase(list.begin() + static_cast<ptrdiff_t>(i)); };
    for (int outer = 0; outer < 8; ++outer) {
        size_t f = formatting.size();
        while (f > 0 && formatting[f - 1].node && formatting[f - 1].tag != tag) --f;
        if (f == 0 || !formatting[f - 1].node) return false;
        Node* const subject = formatting[--f].node;
        const size_t at = open_index(subject);
        if (!at) return erase(formatting, f), true;
        for (size_t i = open.size(); i-- > at;) if (ends_scope(open[i])) return true;
        size_t block = at;
        while (block < open.size() && !is_special(open[block])) ++block;
        if (block == open.size()) {
            open.resize(at - 1);
            erase(formatting, f);
            return true;
        }
        Node* const furthest = open[block].node;
        const Open ancestor = open[at - 2];
        size_t bookmark = f;
        if (!furthest->parent) return true;
        added.moved = true;
        std::unique_ptr<Node> last = furthest->parent->remove_child(furthest);
        int inner = 0;
        for (size_t i = block; --i >= at;) {
            size_t k = 0;
            while (k < formatting.size() && formatting[k].node != open[i].node) ++k;
            if (++inner > 3 && k < formatting.size()) {
                erase(formatting, k);
                if (k < bookmark) --bookmark;
                k = formatting.size();
            }
            if (k == formatting.size()) {
                erase(open, i);
                continue;
            }
            auto copy = clone_of(*open[i].node);
            formatting[k].node = open[i].node = copy.get();
            if (last.get() == furthest) bookmark = k + 1;
            copy->append_child(std::move(last));
            last = std::move(copy);
        }
        insert_at(place(ancestor), std::move(last));
        auto copy = clone_of(*subject);
        Node* const added = copy.get();
        added->insert_children_before(0, furthest->take_children());
        furthest->append_child(std::move(copy));
        size_t old = 0;
        while (formatting[old].node != subject) ++old;
        erase(formatting, old);
        if (old < bookmark) --bookmark;
        formatting.insert(formatting.begin() + static_cast<ptrdiff_t>(bookmark), {added, tag});
        erase(open, at - 1);
        open.insert(open.begin() + static_cast<ptrdiff_t>(open_index(furthest)), {added, tag, Node::Ns::Html});
    }
    return true;
}

// ---- Inserting nodes

TreeBuilder::Place TreeBuilder::place(const Open& target) const {
    using enum Tag;
    if (foster && target.is({table_, tbody_, tfoot_, thead_, tr_})) {
        size_t i = open.size();
        while (i-- > 0) if (open[i].is({table_, template_})) break;
        if (i == static_cast<size_t>(-1)) return {open[0].node, nullptr};
        if (open[i].is(template_)) return {content_of(open[i].node), nullptr};
        if (Node* parent = open[i].node->parent) return {parent, open[i].node};
        return {content_of(open[i ? i - 1 : 0].node), nullptr};
    }
    return {content_of(target.node), nullptr};
}

Node* TreeBuilder::insert_at(const Place& p, std::unique_ptr<Node> n) {
    return note(p.before ? p.parent->insert_child_before(std::move(n), p.parent->children.index_of(p.before)) : p.parent->append_child(std::move(n)));
}

// 13.2.6.1: the ones that have a namespace
static void adjust_foreign_attributes(Node& n) {
    static constexpr std::string_view kXlink = " actuate arcrole href role show title type ";
    for (const auto& [name, value] : n.attrs) {
        const std::string_view key = name;
        if (key[0] != 'x') continue;
        if (key == "xmlns" || key == "xmlns:xlink") n.set_attr_name(key, kXmlnsNs);
        else if (key == "xml:lang" || key == "xml:space") n.set_attr_name(key, kXmlNs);
        else if (key.starts_with("xlink:") && kXlink.find(" " + name.substr(6) + " ") != std::string_view::npos) n.set_attr_name(key, kXlinkNs);
    }
}

Node* TreeBuilder::insert(std::unique_ptr<Node> element, Tag tag, Node::Ns ns) {
    element->ns = ns;
    element->script_started = fragment;
    element->force_async = false;
    element->parser_inserted = !fragment;
    if (ns != Node::Ns::Html) adjust_foreign_attributes(*element);
    if (tag == Tag::template_) {
        element->template_content = doc.create_element("#document-fragment");
        element->template_content->template_host = element.get();
    }
    Place p = open.empty() ? Place{doc.root.get(), nullptr} : place(current());
    if (!p.before && open.size() > kMaxDepth) p.parent = content_of(open[kMaxDepth - 1].node);
    Node* n = insert_at(p, std::move(element));
    if (tag == Tag::option_) {
        note_option();
        option = NodeRef(n);
    }
    open.push_back({n, tag, ns});
    if (tag == Tag::other && n->tag == "selectedcontent") {
        const auto select = std::find_if(open.rbegin(), open.rend(), [](const Open& o) { return o.tag == Tag::select_; });
        const Node* const chosen = select == open.rend() ? nullptr : select->node->selected_option();
        if (chosen && !is_open(chosen))
            for (Node* place : select->node->selected_contents())
                if (place == n) show_option(*chosen, *n);
    }
    if (noting && tag == Tag::other && ns == Node::Ns::Html && n->connected && doc.defined_custom_elements.contains(n->tag)) met_custom = true;
    if (form && ns == Node::Ns::Html && Tags::form_controls.has(tag)) note_form(n);
    return n;
}

Node* TreeBuilder::insert_implied(Tag tag) {
    return insert(doc.create_element(Tags::names[static_cast<size_t>(tag) - 1]), tag);
}

void TreeBuilder::insert_foreign(Start& t, Node::Ns ns) {
    insert(std::move(t.element), Tag::other, ns);
    if (t.self_closing) open.pop_back();
}

std::unique_ptr<Node> TreeBuilder::clone_of(const Node& n) {
    auto copy = doc.create_element(n.tag);
    copy->attrs = n.attrs;
    copy->ns = Node::Ns::Html;
    return copy;
}

void TreeBuilder::insert_chars(std::string_view chars) {
    if (chars.empty()) return;
    const Place p = place(current());
    Node* before = p.before ? p.before->prev_sibling : p.parent->children.empty() ? nullptr : p.parent->children.back().get();
    if (before && before->is_text()) {
        before->text += chars;
        before->note_children_changed();
        if (noting && (added.longer.empty() || added.longer.back() != before->id)) added.longer.push_back(before->id);
    } else insert_at(p, doc.create_text(chars));
}

// 4.10.18.3: a control belongs to the open form also where it is not inside of it
void TreeBuilder::note_form(Node* control) {
    if (control->has_attr_lower("form") || has_open(Tag::template_)) return;
    for (const Node* n = control->parent; n; n = n->parent) if (n == form) return;
    associate_form(*control, *form);
}

// 4.10.10 "maybe clone an option into selectedcontent"
void TreeBuilder::note_option() {
    const Node* const n = option.get();
    if (n && is_open(n)) return;
    option = NodeRef();
    if (!n || !doc.has_selected_content) return;
    Node* select = n->parent;
    while (select && !(select->is_element() && select->tag == "select")) select = select->parent;
    if (!select || !n->option_selected()) return;
    for (Node* place : select->selected_contents()) show_option(*n, *place);
}

void TreeBuilder::show_option(const Node& chosen, Node& place) {
    while (!place.children.empty()) stand_ins.push_back(place.remove_child(place.children.back().get()));
    for (const auto& ch : chosen.children) note(place.append_child(doc.clone(*ch, true)));
}

void TreeBuilder::open_head() {
    head = insert_implied(Tag::head_);
    mode = Mode::InHead;
}

void TreeBuilder::open_body() {
    insert_implied(Tag::body_);
    mode = Mode::InBody;
}

// ---- Tokens

void TreeBuilder::doctype(std::string_view name, std::string_view pub, std::string_view sys, bool quirks) {
    flush_table_text();
    skip_newline = false;
    if (mode != Mode::Initial || fragment) return;
    note(doc.root->append_child(doc.create_doctype(name, pub, sys)));
    doc.quirks = quirks && !doc.is_srcdoc;
    mode = Mode::BeforeHtml;
}

void TreeBuilder::comment(std::string_view data) {
    flush_table_text();
    skip_newline = false;
    switch (mode) {
    case Mode::Initial: case Mode::BeforeHtml: case Mode::AfterAfterBody: case Mode::AfterAfterFrameset:
        if (!fragment) note(doc.root->append_child(doc.create_comment(data)));
        return;
    case Mode::AfterBody:
        note(open[0].node->append_child(doc.create_comment(data)));
        return;
    default:
        insert_at(place(current()), doc.create_comment(data));
    }
}

void TreeBuilder::raw_text(std::string_view content) {
    using enum Tag;
    std::string storage;
    if (current().is({textarea_, listing_, pre_}) && content.starts_with("\n")) content.remove_prefix(1);
    content = handle_nulls(content, "\xEF\xBF\xBD", storage);
    if (!content.empty()) note(current().node->append_child(doc.create_text(content)));
    if (open.size() > 1) open.pop_back();
}

void TreeBuilder::body_text(std::string_view chars) {
    std::string storage;
    chars = handle_nulls(chars, {}, storage);
    if (chars.empty()) return;
    reopen_formatting();
    insert_chars(chars);
    if (!is_space(chars)) frameset_ok = false;
}

void TreeBuilder::flush_table_text() {
    if (!has_table_text) return;
    has_table_text = false;
    const std::string chars = std::exchange(table_text, {});
    if (is_space(chars)) return insert_chars(chars);
    foster = true;
    body_text(chars);
    foster = false;
}

void TreeBuilder::text(std::string_view chars) {
    if (skip_newline && chars.starts_with("\n")) chars.remove_prefix(1);
    skip_newline = false;
    std::string storage;
    while (!chars.empty()) {
        if (!open.empty()) {
            const Open cur = adjusted_current();
            if (cur.ns != Node::Ns::Html && !holds_mathml_text(cur) && !holds_html(cur)) {
                if (!is_space(handle_nulls(chars, {}, storage))) frameset_ok = false;
                storage.clear();
                return insert_chars(handle_nulls(chars, "\xEF\xBF\xBD", storage));
            }
        }
        const size_t spaces = leading_space(chars);
        // White space at the start belongs to the mode, the rest to the one that follows
        auto take_space = [&] {
            insert_chars(chars.substr(0, spaces));
            chars.remove_prefix(spaces);
            return !chars.empty();
        };
        switch (mode) {
        case Mode::Initial:
        case Mode::BeforeHtml:
        case Mode::BeforeHead:
            chars.remove_prefix(spaces);
            if (chars.empty()) return;
            if (mode == Mode::BeforeHead) open_head();
            else if (mode == Mode::BeforeHtml) insert_implied(Tag::html_), mode = Mode::BeforeHead;
            else mode = Mode::BeforeHtml;
            break;
        case Mode::InHeadNoscript:
            if (!take_space()) return;
            open.pop_back();
            mode = Mode::InHead;
            break;
        case Mode::InHead:
            if (!take_space()) return;
            open.pop_back();
            mode = Mode::AfterHead;
            break;
        case Mode::AfterHead:
            if (!take_space()) return;
            open_body();
            break;
        case Mode::InTable:
        case Mode::InTableBody:
        case Mode::InRow:
            if (current().is(Tags::fosters)) {
                table_text += handle_nulls(chars, {}, storage);
                has_table_text = true;
                return;
            }
            foster = true;
            body_text(chars);
            foster = false;
            return;
        case Mode::InColumnGroup:
            if (!take_space() || !current().is(Tag::colgroup_)) return;
            open.pop_back();
            mode = Mode::InTable;
            break;
        case Mode::AfterBody:
        case Mode::AfterAfterBody:
            if (spaces) body_text(chars.substr(0, spaces));
            chars.remove_prefix(spaces);
            if (!chars.empty()) mode = Mode::InBody;
            break;
        case Mode::InFrameset:
        case Mode::AfterFrameset:
        case Mode::AfterAfterFrameset:
            for (char c : chars) if (is_ascii_space(c)) storage += c;
            return insert_chars(storage);
        default:
            return body_text(chars);
        }
    }
}

TreeBuilder::Text TreeBuilder::start_tag(std::unique_ptr<Node> element, bool self_closing) {
    flush_table_text();
    skip_newline = false;
    Start t{std::move(element), Tag::other, self_closing};
    t.tag = tag_of(t.element->tag);
    if (!open.empty()) {
        const Open cur = adjusted_current();
        const bool foreign = cur.ns != Node::Ns::Html && !holds_html(cur) &&
                             !(holds_mathml_text(cur) && t.tag != Tag::mglyph_ && t.tag != Tag::malignmark_) &&
                             !(cur.ns == Node::Ns::MathMl && cur.node->tag == "annotation-xml" && t.tag == Tag::svg_);
        if (foreign && !start_foreign(t)) return t.text;
    }
    while (start_in_mode(t)) {}
    if (option) note_option();
    return t.text;
}

bool TreeBuilder::start_foreign(Start& t) {
    const Node& e = *t.element;
    if (t.tag == Tag::font_ ? !e.has_attr_lower("color") && !e.has_attr_lower("face") && !e.has_attr_lower("size") : !Tags::breaks_out.has(t.tag)) {
        insert_foreign(t, adjusted_current().ns);
        return false;
    }
    while (open.size() > 1 && current().ns != Node::Ns::Html && !holds_mathml_text(current()) && !holds_html(current())) open.pop_back();
    return true;
}

bool TreeBuilder::start_in_mode(Start& t) {
    using enum Tag;
    switch (mode) {
    case Mode::Initial:
        mode = Mode::BeforeHtml;
        return true;
    case Mode::BeforeHtml:
        mode = Mode::BeforeHead;
        if (t.tag != html_) return insert_implied(html_), true;
        insert(t);
        return false;
    case Mode::BeforeHead:
        if (t.tag == html_) return start_in_body(t);
        if (t.tag != head_) return open_head(), true;
        head = insert(t);
        mode = Mode::InHead;
        return false;
    case Mode::InHead:
        return start_in_head(t);
    case Mode::InHeadNoscript:
        if (t.tag == html_) return start_in_body(t);
        if (Set{basefont_, bgsound_, link_, meta_, noframes_, style_}.has(t.tag)) return start_in_head(t);
        if (t.tag == head_ || t.tag == noscript_) return false;
        open.pop_back();
        mode = Mode::InHead;
        return true;
    case Mode::AfterHead:
        if (t.tag == html_) return start_in_body(t);
        if (t.tag == head_) return false;
        if (t.tag == body_ || t.tag == frameset_) {
            if (t.tag == body_) frameset_ok = false;
            mode = t.tag == body_ ? Mode::InBody : Mode::InFrameset;
            insert(t);
            return false;
        }
        if (Tags::head_content.has(t.tag)) {
            const size_t at = open.size();
            open.push_back({head, head_, Node::Ns::Html});
            start_in_head(t);
            open.erase(open.begin() + static_cast<ptrdiff_t>(at));
            return false;
        }
        open_body();
        return true;
    case Mode::InBody:
        return start_in_body(t);
    case Mode::InTable:
        return start_in_table(t);
    case Mode::InCaption:
        if (!Tags::table_parts.has(t.tag)) return start_in_body(t);
        if (!in_table_scope({caption_})) return false;
        pop_implied(other);
        pop_until({caption_});
        clear_formatting();
        mode = Mode::InTable;
        return true;
    case Mode::InColumnGroup:
        if (t.tag == html_) return start_in_body(t);
        if (t.tag == col_) return insert_void(t), false;
        if (t.tag == template_) return start_in_head(t);
        if (!current().is(colgroup_)) return false;
        open.pop_back();
        mode = Mode::InTable;
        return true;
    case Mode::InTableBody:
        if (t.tag == tr_ || Tags::cells.has(t.tag)) {
            pop_to(Tags::section_context);
            mode = Mode::InRow;
            if (t.tag != tr_) return insert_implied(tr_), true;
            insert(t);
            return false;
        }
        if (!Set{caption_, col_, colgroup_, tbody_, tfoot_, thead_}.has(t.tag)) return start_in_table(t);
        if (!in_table_scope(Tags::sections)) return false;
        pop_to(Tags::section_context);
        open.pop_back();
        mode = Mode::InTable;
        return true;
    case Mode::InRow:
        if (Tags::cells.has(t.tag)) {
            pop_to(Tags::row_context);
            insert(t);
            formatting.push_back({nullptr, other});
            mode = Mode::InCell;
            return false;
        }
        if (!Tags::table_parts.has(t.tag)) return start_in_table(t);
        if (!in_table_scope({tr_})) return false;
        pop_to(Tags::row_context);
        open.pop_back();
        mode = Mode::InTableBody;
        return true;
    case Mode::InCell:
        if (!Tags::table_parts.has(t.tag)) return start_in_body(t);
        if (!in_table_scope(Tags::cells)) return false;
        close_cell();
        return true;
    case Mode::InTemplate:
        if (Tags::head_content.has(t.tag)) return start_in_head(t);
        mode = Set{caption_, colgroup_, tbody_, tfoot_, thead_}.has(t.tag) ? Mode::InTable : t.tag == col_ ? Mode::InColumnGroup :
               t.tag == tr_ ? Mode::InTableBody : Tags::cells.has(t.tag) ? Mode::InRow : Mode::InBody;
        template_modes.back() = mode;
        return true;
    case Mode::AfterBody:
    case Mode::AfterAfterBody:
        if (t.tag == html_) return start_in_body(t);
        mode = Mode::InBody;
        return true;
    case Mode::InFrameset:
        if (t.tag == html_) return start_in_body(t);
        if (t.tag == frameset_) insert(t);
        else if (t.tag == frame_) insert_void(t);
        else if (t.tag == noframes_) return start_in_head(t);
        return false;
    case Mode::AfterFrameset:
    case Mode::AfterAfterFrameset:
        if (t.tag == html_) return start_in_body(t);
        if (t.tag == noframes_) return start_in_head(t);
        return false;
    }
    return false;
}

bool TreeBuilder::start_in_head(Start& t) {
    using enum Tag;
    switch (t.tag) {
    case html_:
        return start_in_body(t);
    case base_: case basefont_: case bgsound_: case link_: case meta_:
        insert_void(t);
        return false;
    case title_:
        t.text = Text::Rcdata;
        insert(t);
        return false;
    case noframes_: case style_:
        t.text = Text::Rawtext;
        insert(t);
        return false;
    case script_:
        t.text = Text::Script;
        insert(t);
        return false;
    case noscript_:
        if (scripting) t.text = Text::Rawtext;
        else mode = Mode::InHeadNoscript;
        insert(t);
        return false;
    case template_:
        if (!declare_shadow(t)) insert(t);
        formatting.push_back({nullptr, other});
        frameset_ok = false;
        mode = Mode::InTemplate;
        template_modes.push_back(mode);
        return false;
    case head_:
        return false;
    default:
        open.pop_back();
        mode = Mode::AfterHead;
        return true;
    }
}

bool TreeBuilder::start_in_table(Start& t) {
    using enum Tag;
    switch (t.tag) {
    case caption_:
        pop_to(Tags::table_context);
        formatting.push_back({nullptr, other});
        insert(t);
        mode = Mode::InCaption;
        return false;
    case colgroup_:
        pop_to(Tags::table_context);
        insert(t);
        mode = Mode::InColumnGroup;
        return false;
    case col_:
        pop_to(Tags::table_context);
        insert_implied(colgroup_);
        mode = Mode::InColumnGroup;
        return true;
    case tbody_: case tfoot_: case thead_:
        pop_to(Tags::table_context);
        insert(t);
        mode = Mode::InTableBody;
        return false;
    case td_: case th_: case tr_:
        pop_to(Tags::table_context);
        insert_implied(tbody_);
        mode = Mode::InTableBody;
        return true;
    case table_:
        if (!in_table_scope({table_})) return false;
        pop_until({table_});
        reset_mode();
        return true;
    case style_: case script_: case template_:
        return start_in_head(t);
    case input_:
        if (!ascii_ieq(t.element->attr_lower("type"), "hidden")) break;
        insert_void(t);
        return false;
    case form_:
        if (form || has_open(template_)) return false;
        form = insert(t);
        open.pop_back();
        return false;
    default:
        break;
    }
    foster = true;
    const bool again = start_in_body(t);
    foster = false;
    return again;
}

bool TreeBuilder::start_in_body(Start& t) {
    using enum Tag;
    switch (t.tag) {
    case html_:
        if (!fragment && !has_open(template_)) merge_attributes(*open[0].node, *t.element);
        return false;
    case base_: case basefont_: case bgsound_: case link_: case meta_: case noframes_: case script_: case style_: case template_: case title_:
        return start_in_head(t);
    case body_:
        if (open.size() < 2 || !open[1].is(body_) || has_open(template_)) return false;
        frameset_ok = false;
        merge_attributes(*open[1].node, *t.element);
        return false;
    case frameset_: {
        if (open.size() < 2 || !open[1].is(body_) || !frameset_ok) return false;
        Node* body = open[1].node;
        open.resize(1);
        formatting.clear();
        form = nullptr;
        added.moved = true;
        if (body->parent) body->parent->remove_child(body);
        insert(t);
        mode = Mode::InFrameset;
        return false;
    }
    case address_: case article_: case aside_: case blockquote_: case center_: case details_: case dialog_: case dir_: case div_: case dl_:
    case fieldset_: case figcaption_: case figure_: case footer_: case header_: case hgroup_: case main_: case menu_: case nav_: case ol_:
    case p_: case search_: case section_: case summary_: case ul_:
        close_p_in_scope();
        insert(t);
        return false;
    case h1_: case h2_: case h3_: case h4_: case h5_: case h6_:
        close_p_in_scope();
        if (current().is(Tags::headings)) open.pop_back();
        insert(t);
        return false;
    case pre_: case listing_:
        close_p_in_scope();
        insert(t);
        skip_newline = true;
        frameset_ok = false;
        return false;
    case form_:
        if (form && !has_open(template_)) return false;
        close_p_in_scope();
        insert(t);
        if (!has_open(template_)) form = current().node;
        return false;
    case li_: case dd_: case dt_: {
        frameset_ok = false;
        const Set ended = t.tag == li_ ? Set{li_} : Set{dd_, dt_};
        for (size_t i = open.size(); i-- > 0;) {
            if (open[i].is(ended)) {
                const Tag same = open[i].tag;
                pop_implied(same);
                pop_until({same});
                break;
            }
            if (is_special(open[i]) && !open[i].is({address_, div_, p_})) break;
        }
        close_p_in_scope();
        insert(t);
        return false;
    }
    case plaintext_:
        close_p_in_scope();
        insert(t);
        t.text = Text::Plaintext;
        return false;
    case button_:
        if (in_scope({button_})) {
            pop_implied(other);
            pop_until({button_});
        }
        reopen_formatting();
        insert(t);
        frameset_ok = false;
        return false;
    case a_:
        for (size_t i = formatting.size(); i-- > 0 && formatting[i].node;) {
            if (formatting[i].tag != a_) continue;
            const Node* old = formatting[i].node;
            adopt(a_);
            std::erase_if(formatting, [&](const Formatting& f) { return f.node == old; });
            std::erase_if(open, [&](const Open& o) { return o.node == old; });
            break;
        }
        reopen_formatting();
        add_formatting(insert(t), a_);
        return false;
    case b_: case big_: case code_: case em_: case font_: case i_: case s_: case small_: case strike_: case strong_: case tt_: case u_:
        reopen_formatting();
        add_formatting(insert(t), t.tag);
        return false;
    case nobr_:
        reopen_formatting();
        if (in_scope({nobr_})) {
            adopt(nobr_);
            reopen_formatting();
        }
        add_formatting(insert(t), nobr_);
        return false;
    case applet_: case marquee_: case object_:
        reopen_formatting();
        insert(t);
        formatting.push_back({nullptr, other});
        frameset_ok = false;
        return false;
    case table_:
        if (!doc.quirks) close_p_in_scope();
        insert(t);
        frameset_ok = false;
        mode = Mode::InTable;
        return false;
    case image_:
        t.element->tag = "img";
        t.tag = img_;
        [[fallthrough]];
    case area_: case br_: case embed_: case img_: case keygen_: case wbr_:
        reopen_formatting();
        insert_void(t);
        frameset_ok = false;
        return false;
    case input_: {
        if (context.is(select_)) return false;
        if (in_scope({select_})) pop_until({select_});
        const bool hidden = ascii_ieq(t.element->attr_lower("type"), "hidden");
        reopen_formatting();
        insert_void(t);
        if (!hidden) frameset_ok = false;
        return false;
    }
    case param_: case source_: case track_:
        insert_void(t);
        return false;
    case hr_:
        close_p_in_scope();
        if (in_scope({select_})) pop_implied(other);
        insert_void(t);
        frameset_ok = false;
        return false;
    case textarea_:
        insert(t);
        t.text = Text::Rcdata;
        frameset_ok = false;
        return false;
    case xmp_:
        close_p_in_scope();
        reopen_formatting();
        [[fallthrough]];
    case iframe_:
        frameset_ok = false;
        [[fallthrough]];
    case noembed_:
        insert(t);
        t.text = Text::Rawtext;
        return false;
    case noscript_:
        if (!scripting) break;
        insert(t);
        t.text = Text::Rawtext;
        return false;
    case select_:
        if (context.is(select_)) return false;
        if (in_scope({select_})) return pop_until({select_}), false;
        reopen_formatting();
        insert(t);
        frameset_ok = false;
        return false;
    case option_: case optgroup_:
        if (in_scope({select_})) pop_implied(t.tag == option_ ? optgroup_ : other);
        else if (current().is(option_)) open.pop_back();
        reopen_formatting();
        insert(t);
        return false;
    case rb_: case rtc_:
        if (in_scope({ruby_})) pop_implied(other);
        insert(t);
        return false;
    case rp_: case rt_:
        if (in_scope({ruby_})) pop_implied(rtc_);
        insert(t);
        return false;
    case math_: case svg_:
        reopen_formatting();
        insert_foreign(t, t.tag == svg_ ? Node::Ns::Svg : Node::Ns::MathMl);
        return false;
    case caption_: case col_: case colgroup_: case frame_: case head_: case tbody_: case td_: case tfoot_: case th_: case thead_: case tr_:
        return false;
    default:
        break;
    }
    reopen_formatting();
    insert(t);
    return false;
}

void TreeBuilder::end_tag(std::string_view name) {
    flush_table_text();
    skip_newline = false;
    const Tag tag = tag_of(name);
    if (!open.empty() && adjusted_current().ns != Node::Ns::Html && !end_foreign(tag, name)) return;
    while (end_in_mode(tag, name)) {}
    if (option) note_option();
}

bool TreeBuilder::end_foreign(Tag tag, std::string_view name) {
    if (tag == Tag::br_ || tag == Tag::p_) {
        while (open.size() > 1 && current().ns != Node::Ns::Html && !holds_mathml_text(current()) && !holds_html(current())) open.pop_back();
        return true;
    }
    for (size_t i = open.size(); i-- > 1;) {
        if (open[i].ns == Node::Ns::Html) return true;
        if (open[i].node->tag == name) return open.resize(i), false;
    }
    return false;
}

bool TreeBuilder::end_in_mode(Tag tag, std::string_view name) {
    using enum Tag;
    switch (mode) {
    case Mode::Initial:
        mode = Mode::BeforeHtml;
        return true;
    case Mode::BeforeHtml:
        if (!Tags::html_body_br.has(tag)) return false;
        insert_implied(html_);
        mode = Mode::BeforeHead;
        return true;
    case Mode::BeforeHead:
        if (!Tags::html_body_br.has(tag)) return false;
        open_head();
        return true;
    case Mode::InHead:
        if (tag == template_) return end_template(), false;
        if (!Tags::html_body_br.has(tag)) return false;
        open.pop_back();
        mode = Mode::AfterHead;
        return tag != head_;
    case Mode::InHeadNoscript:
        if (tag != noscript_ && tag != br_) return false;
        open.pop_back();
        mode = Mode::InHead;
        return tag == br_;
    case Mode::AfterHead:
        if (tag == template_) return end_template(), false;
        if (!Set{body_, html_, br_}.has(tag)) return false;
        open_body();
        return true;
    case Mode::InBody:
        return end_in_body(tag, name);
    case Mode::InTable:
        return end_in_table(tag, name);
    case Mode::InCaption:
        if (tag == caption_ || tag == table_) {
            if (!in_table_scope({caption_})) return false;
            pop_implied(other);
            pop_until({caption_});
            clear_formatting();
            mode = Mode::InTable;
            return tag == table_;
        }
        if (tag == body_ || tag == html_ || Tags::table_parts.has(tag)) return false;
        return end_in_body(tag, name);
    case Mode::InColumnGroup:
        if (tag == template_) return end_template(), false;
        if (tag == col_ || !current().is(colgroup_)) return false;
        open.pop_back();
        mode = Mode::InTable;
        return tag != colgroup_;
    case Mode::InTableBody:
        if (Tags::sections.has(tag) || tag == table_) {
            if (!in_table_scope(tag == table_ ? Tags::sections : Set{tag})) return false;
            pop_to(Tags::section_context);
            open.pop_back();
            mode = Mode::InTable;
            return tag == table_;
        }
        if (tag == body_ || tag == html_ || Tags::table_parts.has(tag)) return false;
        return end_in_table(tag, name);
    case Mode::InRow:
        if (tag == tr_ || tag == table_ || Tags::sections.has(tag)) {
            if (Tags::sections.has(tag) && !in_table_scope({tag})) return false;
            if (!in_table_scope({tr_})) return false;
            pop_to(Tags::row_context);
            open.pop_back();
            mode = Mode::InTableBody;
            return tag != tr_;
        }
        if (tag == body_ || tag == html_ || Tags::table_parts.has(tag)) return false;
        return end_in_table(tag, name);
    case Mode::InCell:
        if (Tags::cells.has(tag)) {
            if (!in_table_scope({tag})) return false;
            pop_implied(other);
            pop_until({tag});
            clear_formatting();
            mode = Mode::InRow;
            return false;
        }
        if (tag == table_ || tag == tr_ || Tags::sections.has(tag)) {
            if (!in_table_scope({tag})) return false;
            close_cell();
            return true;
        }
        if (tag == body_ || tag == html_ || Tags::table_parts.has(tag)) return false;
        return end_in_body(tag, name);
    case Mode::InTemplate:
        if (tag == template_) end_template();
        return false;
    case Mode::AfterBody:
        if (tag == html_) {
            if (!fragment) mode = Mode::AfterAfterBody;
            return false;
        }
        [[fallthrough]];
    case Mode::AfterAfterBody:
        mode = Mode::InBody;
        return true;
    case Mode::InFrameset:
        if (tag != frameset_ || open.size() < 2) return false;
        open.pop_back();
        if (!fragment && !current().is(frameset_)) mode = Mode::AfterFrameset;
        return false;
    case Mode::AfterFrameset:
        if (tag == html_) mode = Mode::AfterAfterFrameset;
        return false;
    case Mode::AfterAfterFrameset:
        return false;
    }
    return false;
}

bool TreeBuilder::end_in_table(Tag tag, std::string_view name) {
    using enum Tag;
    if (tag == table_) {
        if (!in_table_scope({table_})) return false;
        pop_until({table_});
        reset_mode();
        return false;
    }
    if (tag == body_ || tag == html_ || Tags::table_parts.has(tag)) return false;
    foster = true;
    const bool again = end_in_body(tag, name);
    foster = false;
    return again;
}

bool TreeBuilder::end_in_body(Tag tag, std::string_view name) {
    using enum Tag;
    switch (tag) {
    case template_:
        end_template();
        return false;
    case body_: case html_:
        if (!in_scope({body_})) return false;
        mode = Mode::AfterBody;
        return tag == html_;
    case address_: case article_: case aside_: case blockquote_: case button_: case center_: case details_: case dialog_: case dir_:
    case div_: case dl_: case fieldset_: case figcaption_: case figure_: case footer_: case header_: case hgroup_: case listing_: case main_:
    case menu_: case nav_: case ol_: case pre_: case search_: case section_: case select_: case summary_: case ul_:
        if (!in_scope({tag})) return false;
        pop_implied(other);
        pop_until({tag});
        return false;
    case form_:
        if (has_open(template_)) {
            if (!in_scope({form_})) return false;
            pop_implied(other);
            pop_until({form_});
            return false;
        } else {
            const Node* ended = std::exchange(form, nullptr);
            size_t i = open.size();
            while (i > 0 && open[i - 1].node != ended) {
                if (ends_scope(open[i - 1])) return false;
                --i;
            }
            if (!ended || i < 2) return false;
            pop_implied(other);
            std::erase_if(open, [&](const Open& o) { return o.node == ended; });
            return false;
        }
    case p_:
        if (!in_scope({p_}, Tags::button_only)) insert_implied(p_);
        close_p_in_scope();
        return false;
    case li_:
        if (!in_scope({li_}, Tags::list)) return false;
        pop_implied(li_);
        pop_until({li_});
        return false;
    case dd_: case dt_:
        if (!in_scope({tag})) return false;
        pop_implied(tag);
        pop_until({tag});
        return false;
    case h1_: case h2_: case h3_: case h4_: case h5_: case h6_:
        if (!in_scope(Tags::headings)) return false;
        pop_implied(other);
        pop_until(Tags::headings);
        return false;
    case a_: case b_: case big_: case code_: case em_: case font_: case i_: case nobr_: case s_: case small_: case strike_: case strong_:
    case tt_: case u_:
        if (!adopt(tag)) other_end_tag(name);
        return false;
    case applet_: case marquee_: case object_:
        if (!in_scope({tag})) return false;
        pop_implied(other);
        pop_until({tag});
        clear_formatting();
        return false;
    case br_:
        reopen_formatting();
        insert_implied(br_);
        open.pop_back();
        frameset_ok = false;
        return false;
    default:
        other_end_tag(name);
        return false;
    }
}

void TreeBuilder::other_end_tag(std::string_view name) {
    for (size_t i = open.size(); i-- > 1;) {
        if (open[i].ns == Node::Ns::Html && open[i].node->tag == name) {
            open.resize(i); // with all that the algorithm closes before it
            return;
        }
        if (is_special(open[i])) return;
    }
}

// DOM 4.9 "attach a shadow root": what can have one
static bool can_host_shadow(std::string_view tag) {
    for (const std::string_view name : {"article", "aside", "blockquote", "body", "div", "footer", "h1", "h2", "h3", "h4", "h5", "h6", "header", "main", "nav", "p", "section", "span"})
        if (tag == name) return true;
    if (tag.empty() || tag[0] < 'a' || tag[0] > 'z' || tag.find('-') == std::string_view::npos) return false;
    for (const std::string_view name : {"annotation-xml", "color-profile", "font-face", "font-face-src", "font-face-uri", "font-face-format", "font-face-name", "missing-glyph"})
        if (tag == name) return false;
    return true;
}

// <template shadowrootmode> is no element of the page, its content becomes the shadow tree
bool TreeBuilder::declare_shadow(Start& t) {
    const std::string_view mode = t.element->attr("shadowrootmode");
    if (fragment || open.size() < 2 || open.size() > kMaxDepth || (!ascii_ieq(mode, "open") && !ascii_ieq(mode, "closed"))) return false;
    Node* const host = current().node;
    if (current().ns != Node::Ns::Html || host->shadow_root || !can_host_shadow(host->tag)) return false;
    host->shadow_root = doc.create_element("#document-fragment");
    Node* const root = host->shadow_root.get();
    root->shadow_host = host;
    root->set_connected_recursive(host->connected);
    root->shadow_declared = true;
    root->shadow_closed = ascii_ieq(mode, "closed");
    root->shadow_delegates_focus = t.element->has_attr("shadowrootdelegatesfocus");
    open.push_back({t.element.get(), t.tag, Node::Ns::Html});
    shadow_templates.emplace_back(std::move(t.element), root);
    return true;
}

void TreeBuilder::end_template() {
    if (!has_open(Tag::template_)) return;
    pop_implied_thoroughly();
    pop_until({Tag::template_});
    clear_formatting();
    template_modes.pop_back();
    reset_mode();
}

ParsedNodes TreeBuilder::take_added() {
    ParsedNodes nodes = std::exchange(added, {});
    const std::unordered_set<uint32_t> now(nodes.all.begin(), nodes.all.end());
    for (const uint32_t id : nodes.all)
        if (const Node* n = doc.find_by_node_id(id); n && n->parent && !now.contains(n->parent->id)) nodes.top.push_back(id);
    std::erase_if(nodes.longer, [&](uint32_t id) { return now.contains(id); });
    return nodes;
}

void TreeBuilder::hold() {
    held.clear();
    const auto keep = [&](const Node* n) { if (n) held.push_back({n, NodeRef(n), n->tag}); };
    for (const Open& o : open) keep(o.node);
    for (const Formatting& f : formatting) keep(f.node);
    for (const auto& t : shadow_templates) keep(t.second);
    keep(head);
    keep(form);
}

void TreeBuilder::resume() {
    std::unordered_map<const Node*, Node*> gone;
    for (const Held& h : held) {
        if (h.now || gone.contains(h.was)) continue;
        stand_ins.push_back(doc.create_element(h.name));
        gone.emplace(h.was, stand_ins.back().get());
    }
    held.clear();
    if (gone.empty()) return;
    const auto renew = [&](Node*& n) { if (const auto it = gone.find(n); it != gone.end()) n = it->second; };
    for (Open& o : open) renew(o.node);
    for (Formatting& f : formatting) renew(f.node);
    for (auto& t : shadow_templates) renew(t.second);
    renew(head);
    if (gone.contains(form)) form = nullptr;
}

void TreeBuilder::end() {
    flush_table_text();
    if (mode == Mode::Initial) mode = Mode::BeforeHtml;
    if (mode == Mode::BeforeHtml) insert_implied(Tag::html_), mode = Mode::BeforeHead;
    if (mode == Mode::BeforeHead) open_head();
    while (has_open(Tag::template_)) end_template();
    if (mode == Mode::InHeadNoscript) open.pop_back(), mode = Mode::InHead;
    if (mode == Mode::InHead) open.pop_back(), mode = Mode::AfterHead;
    if (mode == Mode::AfterHead) open_body();
    if (!option) return;
    open.clear();
    note_option();
}

} // namespace brwsr
