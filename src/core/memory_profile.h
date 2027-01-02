// Adaptive device & memory scaling profile (ULV watch / mobile / desktop)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

#ifndef BRWSR_KRNL
#include <thread>
#if defined(__linux__)
#include <unistd.h>
#endif
#endif

namespace brwsr {

enum class DeviceTier : uint8_t {
    WatchULV = 0,
    Mobile   = 1,
    Desktop  = 2,
};

struct MemoryProfile {
    DeviceTier tier = DeviceTier::Desktop;
    uint32_t   worker_threads       = 4;
    size_t     js_gc_obj_threshold  = 131072;
    size_t     js_gc_byte_threshold = 48u * 1024u * 1024u;
    size_t     js_gc_max_objs       = 4194304;
    int        tile_height          = 512;
    size_t     tile_cache_max_bytes = 96u * 1024u * 1024u;
    size_t     tile_cache_min_tiles = 8;
    size_t     image_cache_bytes    = 256u * 1024u * 1024u;
    size_t     http_ram_cache_bytes = 64u * 1024u * 1024u;
    size_t     http_disk_cache_bytes = 256u * 1024u * 1024u;
    size_t     video_window_frames  = 8;
    size_t     video_window_bytes   = 32u * 1024u * 1024u;
    size_t     glyph_cache_max      = 4096;

    static MemoryProfile for_tier(DeviceTier t, uint32_t hw_threads = 0) {
        MemoryProfile p;
        p.tier = t;
        if (hw_threads == 0) {
#ifndef BRWSR_KRNL
            unsigned hc = std::thread::hardware_concurrency();
            hw_threads = hc ? static_cast<uint32_t>(hc) : 2u;
#else
            hw_threads = 1u;
#endif
        }
        switch (t) {
        case DeviceTier::WatchULV:
            p.worker_threads        = std::min<uint32_t>(hw_threads, 2u);
            p.js_gc_obj_threshold   = 8192;
            p.js_gc_byte_threshold  = 4u * 1024u * 1024u;
            p.js_gc_max_objs        = 131072;
            p.tile_height           = 256;
            p.tile_cache_max_bytes  = 4u * 1024u * 1024u;
            p.tile_cache_min_tiles  = 4;
            p.image_cache_bytes     = 16u * 1024u * 1024u;
            p.http_ram_cache_bytes  = 4u * 1024u * 1024u;
            p.http_disk_cache_bytes = 16u * 1024u * 1024u;
            p.video_window_frames   = 3;
            p.video_window_bytes    = 6u * 1024u * 1024u;
            p.glyph_cache_max       = 1024;
            break;
        case DeviceTier::Mobile:
            p.worker_threads        = std::clamp<uint32_t>(hw_threads, 2u, 4u);
            p.js_gc_obj_threshold   = 32768;
            p.js_gc_byte_threshold  = 16u * 1024u * 1024u;
            p.js_gc_max_objs        = 524288;
            p.tile_height           = 512;
            p.tile_cache_max_bytes  = 24u * 1024u * 1024u;
            p.tile_cache_min_tiles  = 6;
            p.image_cache_bytes     = 64u * 1024u * 1024u;
            p.http_ram_cache_bytes  = 16u * 1024u * 1024u;
            p.http_disk_cache_bytes = 64u * 1024u * 1024u;
            p.video_window_frames   = 5;
            p.video_window_bytes    = 16u * 1024u * 1024u;
            p.glyph_cache_max       = 2048;
            break;
        case DeviceTier::Desktop:
        default:
            p.worker_threads        = std::clamp<uint32_t>(hw_threads, 2u, 8u);
            p.js_gc_obj_threshold   = 131072;
            p.js_gc_byte_threshold  = 48u * 1024u * 1024u;
            p.js_gc_max_objs        = 4194304;
            p.tile_height           = 512;
            p.tile_cache_max_bytes  = 96u * 1024u * 1024u;
            p.tile_cache_min_tiles  = 8;
            p.image_cache_bytes     = 256u * 1024u * 1024u;
            p.http_ram_cache_bytes  = 64u * 1024u * 1024u;
            p.http_disk_cache_bytes = 256u * 1024u * 1024u;
            p.video_window_frames   = 8;
            p.video_window_bytes    = 32u * 1024u * 1024u;
            p.glyph_cache_max       = 4096;
            break;
        }
        return p;
    }

    static uint64_t detect_total_ram_bytes() {
#if !defined(BRWSR_KRNL) && defined(__linux__)
        long pages = sysconf(_SC_PHYS_PAGES);
        long psize = sysconf(_SC_PAGE_SIZE);
        if (pages > 0 && psize > 0)
            return static_cast<uint64_t>(pages) * static_cast<uint64_t>(psize);
#endif
        return 0;
    }

    static MemoryProfile detect(int viewport_w, int viewport_h) {
        uint64_t ram = detect_total_ram_bytes();
        DeviceTier t = DeviceTier::Desktop;
        int max_dim = std::max(viewport_w, viewport_h);
        if ((ram > 0 && ram <= 512ull * 1024ull * 1024ull) || (max_dim > 0 && max_dim <= 480)) {
            t = DeviceTier::WatchULV;
        } else if ((ram > 0 && ram <= 2048ull * 1024ull * 1024ull) || (max_dim > 0 && max_dim <= 960)) {
            t = DeviceTier::Mobile;
        }
        MemoryProfile p = for_tier(t);
        // Scale desktop budgets gracefully on high-RAM 64-bit machines; 32-bit processes
        // stay within their 32-bit virtual address space without inflating cache ceilings.
        if constexpr (sizeof(size_t) > 4) {
            if (t == DeviceTier::Desktop && ram >= 16ull * 1024ull * 1024ull * 1024ull) {
                p.image_cache_bytes     = 512u * 1024u * 1024u;
                p.tile_cache_max_bytes  = 128u * 1024u * 1024u;
            }
        }
        return p;
    }
};

inline std::atomic<uint8_t> g_active_device_tier{static_cast<uint8_t>(DeviceTier::Desktop)};

inline void set_active_device_tier(DeviceTier tier) {
    g_active_device_tier.store(static_cast<uint8_t>(tier), std::memory_order_relaxed);
}

// Of the whole system, in bytes; 0 and 0 if nobody tells
struct MemoryState {
    uint64_t total = 0, available = 0;
};
MemoryState memory_state();
void return_free_memory(); // what the allocator still holds, to the system

inline MemoryProfile active_memory_profile() {
    auto t = static_cast<DeviceTier>(g_active_device_tier.load(std::memory_order_relaxed));
    return MemoryProfile::for_tier(t);
}

} // namespace brwsr
