// Which JavaScript runtime a document of a page lives in
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// A document shares the runtime of the one that embeds it if both have the same origin. Every other document gets a
// runtime of its own, so that no object of one is within reach of the other. Deviation from HTML: documents of one
// origin with a document of another origin between them, or below different parents, cannot access each other
// synchronously either. join() with any other document would put them into one runtime. A runtime ends with the
// document it was made for, and is not started before that one has scripts.

#pragma once

#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

template <typename Runtime> class FrameRouter {
public:
    using Ref = std::shared_ptr<Runtime>;
    using Realm = uint32_t; // the number of a runtime, never used twice: a late message finds nobody
    static constexpr Realm kNone = 0;

    // Takes the numbers from there, so that routers which share it never give the same one
    void count_with(Realm& last) { _last = &last; }

    // A new page: all runtimes of the last one have ended
    Realm open_page(uint32_t document, Ref runtime) {
        clear();
        return _page = add(document, std::move(runtime));
    }
    void clear() {
        _documents.clear();
        _runtimes.clear();
        _page = kNone;
    }

    // Documents enter once; document.open() keeps the document and its runtime
    Realm add(uint32_t document, Ref runtime = nullptr) {
        const Realm realm = ++*_last;
        _runtimes.emplace(realm, Entry{std::move(runtime), document});
        _documents[document] = realm;
        return realm;
    }
    void join(uint32_t document, uint32_t with) {
        if (const Realm realm = realm_of(with); realm != kNone) _documents.emplace(document, realm);
    }
    void start(Realm realm, Ref runtime) {
        if (const auto it = _runtimes.find(realm); it != _runtimes.end() && !it->second.runtime) it->second.runtime = std::move(runtime);
    }
    // The document is gone. Returns its runtime if that has to end now; the page's lasts until the next page.
    Ref leave(uint32_t document) {
        const auto it = _documents.find(document);
        if (it == _documents.end()) return nullptr;
        const auto r = _runtimes.find(it->second);
        _documents.erase(it);
        if (r->second.document != document || r->first == _page) return nullptr;
        std::erase_if(_documents, [&](const auto& kv) { return kv.second == r->first; });
        Ref ended = std::move(r->second.runtime);
        _runtimes.erase(r);
        return ended;
    }

    Realm realm_of(uint32_t document) const {
        const auto it = _documents.find(document);
        return it == _documents.end() ? kNone : it->second;
    }
    Ref of(uint32_t document) const { return find(realm_of(document)); }
    Ref find(Realm realm) const {
        const auto it = _runtimes.find(realm);
        return it == _runtimes.end() ? nullptr : it->second.runtime;
    }
    Ref page() const { return find(_page); }

    // For what runs no scripts: those can open and end runtimes
    template <typename F> void each(F&& fn) const {
        for (const auto& kv : _runtimes)
            if (kv.second.runtime) fn(*kv.second.runtime);
    }
    // The page's first
    std::vector<Ref> all() const {
        std::vector<Ref> out;
        out.reserve(_runtimes.size());
        if (Ref p = page()) out.push_back(std::move(p));
        const auto add = [&](auto it, auto end) {
            for (; it != end; ++it)
                if (it->first != _page && it->second.runtime) out.push_back(it->second.runtime);
        };
        const auto split = _runtimes.upper_bound(_turn);
        add(split, _runtimes.end());
        add(_runtimes.begin(), split);
        return out;
    }
    // The same, and at the next call the next frame is the first one behind the page
    std::vector<Ref> next_turn() {
        std::vector<Ref> out = all();
        const auto frame = [&](auto it) {
            while (it != _runtimes.end() && (it->first == _page || !it->second.runtime)) ++it;
            return it;
        };
        auto it = frame(_runtimes.upper_bound(_turn));
        if (it == _runtimes.end()) it = frame(_runtimes.begin());
        _turn = it == _runtimes.end() ? kNone : it->first;
        return out;
    }

private:
    struct Entry {
        Ref runtime;           // null until it is started
        uint32_t document = 0; // the one it was made for
    };

    Realm _page = kNone, _own_last = kNone;
    Realm* _last = &_own_last;
    Realm _turn = kNone; // the frames after this one come first
    std::unordered_map<uint32_t, Realm> _documents;
    std::map<Realm, Entry> _runtimes;
};

} // namespace brwsr
