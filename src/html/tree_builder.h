// Tree construction of the HTML Standard (13.2.6)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"
#include "html/parser.h"

#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

// Adds the attributes that `into` does not have yet
void merge_attributes(Node& into, const Node& from);

class TreeBuilder {
public:
    // How the tokenizer reads on after a start tag
    enum class Text : uint8_t { Data, Rcdata, Rawtext, Script, Plaintext };
    enum class Tag : uint8_t;

    TreeBuilder(Document& d, bool scripts) : doc(d), scripting(scripts) {}

    void start_document();
    // Builds into `container` as if it were the content of `context`; tells how its text is read
    Text start_fragment(Node* container, const Node* context);

    // The tag name is in lower case, the attributes are set
    Text start_tag(std::unique_ptr<Node> element, bool self_closing);
    void raw_text(std::string_view content); // and the end of the element that start_tag() gave a Text for
    void end_tag(std::string_view name);
    void text(std::string_view chars);
    void comment(std::string_view data);
    void doctype(std::string_view name, std::string_view pub, std::string_view sys, bool quirks);
    void end();

    bool in_foreign_content() const; // where CDATA sections exist

    // What came into the tree since the last call, if `noting` is set
    bool noting = false;
    bool met_custom = false; // one of them is a custom element that is defined
    ParsedNodes take_added();

    // Around scripts, which may destroy elements that are still open
    void hold();
    void resume();

private:
    enum class Mode : uint8_t {
        Initial, BeforeHtml, BeforeHead, InHead, InHeadNoscript, AfterHead, InBody, InTable, InCaption, InColumnGroup,
        InTableBody, InRow, InCell, InTemplate, AfterBody, InFrameset, AfterFrameset, AfterAfterBody, AfterAfterFrameset
    };
    struct Set {
        uint64_t bits[3] = {};
        constexpr Set(std::initializer_list<Tag> tags) { for (Tag t : tags) bits[static_cast<size_t>(t) / 64] |= 1ull << (static_cast<size_t>(t) % 64); }
        constexpr bool has(Tag t) const { return bits[static_cast<size_t>(t) / 64] >> (static_cast<size_t>(t) % 64) & 1; }
    };
    struct Open {
        Node* node;
        Tag tag; // none of the known ones if it is not HTML
        Node::Ns ns;
        bool is(Tag t) const { return tag == t; }
        bool is(const Set& s) const { return s.has(tag); }
    };
    struct Formatting {
        Node* node; // null: a marker
        Tag tag;
    };
    struct Held {
        const Node* was; // never read through
        NodeRef now;
        std::string name;
    };
    struct Start {
        std::unique_ptr<Node> element;
        Tag tag;
        bool self_closing;
        Text text = Text::Data;
    };
    struct Place {
        Node* parent;
        Node* before; // null: at the end
    };

    struct Tags;
    static Tag tag_of(std::string_view name);
    static bool is_special(const Open& o);
    static bool ends_scope(const Open& o);
    static bool holds_mathml_text(const Open& o);
    static bool holds_html(const Open& o);
    Node* content_of(Node* n) const;

    const Open& current() const { return open.back(); }
    Open adjusted_current() const { return fragment && open.size() == 1 ? context : open.back(); }

    // These return true if the new insertion mode has to see the token, too
    bool start_in_mode(Start& t);
    bool start_in_head(Start& t);
    bool start_in_body(Start& t);
    bool start_in_table(Start& t);
    bool end_in_mode(Tag tag, std::string_view name);
    bool end_in_body(Tag tag, std::string_view name);
    bool end_in_table(Tag tag, std::string_view name);
    bool start_foreign(Start& t);
    bool end_foreign(Tag tag, std::string_view name);
    void other_end_tag(std::string_view name);
    void end_template();
    bool declare_shadow(Start& t);
    bool adopt(Tag tag); // the adoption agency; false: an end tag like any other

    Place place(const Open& target) const;
    Node* insert_at(const Place& p, std::unique_ptr<Node> n);
    Node* insert(std::unique_ptr<Node> element, Tag tag, Node::Ns ns = Node::Ns::Html); // and open it
    Node* insert(Start& t) { return insert(std::move(t.element), t.tag); }
    Node* insert_implied(Tag tag);
    void insert_void(Start& t) { insert(t); open.pop_back(); }
    void insert_foreign(Start& t, Node::Ns ns);
    void insert_chars(std::string_view chars);
    std::unique_ptr<Node> clone_of(const Node& n);
    void body_text(std::string_view chars);
    void flush_table_text();

    void open_head();
    void open_body();
    void reset_mode();
    bool has_open(Tag tag) const;
    bool is_open(const Node* n) const;
    bool in_scope(const Set& tags, const Set& more) const; // `more` ends the scope, too
    bool in_scope(const Set& tags) const;
    bool in_table_scope(const Set& tags) const;
    void pop_until(const Set& tags);
    void pop_to(const Set& tags);
    void pop_implied(Tag except);
    void pop_implied_thoroughly();
    void close_p_in_scope();
    void close_cell();
    void note_form(Node* control);
    void note_option(); // the last one, if it is closed
    void show_option(const Node& chosen, Node& place);

    void add_formatting(Node* n, Tag tag);
    void reopen_formatting();
    void clear_formatting();

    Node* note(Node* n) {
        if (noting) added.all.push_back(n->id);
        return n;
    }

    Document& doc;
    const bool scripting;
    ParsedNodes added;
    bool fragment = false;
    bool frameset_ok = true;
    bool foster = false; // what does not belong in a table goes before it
    bool skip_newline = false;
    Mode mode = Mode::Initial;
    Open context{nullptr, Tag{}, Node::Ns::Html};
    Node* head = nullptr;
    Node* form = nullptr;
    std::vector<Open> open;
    NodeRef option;
    std::vector<Formatting> formatting;
    std::vector<Mode> template_modes;
    std::vector<std::pair<std::unique_ptr<Node>, Node*>> shadow_templates; // with the root that gets their content
    std::vector<Held> held;
    std::vector<std::unique_ptr<Node>> stand_ins; // in no document: for destroyed ones, and what is no longer shown
    std::string table_text;
    bool has_table_text = false;
};

} // namespace brwsr
