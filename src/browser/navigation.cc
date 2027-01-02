// What the Navigation API of a page needs from the history of its tab (HTML 7.2.6)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "browser/browser.h"
#include "net/webcrypto.h"

namespace brwsr {

void Page::name_entry(SessionEntry& e) {
    if (e.key.empty()) e.key = webcrypto_random_uuid();
    if (e.id.empty()) e.id = webcrypto_random_uuid();
}

SessionEntry& Page::shown_entry() {
    if (_history_idx < 0) {
        _history.assign(1, _current_url);
        _history_idx = 0;
        _history[0].document = ++_last_document;
        _history[0].referrer = _referrer;
    }
    return _history[static_cast<size_t>(_history_idx)];
}

// Before a navigation changes the history: the next document learns which entry was there
void Page::leave_entry(const char* kind) {
    _next_arrival = {};
    _next_arrival.kind = kind;
    if (!_doc || !in_history(_history_idx)) return;
    SessionEntry& entry = _history[static_cast<size_t>(_history_idx)];
    name_entry(entry);
    _next_arrival.from = entry;
}

bool Page::step_target(const PendingNavigation::Step& step, int64_t at, int64_t& to) const {
    to = at + step.delta;
    if (!step.key.empty()) {
        const auto e = std::find_if(_history.begin(), _history.end(), [&](const SessionEntry& s) { return s.key == step.key; });
        to = e - _history.begin();
    }
    return in_history(to) && to != at;
}

// A step of the history within the document is a task, which waits neither for a frame nor for the end of the load
void Page::step_in_document() {
    if (_pending_nav.kind == PendingNavigation::Kind::Traverse && !has_pending_navigation()) flush_pending_navigation();
}

// "Get session history entries for the navigation API": without a gap, and only of the origin of the page
int Page::navigation_entries(std::vector<JsEngine::NavigationEntry>& out) {
    if (!_doc || !_current_url.valid || _doc->first_blank || document_origin(client_url(0)) == "null") return -1;
    const uint64_t document = shown_entry().document;
    const std::string origin = document_origin(client_url(0));
    const auto ours = [&](int64_t i) { return in_history(i) && document_origin(_history[static_cast<size_t>(i)].url) == origin; };
    int64_t first = _history_idx, last = _history_idx;
    while (ours(first - 1)) --first;
    while (ours(last + 1)) ++last;
    for (int64_t i = first; i <= last; ++i) {
        SessionEntry& e = _history[static_cast<size_t>(i)];
        name_entry(e);
        out.push_back({e.key, e.id, e.url.str(), e.hide_url, e.document == document});
    }
    return static_cast<int>(_history_idx - first);
}

JsEngine::NavigationHandlers Page::navigation_handlers() {
    JsEngine::NavigationHandlers h;
    h.entries = [this](std::vector<JsEngine::NavigationEntry>& out) { return navigation_entries(out); };
    h.state = [this](std::string_view id) -> std::string* {
        for (SessionEntry& e : _history) if (e.id == id) return &e.navigation_state;
        for (auto* e : {&_arrival.entry, &_arrival.from}) if (*e && (*e)->id == id) return &(*e)->navigation_state;
        return nullptr;
    };
    h.arrival = [this] {
        if (!_arrival.entry) { // a page that was not loaded from an address
            SessionEntry& entry = shown_entry();
            name_entry(entry);
            _arrival.entry = entry;
        }
        const auto named = [&](const SessionEntry& e) {
            const auto now = std::find_if(_history.begin(), _history.end(), [&](const SessionEntry& s) { return s.id == e.id; });
            return JsEngine::NavigationEntry{e.key, e.id, e.url.str(), e.hide_url, now != _history.end() && now->document == _last_document};
        };
        JsEngine::Arrival a;
        a.kind = _arrival.kind;
        a.entry = named(*_arrival.entry);
        a.entry.same_document = true;
        if (_arrival.from && document_origin(_arrival.from->url) == document_origin(client_url(0))) a.from = named(*_arrival.from);
        return a;
    };
    h.travel = [this](std::string key, bool asked) {
        if (is_leaving(_doc.get())) return;
        if (_pending_nav.kind != PendingNavigation::Kind::Traverse) {
            if (has_pending_navigation()) return;
            _pending_nav = {};
            _pending_nav.kind = PendingNavigation::Kind::Traverse;
            _pending_nav.url = _current_url;
        }
        _pending_nav.steps.push_back({0, std::move(key), asked});
    };
    h.scroll = [this](bool restore) {
        if (!_doc || !_doc->root) return;
        if (restore) {
            if (in_history(_history_idx)) restore_scroll_to(_history[static_cast<size_t>(_history_idx)].scroll_y);
            return;
        }
        flushed_layout(*_doc->root);
        const Node* target = nullptr;
        if (_layout && find_fragment(*_doc, *_layout, target) && target)
            return scroll_into_view(*const_cast<Node*>(target), JsEngine::ScrollAlign::Start, JsEngine::ScrollAlign::Nearest, JsEngine::ScrollBehavior::Auto);
        scroll_view_to(0.0f);
    };
    h.focus = [this](bool reset) {
        if (reset && _doc && _doc->root) {
            Node* wanted = nullptr;
            find_in_tree(_doc->root.get(), false, [&](Node* n) {
                if (n->is_element() && n->has_attr("autofocus") && can_focus(n)) wanted = n;
                return wanted != nullptr;
            });
            focus_node(wanted);
        }
        return _focus_changes;
    };
    h.loading = [this] { return !_loaded; };
    h.activation = [this](bool consume) { return _doc && _js.history_activation(*_doc, consume); };
    h.unloading = [this] { return _unloading > 0 || is_leaving(_doc.get()); };
    h.stop = [this](Node* frame) {
        if (frame) _frame_navs.erase(frame->id);
        else _pending_nav = {};
    };
    return h;
}

} // namespace brwsr
