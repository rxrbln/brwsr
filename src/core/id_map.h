// Sparse array for ever-growing ids: storage follows the ids in use, not the highest id
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

// Absent ids read as T{}; storing T{} removes an entry.
template <class T>
class IdMap {
public:
    T get(uint32_t id) const {
        const size_t p = id / kPage;
        return (p < _pages.size() && _pages[p]) ? _pages[p]->v[id % kPage] : T{};
    }

    void set(uint32_t id, T value) {
        const size_t p = id / kPage;
        const bool add = value != T{};
        if (p >= _pages.size()) {
            if (!add) return;
            if (!_pages.empty() && _pages.back() && _pages.back()->used == 0) _pages.back().reset();
            _pages.resize(p + 1);
        }
        auto& page = _pages[p];
        if (!page) {
            if (!add) return;
            page = std::make_unique<Page>();
        }
        T& slot = page->v[id % kPage];
        page->used += static_cast<uint32_t>(add) - static_cast<uint32_t>(slot != T{});
        slot = value;
        // The newest page stays, so creating and dropping single entries does not reallocate it
        if (page->used == 0 && p + 1 < _pages.size()) page.reset();
    }

    // `f(id, value)` may change entries, but must not add ids beyond the current end.
    template <class F>
    void for_each(F&& f) const {
        for (size_t p = 0; p < _pages.size(); ++p) {
            for (uint32_t i = 0; i < kPage && _pages[p]; ++i) {
                if (T v = _pages[p]->v[i]; v != T{}) f(static_cast<uint32_t>(p * kPage + i), v);
            }
        }
    }

    size_t page_count() const {
        size_t n = 0;
        for (const auto& p : _pages) n += (p != nullptr);
        return n;
    }

private:
    static constexpr uint32_t kPage = 512;
    struct Page {
        T v[kPage]{};
        uint32_t used = 0;
    };
    std::vector<std::unique_ptr<Page>> _pages;
};

} // namespace brwsr
