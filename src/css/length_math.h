// Math functions with percentages: evaluated when the reference size is known
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace brwsr {

// Computed lengths and percentages beyond this are cut, so that sums in layout stay finite and exact enough
constexpr float kMaxLength = 33554428.0f;
inline float limit_length(float v) { return std::isnan(v) ? 0.0f : std::clamp(v, -kMaxLength, kMaxLength); }

struct MathOp {
    enum class Kind : uint8_t {
        Push,  // a% + b px
        Add,   // sum of the last two values
        Scale, // last value times a
        Min,   // of the last argc values
        Max,
        Hypot,
        Mod,   // of the last two values
        Rem,
        Nearest, // round() to a multiple of the last value
        Up,
        Down,
        ToZero,
        Abs,
        Sign,
    };
    Kind kind = Kind::Push;
    uint32_t argc = 0;
    float a = 0.0f, b = 0.0f;

    bool operator==(const MathOp&) const = default;
};
using MathExpr = std::vector<MathOp>; // postfix

// CSS Values 4 10.3: mod(), rem() and round() of two values
double stepped_value(MathOp::Kind kind, double a, double b);

// Counted reference to a shared expression. Three bytes, so that Length keeps its 12 bytes in every style and box.
class MathRef {
public:
    MathRef() = default;
    explicit MathRef(MathExpr expr);
    MathRef(const MathRef& o) { set(o.id()); if (*this) retain(); }
    MathRef(MathRef&& o) noexcept { set(o.id()); o.set(0); }
    ~MathRef() { if (*this) release(); }
    MathRef& operator=(const MathRef& other) noexcept {
        const uint32_t next = other.id();
        if (id() == next) return *this;
        if (*this) release();
        set(next);
        if (*this) retain();
        return *this;
    }
    MathRef& operator=(MathRef&& other) noexcept {
        if (this != &other) {
            if (*this) release();
            set(other.id());
            other.set(0);
        }
        return *this;
    }
    explicit operator bool() const { return id() != 0; }
    float eval(float percent_base) const;
    const MathExpr& expr() const;
    bool operator==(const MathRef& o) const;

    static size_t live(); // expressions in use

private:
    uint32_t id() const { return _id[0] | (static_cast<uint32_t>(_id[1]) << 8) | (static_cast<uint32_t>(_id[2]) << 16); }
    void set(uint32_t v) {
        _id[0] = static_cast<uint8_t>(v);
        _id[1] = static_cast<uint8_t>(v >> 8);
        _id[2] = static_cast<uint8_t>(v >> 16);
    }
    void retain() const;
    void release() const;

    uint8_t _id[3] = {0, 0, 0};
};

} // namespace brwsr
