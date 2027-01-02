// Windows that scripts and links open, and what they may do with each other (HTML 7.2.2, 7.3.1.7 and 7.3.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "browser/browser.h"

#include <algorithm>

#include "core/str.h"
#include "net/security.h"

namespace brwsr {

Page* Browser::page_of_window(uint32_t number) const {
    for (const TabState& t : _shared._tabs)
        if (t.page && t.page->_js.window_number() == number) return t.page.get();
    return nullptr;
}

// A tab behind that of `maker`. It starts with the blank document that its maker can write to
Page& Browser::open_window(Page& maker, const Node& from, std::string name, bool keeps_opener, bool front, const Url& blank) {
    auto& tabs = _shared._tabs;
    const int by = front ? tab_of(&maker) : -1, index = by < 0 ? static_cast<int>(tabs.size()) : by + 1;
    TabState tab;
    if (keeps_opener) tab.session = JsEngine::copy_session(*maker._session);
    tabs.insert(tabs.begin() + index, std::move(tab));
    if (index <= _shared._active_tab) ++_shared._active_tab;
    Page& page = add_page(tabs[static_cast<size_t>(index)]);
    page._js.set_auxiliary(maker._js, std::move(name), keeps_opener && from.owner_doc ? maker._js.window_number(static_cast<const Document&>(*from.owner_doc)) : 0u);
    page._opened_by = maker._id;
    page.start_blank(maker, from, keeps_opener, blank);
    if (front) _front_asked = page._id;
    _page->fit_if_changed(); // the bar of the tabs
    _shared._dirty_chrome = _shared._dirty_present = true;
    return page;
}

Page* Browser::page_by_id(uint32_t id) const {
    for (const TabState& t : _shared._tabs)
        if (t.page && t.page->_id == id) return t.page.get();
    return nullptr;
}

int Browser::tab_of(const Page* page) const {
    const auto& tabs = _shared._tabs;
    const auto it = std::find_if(tabs.begin(), tabs.end(), [&](const TabState& t) { return page && t.page.get() == page; });
    return it == tabs.end() ? -1 : static_cast<int>(it - tabs.begin());
}

std::vector<Page*> Browser::pages() const {
    std::vector<Page*> out;
    for (const TabState& t : _shared._tabs) if (t.page) out.push_back(t.page.get());
    return out;
}

// What scripts asked for, when none of them runs any more
void Browser::run_window_requests() {
    for (const uint32_t id : std::exchange(_close_asked, {})) {
        if (const int at = tab_of(page_by_id(id)); at >= 0) close_tab(at);
    }
    if (const uint32_t id = std::exchange(_front_asked, 0u))
        for (const TabState& t : _shared._tabs)
            if (t.page && t.page->_id == id) return show(*t.page);
}

void Page::start_blank(Page& maker, const Node& from, bool keeps_opener, const Url& url) {
    const uint32_t client = maker.node_document_id(from);
    if (from.owner_doc && !from.owner_doc->sandbox.allows("allow-popups-to-escape-sandbox")) _window_sandbox = from.owner_doc->sandbox;
    if (keeps_opener) _opener_policy = maker._opener_policy;
    _history.assign(1, url);
    _history_idx = 0;
    _next_maker = DocumentMaker{maker.client_url(client), maker.document_base(from), maker.csp_of(client), maker.client_referrer_policy(client)};
    const std::string referrer = local_document_referrer(_next_maker->url.str(), _next_maker->referrer_policy);
    load_html("<!doctype html>", url, {}, _next_maker->referrer_policy, Encoding::Utf8, referrer);
    if (_doc) _doc->first_blank = true;
}

// Whether the document `from` is "familiar with" the window of `other`, or of a frame in that
bool Page::knows_window(const Node& from, Page& other, Node* frame) {
    const std::string own = document_origin(client_url(node_document_id(from)));
    const auto same = [&](const Url& u) { return own != "null" && own == document_origin(u); };
    for (const Node* f = frame; f; f = other.containing_frame(static_cast<const Document*>(f->owner_doc)))
        if (f->iframe_doc && f->iframe_doc->root && same(other.client_url(other.node_document_id(*f->iframe_doc->root)))) return true;
    if (same(other.client_url(0))) return true;
    if (&other == this) return !frame && from.owner_doc == _doc.get();
    for (const Page* p = _browser.page_by_id(other._opened_by); p && p->_js.reaches(_js); p = _browser.page_by_id(p->_opened_by))
        if (p == this || same(p->client_url(0))) return true;
    return false;
}

// "Finding a navigable by target name", first in the page and then in those which are related to it
Page::Place Page::find_window(const Node& from, std::string_view name) {
    const auto frame_named = [name](Page& page, const Document* doc) {
        Node* found = nullptr;
        if (doc && doc->root && doc->_has_iframes) walk_nodes(doc->root.get(), true, [&](Node* e) {
            if (!found && (e->tag == "iframe" || e->tag == "frame") && page._js.window_name(e) == name) found = e;
            return !found;
        }, false);
        return found;
    };
    const auto search = [&](Page& page, const Document* first) -> Place {
        std::vector<const Document*> docs{first, page._doc.get()};
        for (const auto& kv : page._iframes) docs.push_back(kv.second.doc_keepalive.get());
        for (const Document* doc : docs)
            if (Node* frame = frame_named(page, doc)) return {Navigable::Frame, &page, frame};
        return page._js.window_name(nullptr) == name ? Place{Navigable::Page, &page} : Place{};
    };
    const Document* doc = static_cast<const Document*>(from.owner_doc);
    Node* own = containing_frame(doc);
    if (const Place here = search(*this, doc); here.page) {
        if (!own || here.frame == own) return here;
        const bool may = here.frame ? script_may_navigate_frame(node_document_id(from), *here.frame) : may_navigate_top(own);
        if (may && knows_window(from, *this, here.frame)) return here;
    }
    if (own && !frame_allows(own, "allow-same-origin")) return {};
    for (Page* page : _browser.pages())
        if (page != this && page->_js.reaches(_js))
            if (const Place there = search(*page, page->_doc.get()); there.page && knows_window(from, *page, there.frame)) return there;
    return {};
}

// HTML 7.3.1.7 "the rules for choosing a navigable"
Page::Place Page::choose_navigable(const Node& from, std::string_view target, bool noopener) {
    const Document* doc = static_cast<const Document*>(from.owner_doc);
    const bool in_page = !doc || doc == _doc.get();
    Node* own = containing_frame(doc);
    if (!in_page && !own) return {};
    const auto keyword = [&](std::string_view k) { return ascii_ieq(target, k); };
    if (target.empty() || keyword("_self")) return in_page ? Place{Navigable::Page, this} : Place{Navigable::Frame, this, own};
    Node* parent = in_page ? nullptr : containing_frame(static_cast<const Document*>(own->owner_doc));
    if (keyword("_top") || (keyword("_parent") && !parent)) return in_page || may_navigate_top(own) ? Place{Navigable::Page, this} : Place{};
    if (keyword("_parent")) return loaded_sandbox(*own).active ? Place{} : Place{Navigable::Frame, this, parent};
    if (!keyword("_blank") && !noopener)
        if (const Place found = find_window(from, target); found.page) return found;
    return may_open_window(from) ? Place{Navigable::NewTab} : Place{};
}

// The user has to have acted in it, which is used up by that
bool Page::may_open_window(const Node& from) {
    const Document* doc = static_cast<const Document*>(from.owner_doc);
    if (!frame_allows(containing_frame(doc), "allow-popups")) return log_console("[security] Blocked new window of a sandboxed document"), false;
    if (is_user_active(doc)) return true;
    return log_console("[security] Blocked new window of a script without an action of the user"), false;
}

// window.open()
uint32_t Page::open_window(const Node& from, const JsEngine::WindowAsk& ask) {
    if (_unloading || !_doc) return 0;
    Node* const own = containing_frame(static_cast<const Document*>(from.owner_doc));
    const Url url = ask.url.empty() ? Url{} : openable(Url::parse(ask.url), ask.url);
    if (!ask.url.empty() && (!url.valid || !is_url_allowed_from(client_url(node_document_id(from)), url))) return 0;
    Place at = ask.own ? Place{own ? Navigable::Frame : Navigable::Page, this, own} : choose_navigable(from, ask.name, ask.noopener);
    if (at.to == Navigable::Blocked) return 0;
    if (ask.goes_itself && at.page == this && at.frame == own && at.to != Navigable::NewTab) return own ? _js.window_number(*own) : _js.window_number();
    PendingNavigation nav;
    nav.kind = PendingNavigation::Kind::Get;
    nav.url = url;
    nav.fragment = url.has_fragment;
    const uint32_t client = node_document_id(from);
    nav.referrer_policy = ask.noreferrer ? ReferrerPolicy::NoReferrer : client_referrer_policy(client);
    // A new window has its blank document already
    const bool made = at.to == Navigable::NewTab, blank = made && url.valid && url.scheme == "about" && url.path == "blank";
    if (made) at.page = &new_window(from, ask.name, !ask.noopener, true, blank ? url : Url::parse("about:blank"));
    if (url.valid && !blank) at.page->go_to(at, std::move(nav), *this, client);
    return at.frame ? at.page->_js.window_number(*at.frame) : at.page->_js.window_number();
}

Page& Page::new_window(const Node& from, std::string_view target, bool keeps_opener, bool front, const Url& blank) {
    _js.consume_user_activation();
    return _browser.open_window(*this, from, ascii_ieq(target, "_blank") ? std::string() : std::string(target), keeps_opener, front, blank);
}

// A document of the page `source` sends this page or a frame in it somewhere
void Page::go_to(const Place& at, PendingNavigation nav, Page& source, uint32_t client) {
    const auto policy = nav.referrer_policy.value_or(source.client_referrer_policy(client));
    nav.referrer_policy = policy;
    nav.client = source.client_url(client);
    nav.in_frame = true;
    if (nav.url.scheme == "blob") nav.file = source._js.read_blob(client, nav.url.str(false));
    if (nav.url.scheme == "about" || nav.url.scheme == "blob")
        nav.maker = DocumentMaker{nav.client, source.client_base(client), source.csp_of(client), source.client_referrer_policy(client)};
    if (at.frame) return navigate_frame(*at.frame, nav, client, &source);
    if (nav.kind == PendingNavigation::Kind::Get && nav.fragment && same_document(nav.url)) return go_to_fragment(nav.url, !nav.push_history, nav.source, nav.by_user);
    if (_doc && _doc->first_blank) nav.push_history = false;
    _pending_nav = std::move(nav);
}

// location of a window that belongs to another page
void Page::navigate_window(uint32_t page, Node* frame, std::string_view url, bool replace) {
    Page* const to = _browser.page_of_window(page);
    const uint32_t client = _js.active_document_id();
    const Node* const own = frame_of_document(client);
    Url next = openable(Url::parse(url), url);
    if (!to || to == this || (client && !own) || !next.valid || is_javascript_url(url) || !is_url_allowed_from(client_url(client), next)) return;
    const Node* const from = own ? own->iframe_doc->root.get() : _doc->root.get();
    if ((own && loaded_sandbox(*own).active) || !knows_window(*from, *to, frame)) return log_console("[security] Blocked navigation of another window to " + next.str());
    PendingNavigation nav;
    nav.kind = PendingNavigation::Kind::Get;
    nav.fragment = next.has_fragment;
    nav.url = std::move(next);
    nav.push_history = !replace;
    to->go_to({frame ? Navigable::Frame : Navigable::Page, to, frame}, std::move(nav), *this, client);
}

// Only what a script opened, or has shown nothing else yet, is closed by one
void Page::close_window(uint32_t number) {
    Page* const page = _browser.page_of_window(number);
    if (!page || !_doc) return;
    const uint32_t client = _js.running_document_id();
    const Node* const own = frame_of_document(client);
    const Node* const from = own && own->iframe_doc ? own->iframe_doc->root.get() : _doc->root.get();
    if (!page->_js.is_auxiliary() && page->_history.size() > 1) return log_console("Scripts may close only the windows that were opened by them.");
    if (!knows_window(*from, *page, nullptr) || (own && loaded_sandbox(*own).active)) return;
    page->_js.set_closing(true);
    _browser.close_soon(page->_id);
}

void Page::focus_window(uint32_t number) {
    const Page* const page = _browser.page_of_window(number);
    if (page && page != this && in_front() && is_user_active(nullptr)) _browser.show_soon(page->_id);
}

JsEngine::WindowHandlers Page::window_handlers() {
    return {[this](const Node& from, const JsEngine::WindowAsk& ask) { return open_window(from, ask); },
            [this](uint32_t page, Node* frame, std::string_view url, bool replace) { navigate_window(page, frame, url, replace); },
            [this](uint32_t page) { close_window(page); },
            [this](uint32_t page) { focus_window(page); }};
}

// HTML 7.1.3, Cross-Origin-Opener-Policy
Page::OpenerPolicy Page::parse_opener_policy(std::string_view header, const Url& url) {
    if (!is_trustworthy_url(url)) return OpenerPolicy::UnsafeNone;
    const std::string_view value = trim_view(header.substr(0, header.find(';')));
    if (value == "same-origin") return OpenerPolicy::SameOrigin;
    if (value == "same-origin-allow-popups") return OpenerPolicy::SameOriginAllowPopups;
    return value == "noopener-allow-popups" ? OpenerPolicy::NoopenerAllowPopups : OpenerPolicy::UnsafeNone;
}

// A document which must not share a browsing context group with the one before takes the window out of it
void Page::enter_opener_policy(OpenerPolicy next, const Url& url) {
    const OpenerPolicy before = std::exchange(_opener_policy, next);
    const bool none = before == OpenerPolicy::UnsafeNone && next == OpenerPolicy::UnsafeNone;
    const bool same = before == next && next != OpenerPolicy::NoopenerAllowPopups && document_origin(client_url(0)) == document_origin(url);
    const bool popup = _doc && _doc->first_blank && next == OpenerPolicy::UnsafeNone && (before == OpenerPolicy::SameOriginAllowPopups || before == OpenerPolicy::NoopenerAllowPopups);
    if (!none && !same && !popup) _js.leave_group();
}

} // namespace brwsr
