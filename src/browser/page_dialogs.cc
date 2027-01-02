// What a page asks the user: simple dialogs, printing, leaving a document (HTML 7.4.2.4, 8.9)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace brwsr {
namespace {

struct Counted {
    int& n;
    explicit Counted(int& c) : n(c) { ++n; }
    ~Counted() { --n; }
};

std::string with_plain_newlines(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
        out += text[i] == '\r' ? '\n' : text[i];
    }
    return out;
}

// The frames in a document, the outer ones first
void frames_below(const Document* doc, std::vector<NodeRef>& out) {
    if (!doc || !doc->root || !doc->_has_iframes) return;
    const size_t first = out.size();
    walk_nodes(doc->root.get(), true, [&](Node* n) {
        if (n->iframe_doc) out.emplace_back(n);
        return true;
    }, false);
    for (size_t i = first, end = out.size(); i < end; ++i) {
        const std::shared_ptr<Document> inner = out[i]->iframe_doc;
        frames_below(inner.get(), out);
    }
}

} // namespace

Node* Page::frame_of_document(uint32_t document_id) const {
    if (!document_id || !_doc) return nullptr;
    for (const auto& kv : _iframes) {
        Node* n = _doc->find_by_node_id(kv.first);
        if (n && n->iframe_doc && n->iframe_doc->root && n->iframe_doc->root->id == document_id) return n;
    }
    return nullptr;
}

// Nothing of the page goes on meanwhile, and the limits for its load do not count the time
DialogAnswer Page::ask(Dialog d) {
    if (!_dialogs || _page_dialogs.blocked) return {};
    if (_hidden && d.kind != Dialog::Kind::Leave) return {};
    _browser.show(*this); // the user sees what the question is about
    d.may_block = _page_dialogs.shown > 0 && d.kind != Dialog::Kind::Leave;
    ++_page_dialogs.shown;
    const auto start = std::chrono::steady_clock::now();
    DialogAnswer answer = _dialogs(d);
    paused_ms() += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    _page_dialogs.blocked |= answer.block;
    return answer;
}

// HTML "cannot show simple dialogs"; a frame of another origin does not speak for the page, as in Chromium
JsEngine::DialogResult Page::script_dialog(const JsEngine::DialogCall& call) {
    const Node* frame = frame_of_document(call.document);
    if ((call.document && !frame) || _unloading || !frame_allows(frame, "allow-modals")) return {};
    if (const Url& own = client_url(call.document); frame && (!own.valid || own.origin() != client_url(0).origin())) return {};
    Dialog d;
    d.kind = call.kind == "prompt" ? Dialog::Kind::Prompt : call.kind == "confirm" ? Dialog::Kind::Confirm : Dialog::Kind::Alert;
    d.title = _current_url.host.empty() ? "This page says" : _current_url.host + (_current_url.port ? ":" + std::to_string(_current_url.port) : "") + " says";
    d.message = with_plain_newlines(call.message);
    d.text = call.text;
    DialogAnswer answer = ask(std::move(d));
    return {answer.accepted, std::move(answer.text)};
}

// HTML "fire beforeunload" for all documents in it; one question at most, and only if the user was active there
bool Page::may_leave(Node* frame, bool asks) {
    const std::shared_ptr<Document> inner = frame ? frame->iframe_doc : nullptr;
    const Document* doc = frame ? inner.get() : _doc.get();
    if (!doc || !doc->root || !_js.available() || _unloading) return true;
    std::vector<NodeRef> frames;
    if (frame) frames.emplace_back(frame);
    frames_below(doc, frames);
    bool asked = false, stay = false;
    const auto fire = [&](Node* in) {
        const std::shared_ptr<Document> shown = in ? in->iframe_doc : nullptr;
        if (in && (!shown || !in->connected)) return;
        bool wants = false;
        {
            const Counted unloading(_unloading);
            wants = _js.before_unload(in);
        }
        if (!asks) stay = stay || (wants && _js.was_activated(in ? *shown : *_doc));
        if (!wants || !asks || asked || !_dialogs || _page_dialogs.blocked || !frame_allows(in, "allow-modals") || !_js.was_activated(in ? *shown : *_doc)) return;
        asked = true;
        Dialog d;
        d.kind = Dialog::Kind::Leave;
        d.title = "Leave this page?";
        d.message = "Changes that you made may not be saved.";
        stay = !ask(std::move(d)).accepted;
    };
    if (!frame) fire(nullptr);
    for (const NodeRef& f : frames) if (f) fire(f);
    return !stay;
}

// HTML 8.10.1.4. Without anybody to ask the request is cancelled
void Page::protocol_handler(std::string scheme, std::string url, bool add) {
    if (!add) {
        _asked_handlers.erase(std::remove_if(_asked_handlers.begin(), _asked_handlers.end(), [&](const auto& e) { return e.scheme == scheme && e.url == url; }), _asked_handlers.end());
        if (_handlers.remove(scheme, url)) _browser.save_handlers();
    } else if (_dialogs && !_handlers.find(scheme, url)) {
        _asked_handlers.push_back({std::move(scheme), std::move(url), false});
    }
}

void Page::ask_for_handlers() {
    for (ProtocolHandlers::Entry& e : std::exchange(_asked_handlers, {})) {
        if (!_dialogs || _page_dialogs.blocked || _handlers.find(e.scheme, e.url)) continue;
        const std::string site = Url::parse(e.url).host;
        Dialog d;
        d.kind = Dialog::Kind::Handler;
        d.title = "Open all " + e.scheme + ": links with " + site + "?";
        d.message = site + " will then see the address of each such link that you follow, on any page.";
        e.allowed = ask(std::move(d)).accepted;
        _handlers.add(std::move(e));
        _browser.save_handlers();
    }
}

Url Page::openable(Url url, std::string_view written) const {
    if (url.valid) return url;
    const std::string page = _handlers.page_for(written);
    return page.empty() ? url : Url::parse(page);
}

bool Page::close_page() {
    if (!may_leave()) return false;
    leave_document(nullptr);
    return true;
}

void Page::print(uint32_t document_id) {
    Node* frame = frame_of_document(document_id);
    if ((document_id && !frame) || _unloading) return;
    const auto state = frame ? _iframes.find(frame->id) : _iframes.end();
    if (frame ? state != _iframes.end() && (state->second.load_waits || state->second.parser) : !_loaded) {
        auto& waiting = _page_dialogs.print_when_loaded;
        if (std::find(waiting.begin(), waiting.end(), document_id) == waiting.end()) waiting.push_back(document_id);
        return;
    }
    if (!frame_allows(frame, "allow-modals")) return;
    std::vector<NodeRef> frames;
    if (frame) frames.emplace_back(frame);
    const std::shared_ptr<Document> inner = frame ? frame->iframe_doc : nullptr;
    frames_below(frame ? inner.get() : _doc.get(), frames);
    const auto tell = [&](std::string_view event) {
        if (!document_id) _js.dispatch_window_event(event);
        for (const NodeRef& f : frames) if (f && f->connected) _js.dispatch_iframe_window_event(f, event);
    };
    tell("beforeprint");
    Dialog d;
    d.kind = Dialog::Kind::Print;
    d.title = "Print";
    d.message = "This browser has no printer support yet.";
    ask(std::move(d));
    tell("afterprint");
}

void Page::print_loaded(uint32_t document_id) {
    auto& waiting = _page_dialogs.print_when_loaded;
    const auto it = std::find(waiting.begin(), waiting.end(), document_id);
    if (it == waiting.end()) return;
    waiting.erase(it);
    print(document_id);
}

} // namespace brwsr
