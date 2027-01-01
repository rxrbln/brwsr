// Shared table of the math functions behind MathRef
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/length_math.h"

#include <atomic>
#include <limits>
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

double stepped_value(MathOp::Kind kind, double a, double b) {
    using Kind = MathOp::Kind;
    if (kind == Kind::Mod || kind == Kind::Rem) {
        const double v = std::fmod(a, b);
        if (kind == Kind::Rem || v == 0.0 || (v < 0.0) == (b < 0.0)) return v;
        return std::isinf(b) ? std::numeric_limits<double>::quiet_NaN() : v + b;
    }
    b = std::fabs(b);
    if (std::isinf(b) && std::isfinite(a)) return kind == Kind::Up && a > 0.0 ? b : kind == Kind::Down && a < 0.0 ? -b : std::copysign(0.0, a);
    const double q = a / b;
    return b * (kind == Kind::Up ? std::ceil(q) : kind == Kind::Down ? std::floor(q) : kind == Kind::ToZero ? std::trunc(q) : std::floor(q + 0.5));
}

const MathExpr& MathRef::expr() const { return slot(id()).expr; }

float MathRef::eval(float percent_base) const {
    using Kind = MathOp::Kind;
    std::vector<double> v;
    for (const MathOp& op : slot(id()).expr) {
        if (op.kind == Kind::Push) {
            v.push_back(op.a * 0.01 * percent_base + op.b);
            continue;
        }
        const size_t first = v.size() - (op.kind == Kind::Add ? 2 : std::max(1u, op.argc));
        double& a = v[first];
        switch (op.kind) {
        case Kind::Scale: a *= op.a; break;
        case Kind::Abs: a = std::fabs(a); break;
        case Kind::Sign: a = a > 0.0 ? 1.0 : a < 0.0 ? -1.0 : 0.0; break;
        case Kind::Push: break;
        default:
            for (size_t i = first + 1; i < v.size(); ++i) {
                const double b = v[i];
                a = op.kind == Kind::Add ? a + b : op.kind == Kind::Min ? std::min(a, b) : op.kind == Kind::Max ? std::max(a, b) : op.kind == Kind::Hypot ? std::hypot(a, b) : stepped_value(op.kind, a, b);
            }
        }
        v.resize(first + 1);
        v.back() = limit_length(static_cast<float>(v.back()));
    }
    return v.empty() ? 0.0f : limit_length(static_cast<float>(v.back()));
}

} // namespace brwsr
