// Fullscreen API: which elements of which documents fill the window, across frames
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <algorithm>
#include <chrono>

namespace brwsr {

namespace {

constexpr int64_t kLongestResizeMs = 400; // then the window does not change any more: it was that large before

int64_t mono_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

Document* document_of(const Node* n) { return n ? static_cast<Document*>(n->owner_doc) : nullptr; }

// Whether `allow` of a frame names the feature: 1 yes, 0 no, -1 it says nothing
int allowed_by(std::string_view allow, const Url& own, const Url& parent) {
    for (std::string_view rest = allow; !rest.empty();) {
        const size_t end = std::min(rest.find(';'), rest.size());
        const std::vector<std::string_view> words = split_ws(rest.substr(0, end));
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (words.empty() || !ascii_ieq(words[0], "fullscreen")) continue;
        const bool same = own.valid && parent.valid && own.origin() == parent.origin();
        const bool named = std::any_of(words.begin() + 1, words.end(), [&](std::string_view w) {
            if (w[0] == '\'') return ascii_ieq(w, "'src'") || (ascii_ieq(w, "'self'") && same);
            const Url origin = w == "*" ? Url() : Url::parse(w);
            return w == "*" || (origin.valid && own.valid && origin.origin() == own.origin());
        });
        return words.size() == 1 || named ? 1 : 0;
    }
    return -1;
}

} // namespace

bool Page::may_fill_window(const Document& doc) const {
    const Document* d = &doc;
    for (const Node* frame = containing_frame(d); frame; frame = containing_frame(d)) {
        const Document* around = document_of(frame);
        const Url &own = client_url(_js.responsible_document_id(*d)), &parent = client_url(_js.responsible_document_id(*around));
        const int said = allowed_by(frame->attr("allow"), own, parent);
        const bool same = own.valid && parent.valid && own.origin() == parent.origin() && !d->sandbox.active;
        if (said == 0 || (said < 0 && !same && !frame->has_attr("allowfullscreen"))) return false;
        d = around;
    }
    return _doc && d == _doc.get();
}

// Its element still is there; one of a frame only as long as the document in it has one, too
bool Page::fullscreen_holds(const Document& doc) const {
    if (doc.fullscreen.empty()) return false;
    const Document::Fullscreen& top = doc.fullscreen.back();
    const Node* n = top.node;
    if (!n || !n->connected || n->owner_doc != &doc) return false;
    return top.asked || (n->iframe_doc && fullscreen_holds(*n->iframe_doc));
}

Node* Page::ask_fullscreen(FullscreenAsk what, Node& n, uint32_t id, bool prefixed) {
    Document* doc = document_of(&n);
    if (!doc) return nullptr;
    switch (what) {
    case FullscreenAsk::Allowed: return may_fill_window(*doc) ? &n : nullptr;
    case FullscreenAsk::Element: return doc->fullscreen.empty() ? nullptr : doc->fullscreen.back().node.get();
    case FullscreenAsk::Enter:
        if (!in_page(n) || !can_fill_window(n)) return nullptr;
        if (!_js.is_user_active(*doc)) return nullptr;
        _js.consume_user_activation();
        break;
    case FullscreenAsk::Leave:
        if (doc->fullscreen.empty()) return nullptr;
        break;
    }
    _fullscreen_asks.push_back({&n, doc->root.get(), id, what == FullscreenAsk::Enter, prefixed});
    if (what == FullscreenAsk::Enter) fill_window(true);
    else if (const auto docs = documents_to_leave(*doc); std::find(docs.begin(), docs.end(), _doc.get()) != docs.end() && _doc->fullscreen.size() == 1) fill_window(false);
    return &n;
}

bool Page::can_fill_window(const Node& n) const {
    const Document* doc = document_of(&n);
    const bool popover = n.top_layer && n.has_attr("popover") && !n.fullscreen;
    return n.connected && n.tag != "dialog" && !popover && doc && (namespace_of(&n) == Node::Ns::Html || n.tag == "svg" || n.tag == "math") && may_fill_window(*doc);
}

void Page::fill_window(bool on) {
    if (_fills_window != on) {
        _fills_window = on;
        _fullscreen_deadline = _headless ? 0 : mono_ms() + kLongestResizeMs;
        update_viewport_metrics();
        _doc->mark_dirty();
        _dirty_chrome = _dirty_present = true;
    }
}

// The documents that lose their element together with this one: frames that are there only for it
std::vector<Document*> Page::documents_to_leave(Document& doc) const {
    std::vector<Document*> docs{&doc};
    while (docs.back()->fullscreen.size() == 1) {
        Node* frame = containing_frame(docs.back());
        Document* around = document_of(frame);
        if (!around || around->fullscreen.empty() || around->fullscreen.back().node.get() != frame || around->fullscreen.back().asked) break;
        docs.push_back(around);
    }
    return docs;
}

void Page::enter_fullscreen(Node& n, bool prefixed, std::vector<FullscreenEvent>& events) {
    Document* doc = document_of(&n);
    for (Node* e = &n; e; e = containing_frame(doc = document_of(e))) {
        auto& stack = document_of(e)->fullscreen;
        if (stack.empty() || stack.back().node.get() != e) {
            std::erase_if(stack, [&](const Document::Fullscreen& f) { return !f.node || f.node.get() == e; });
            stack.push_back({e, e == &n});
            document_of(e)->set_fullscreen(e, true);
            events.push_back({e, document_of(e)->root.get(), prefixed});
        } else if (e == &n) stack.back().asked = true;
    }
    fill_window(true);
}

void Page::leave_fullscreen(Document& doc, bool prefixed, std::vector<FullscreenEvent>& events) {
    const std::vector<Document*> docs = documents_to_leave(doc);
    const auto drop = [&](Document& d, bool all) {
        if (d.fullscreen.empty()) return;
        events.push_back({d.fullscreen.back().node, d.root.get(), prefixed});
        do {
            const NodeRef n = d.fullscreen.back().node;
            d.fullscreen.pop_back();
            if (n) static_cast<Document*>(n->owner_doc)->set_fullscreen(n, false);
        } while (all && !d.fullscreen.empty());
    };
    // First the frames inside of the element, from the innermost one
    for (const auto& [id, frame] : _iframes) {
        Document* d = frame.doc_keepalive.get();
        if (!d || d->fullscreen.empty() || std::find(docs.begin(), docs.end(), d) != docs.end()) continue;
        for (const Document* p = d; p; p = document_of(containing_frame(p)))
            if (std::find(docs.begin(), docs.end(), p) != docs.end()) { drop(*d, true); break; }
    }
    for (Document* d : docs) drop(*d, false);
    if (_doc && _doc->fullscreen.empty()) fill_window(false);
}

void Page::leave_fullscreen() {
    if (!_doc || _doc->fullscreen.empty()) return fill_window(false);
    while (_doc->fullscreen.size() > 1) { // without an event for each
        const NodeRef n = _doc->fullscreen.front().node;
        _doc->fullscreen.erase(_doc->fullscreen.begin());
        if (n) _doc->set_fullscreen(n, false);
    }
    _fullscreen_asks.push_back({nullptr, _doc->root.get(), 0, false, false});
    fill_window(false);
}

void Page::tick_fullscreen() {
    if (!_doc || (_fullscreen_asks.empty() && !_fills_window)) return;
    std::vector<FullscreenEvent> events;
    if (_fullscreen_deadline && mono_ms() >= _fullscreen_deadline) _fullscreen_deadline = 0;
    if (!_fullscreen_deadline) {
        struct Answer { NodeRef at; uint32_t id; bool ok; };
        std::vector<Answer> answers;
        for (const FullscreenRequest& ask : std::exchange(_fullscreen_asks, {})) {
            Document* doc = document_of(ask.root);
            if (!doc) continue;
            const bool ok = ask.enter ? ask.node && in_page(*ask.node) && ask.node->owner_doc == doc && can_fill_window(*ask.node) : true;
            if (ok && ask.enter) enter_fullscreen(*ask.node, ask.prefixed, events);
            else if (ok && !doc->fullscreen.empty()) leave_fullscreen(*doc, ask.prefixed, events);
            else if (!ok) events.push_back({ask.node, ask.root, ask.prefixed, true});
            answers.push_back({ask.root, ask.id, ok});
        }
        for (const Answer& a : answers) if (a.at) _js.answer_fullscreen(a.at, a.id, a.ok);
    }
    // An element that was removed, or whose frame has another document now
    if (_doc) for (const auto& [id, frame] : _iframes)
        if (Document* d = frame.doc_keepalive.get(); d && !d->fullscreen.empty() && !fullscreen_holds(*d)) { leave_fullscreen(*d, false, events); break; }
    if (_doc && !_doc->fullscreen.empty() && !fullscreen_holds(*_doc)) leave_fullscreen(*_doc, false, events);
    if (_doc && _doc->fullscreen.empty() && _fullscreen_asks.empty()) fill_window(false);
    for (const FullscreenEvent& ev : events) {
        Node* n = ev.node;
        Node* to = n && n->connected && ev.root && n->owner_doc == ev.root->owner_doc ? n : ev.root.get();
        if (to) _js.fullscreen_changed(to, ev.failed, ev.prefixed);
    }
}

} // namespace brwsr
