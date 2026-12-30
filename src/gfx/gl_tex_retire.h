// Thread-safe OpenGL texture retirement queue (prevents VRAM leaks from non-GL threads)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

// Monotonic unique ID generator for images (avoids raw-pointer ABA aliasing in GPU caches)
inline std::atomic<uint64_t> g_next_image_id{1};

inline uint64_t next_unique_image_id() {
    return g_next_image_id.fetch_add(1, std::memory_order_relaxed);
}

struct GlTexRetireQueue {
#ifndef BRWSR_KRNL
    std::mutex mu;
#endif
    std::vector<uint32_t> pending;

    void retire(uint32_t tex_id) {
        if (tex_id == 0) return;
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        pending.push_back(tex_id);
    }

    void drain(std::vector<uint32_t>& out) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        if (pending.empty()) return;
        out.insert(out.end(), pending.begin(), pending.end());
        pending.clear();
    }
};

inline GlTexRetireQueue g_gl_tex_retire_queue;

inline void retire_gl_texture(uint32_t tex_id) {
    g_gl_tex_retire_queue.retire(tex_id);
}

inline void drain_retired_gl_textures(std::vector<uint32_t>& out) {
    g_gl_tex_retire_queue.drain(out);
}

} // namespace brwsr
