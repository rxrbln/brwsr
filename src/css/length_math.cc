// Shared table of min()/max()/clamp() expressions behind MathRef
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/length_math.h"

#include <atomic>
#include <utility>
#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

namespace {

struct Slot {
    std::atomic<uint32_t> refs{0};
    uint32_t next_free = 0;
    MathExpr expr;
};

constexpr uint32_t kChunk = 1024;
constexpr uint32_t kChunks = (1u << 24) / kChunk;

// Chunks never move or go away: slots are read without the lock
std::atomic<Slot*> g_chunks[kChunks];
uint32_t g_used = 1; // 0 is the empty reference
uint32_t g_free = 0;
size_t g_live = 0;
#ifndef BRWSR_KRNL
std::mutex g_mu;
#endif

Slot& slot(uint32_t id) { return g_chunks[id / kChunk].load(std::memory_order_acquire)[id % kChunk]; }

} // namespace

MathRef::MathRef(MathExpr expr) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_mu);
#endif
    uint32_t id = g_free;
    if (id) {
        g_free = slot(id).next_free;
    } else {
        if (g_used == kChunk * kChunks) return; // every id is taken
        id = g_used++;
        if (!g_chunks[id / kChunk].load(std::memory_order_relaxed)) g_chunks[id / kChunk].store(new Slot[kChunk], std::memory_order_release);
    }
    Slot& s = slot(id);
    s.expr = std::move(expr);
    s.refs.store(1, std::memory_order_relaxed);
    ++g_live;
    set(id);
}

void MathRef::retain() const { slot(id()).refs.fetch_add(1, std::memory_order_relaxed); }

void MathRef::release() const {
    Slot& s = slot(id());
    if (s.refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_mu);
#endif
    MathExpr().swap(s.expr);
    s.next_free = g_free;
    g_free = id();
    --g_live;
}

size_t MathRef::live() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_mu);
#endif
    return g_live;
}

bool MathRef::operator==(const MathRef& o) const {
    if (id() == o.id()) return true;
    return *this && o && slot(id()).expr == slot(o.id()).expr;
}

float MathRef::eval(float percent_base) const {
    std::vector<float> v;
    for (const MathOp& op : slot(id()).expr) {
        switch (op.kind) {
        case MathOp::Kind::Push: v.push_back(op.a * 0.01f * percent_base + op.b); break;
        case MathOp::Kind::Scale: v.back() *= op.a; break;
        case MathOp::Kind::Add:
        case MathOp::Kind::Min:
        case MathOp::Kind::Max: {
            const size_t first = v.size() - (op.kind == MathOp::Kind::Add ? 2 : op.argc);
            for (size_t i = first + 1; i < v.size(); ++i)
                v[first] = op.kind == MathOp::Kind::Add ? v[first] + v[i] : op.kind == MathOp::Kind::Min ? std::min(v[first], v[i]) : std::max(v[first], v[i]);
            v.resize(first + 1);
            break;
        }
        }
        v.back() = limit_length(v.back());
    }
    return v.empty() ? 0.0f : v.back();
}

} // namespace brwsr
