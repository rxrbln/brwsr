// NIST P-384 (secp384r1) ECDSA signature verification (FIPS 186-4 / SEC 1), freestanding without 128-bit arithmetic
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/endian.h"

#include <stddef.h>
#include <stdint.h>

namespace brwsr {

constexpr size_t kP384Coord = 48;
constexpr size_t kP384PubXY = 96; // X(48) || Y(48) big-endian
constexpr size_t kP384Pub   = 97; // uncompressed 0x04 || X(48) || Y(48)

namespace p384_detail {

// Prime p = 2^384 - 2^128 - 2^96 + 2^32 - 1 (12 x 32-bit little-endian limbs)
static constexpr uint32_t kP[12] = {
    0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0xFFFFFFFFu,
    0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
};
// p - 2 for Fermat modular inversion a^(p-2) mod p
static constexpr uint32_t kPm2[12] = {
    0xFFFFFFFDu, 0x00000000u, 0x00000000u, 0xFFFFFFFFu,
    0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
};
// Curve order n
static constexpr uint32_t kN[12] = {
    0xCCC52973u, 0xECEC196Au, 0x48B0A77Au, 0x581A0DB2u,
    0xF4372DDFu, 0xC7634D81u, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
};
// n - 2 for Fermat scalar inversion s^(n-2) mod n
static constexpr uint32_t kNm2[12] = {
    0xCCC52971u, 0xECEC196Au, 0x48B0A77Au, 0x581A0DB2u,
    0xF4372DDFu, 0xC7634D81u, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
};
// Curve constant b (y^2 = x^3 - 3x + b mod p)
static constexpr uint32_t kB[12] = {
    0xD3EC2AEFu, 0x2A85C8EDu, 0x8A2ED19Du, 0xC656398Du,
    0x5013875Au, 0x0314088Fu, 0xFE814112u, 0x181D9C6Eu,
    0xE3F82D19u, 0x988E056Bu, 0xE23EE7E4u, 0xB3312FA7u,
};
// Generator G = (Gx, Gy)
static constexpr uint32_t kGx[12] = {
    0x72760AB7u, 0x3A545E38u, 0xBF55296Cu, 0x5502F25Du,
    0x82542A38u, 0x59F741E0u, 0x8BA79B98u, 0x6E1D3B62u,
    0xF320AD74u, 0x8EB1C71Eu, 0xBE8B0537u, 0xAA87CA22u,
};
static constexpr uint32_t kGy[12] = {
    0x90EA0E5Fu, 0x7A431D7Cu, 0x1D7E819Du, 0x0A60B1CEu,
    0xB5F0B8C0u, 0xE9DA3113u, 0x289A147Cu, 0xF8F41DBDu,
    0x9292DC29u, 0x5D9E98BFu, 0x96262C6Fu, 0x3617DE4Au,
};
// Montgomery constants for scalar arithmetic mod n (R = 2^384)
static constexpr uint32_t kN0Inv = 0xE88FDC45u; // -n[0]^(-1) mod 2^32
static constexpr uint32_t kNR2[12] = {          // R^2 mod n
    0x19B409A9u, 0x2D319B24u, 0xDF1AA419u, 0xFF3D81E5u,
    0xFCB82947u, 0xBC3E483Au, 0x4AAB1CC5u, 0xD40D4917u,
    0x28266895u, 0x3FB05B7Au, 0x2B39BF21u, 0x0C84EE01u,
};

struct Fe {
    uint32_t v[12]{};
};

inline bool u384_is_zero(const uint32_t a[12]) {
    uint32_t d = 0;
    for (int i = 0; i < 12; ++i) d |= a[i];
    return d == 0u;
}

inline bool fe_is_zero(const Fe& a) { return u384_is_zero(a.v); }

inline int u384_cmp(const uint32_t a[12], const uint32_t b[12]) {
    for (int i = 11; i >= 0; --i) {
        if (a[i] < b[i]) return -1;
        if (a[i] > b[i]) return 1;
    }
    return 0;
}

inline void u384_from_be(uint32_t out[12], const uint8_t b[48]) {
    for (int i = 0; i < 12; ++i) out[11 - i] = abi::rd_be32(b + i * 4);
}

inline void fe_from_be(Fe& out, const uint8_t b[48]) { u384_from_be(out.v, b); }

inline uint32_t u384_add(uint32_t r[12], const uint32_t a[12], const uint32_t b[12]) {
    uint64_t c = 0;
    for (int i = 0; i < 12; ++i) {
        c += static_cast<uint64_t>(a[i]) + b[i];
        r[i] = static_cast<uint32_t>(c);
        c >>= 32;
    }
    return static_cast<uint32_t>(c);
}

inline uint32_t u384_sub(uint32_t r[12], const uint32_t a[12], const uint32_t b[12]) {
    int64_t c = 0;
    for (int i = 0; i < 12; ++i) {
        c += static_cast<int64_t>(a[i]) - static_cast<int64_t>(b[i]);
        r[i] = static_cast<uint32_t>(c);
        c >>= 32;
    }
    return static_cast<uint32_t>(c != 0 ? 1u : 0u);
}

inline Fe fe_add(const Fe& a, const Fe& b) {
    Fe s{};
    const uint32_t c = u384_add(s.v, a.v, b.v);
    if (c != 0u || u384_cmp(s.v, kP) >= 0) (void)u384_sub(s.v, s.v, kP);
    return s;
}

inline Fe fe_sub(const Fe& a, const Fe& b) {
    Fe d{};
    if (u384_sub(d.v, a.v, b.v) != 0u) (void)u384_add(d.v, d.v, kP);
    return d;
}

// Fast NIST P-384 Solinas reduction of a 768-bit product c[0..23] modulo p.
// Uses 2^384 == 2^128 + 2^96 - 2^32 + 1 (mod p) (FIPS 186-4 D.2.4).
inline Fe fe_reduce(const uint32_t c[24]) {
    const int64_t c12 = c[12], c13 = c[13], c14 = c[14], c15 = c[15];
    const int64_t c16 = c[16], c17 = c[17], c18 = c[18], c19 = c[19];
    const int64_t c20 = c[20], c21 = c[21], c22 = c[22], c23 = c[23];

    int64_t acc[12];
    acc[0]  = static_cast<int64_t>(c[0])  + c12 + c20 + c21 - c23;
    acc[1]  = static_cast<int64_t>(c[1])  - c12 + c13 - c20 + c22 + c23;
    acc[2]  = static_cast<int64_t>(c[2])  - c13 + c14 - c21 + c23;
    acc[3]  = static_cast<int64_t>(c[3])  + c12 - c14 + c15 + c20 + c21 - c22 - c23;
    acc[4]  = static_cast<int64_t>(c[4])  + c12 + c13 - c15 + c16 + c20 + 2 * c21 + c22 - 2 * c23;
    acc[5]  = static_cast<int64_t>(c[5])  + c13 + c14 - c16 + c17 + c21 + 2 * c22 + c23;
    acc[6]  = static_cast<int64_t>(c[6])  + c14 + c15 - c17 + c18 + c22 + 2 * c23;
    acc[7]  = static_cast<int64_t>(c[7])  + c15 + c16 - c18 + c19 + c23;
    acc[8]  = static_cast<int64_t>(c[8])  + c16 + c17 - c19 + c20;
    acc[9]  = static_cast<int64_t>(c[9])  + c17 + c18 - c20 + c21;
    acc[10] = static_cast<int64_t>(c[10]) + c18 + c19 - c21 + c22;
    acc[11] = static_cast<int64_t>(c[11]) + c19 + c20 - c22 + c23;

    int64_t carry = 0;
    for (int i = 0; i < 12; ++i) {
        acc[i] += carry;
        carry = acc[i] >> 32;
        acc[i] &= 0xFFFFFFFFLL;
    }
    // Fold top signed carry using 2^384 == 2^128 + 2^96 - 2^32 + 1 (mod p).
    // Initial carry is in [-1, 3]; two passes guarantee carry == 0.
    for (int pass = 0; pass < 3 && carry != 0; ++pass) {
        const int64_t k = carry;
        carry = 0;
        acc[0] += k;
        acc[1] -= k;
        acc[3] += k;
        acc[4] += k;
        for (int i = 0; i < 12; ++i) {
            acc[i] += carry;
            carry = acc[i] >> 32;
            acc[i] &= 0xFFFFFFFFLL;
        }
    }

    Fe r{};
    for (int i = 0; i < 12; ++i) r.v[i] = static_cast<uint32_t>(acc[i]);
    if (u384_cmp(r.v, kP) >= 0) (void)u384_sub(r.v, r.v, kP);
    return r;
}

inline Fe fe_mul(const Fe& a, const Fe& b) {
    uint32_t c[24]{};
    for (int i = 0; i < 12; ++i) {
        uint64_t carry = 0;
        const uint64_t ai = a.v[i];
        for (int j = 0; j < 12; ++j) {
            carry += ai * b.v[j] + c[i + j];
            c[i + j] = static_cast<uint32_t>(carry);
            carry >>= 32;
        }
        c[i + 12] = static_cast<uint32_t>(carry);
    }
    return fe_reduce(c);
}

inline Fe fe_sqr(const Fe& a) { return fe_mul(a, a); }

// Modular inverse a^(p-2) mod p via binary square-and-multiply.
inline Fe fe_inv(const Fe& a) {
    Fe r{};
    r.v[0] = 1u;
    for (int i = 383; i >= 0; --i) {
        r = fe_sqr(r);
        if ((kPm2[i >> 5] >> (i & 31)) & 1u) r = fe_mul(r, a);
    }
    return r;
}

// CIOS Montgomery multiplication modulo curve order n: r = a * b * R^(-1) mod n (R = 2^384).
inline void sc_mont_mul(uint32_t r[12], const uint32_t a[12], const uint32_t b[12]) {
    uint32_t t[14]{};
    for (int i = 0; i < 12; ++i) {
        uint64_t carry = 0;
        const uint64_t ai = a[i];
        for (int j = 0; j < 12; ++j) {
            carry += static_cast<uint64_t>(t[j]) + ai * b[j];
            t[j] = static_cast<uint32_t>(carry);
            carry >>= 32;
        }
        carry += t[12];
        t[12] = static_cast<uint32_t>(carry);
        t[13] = static_cast<uint32_t>(carry >> 32);

        const uint32_t m = t[0] * kN0Inv;
        carry = static_cast<uint64_t>(t[0]) + static_cast<uint64_t>(m) * kN[0];
        carry >>= 32;
        for (int j = 1; j < 12; ++j) {
            carry += static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(m) * kN[j];
            t[j - 1] = static_cast<uint32_t>(carry);
            carry >>= 32;
        }
        carry += t[12];
        t[11] = static_cast<uint32_t>(carry);
        t[12] = t[13] + static_cast<uint32_t>(carry >> 32);
        t[13] = 0u;
    }
    if (t[12] != 0u || u384_cmp(t, kN) >= 0) (void)u384_sub(t, t, kN);
    for (int i = 0; i < 12; ++i) r[i] = t[i];
}

// Compute s^(-1) * R mod n (Montgomery form) via s^(n-2) mod n.
inline void sc_inv_mont(uint32_t out_m[12], const uint32_t s[12]) {
    uint32_t one[12]{};
    one[0] = 1u;
    uint32_t s_m[12]{};
    sc_mont_mul(s_m, s, kNR2);
    sc_mont_mul(out_m, one, kNR2);
    for (int i = 383; i >= 0; --i) {
        sc_mont_mul(out_m, out_m, out_m);
        if ((kNm2[i >> 5] >> (i & 31)) & 1u) sc_mont_mul(out_m, out_m, s_m);
    }
}

// Jacobian coordinates (X, Y, Z) representing affine (X/Z^2, Y/Z^3); Z=0 is point at infinity.
struct Jac {
    Fe x{}, y{}, z{};
};

inline Jac jac_double(const Jac& p) {
    if (fe_is_zero(p.z) || fe_is_zero(p.y)) return Jac{};
    // a = -3 mod p: M = 3*(X - Z^2)*(X + Z^2)
    const Fe z2 = fe_sqr(p.z);
    const Fe d = fe_mul(fe_sub(p.x, z2), fe_add(p.x, z2));
    const Fe m = fe_add(fe_add(d, d), d);
    const Fe y2 = fe_sqr(p.y);
    const Fe xy2 = fe_mul(p.x, y2);
    const Fe s = fe_add(fe_add(xy2, xy2), fe_add(xy2, xy2)); // 4*X*Y^2
    const Fe x3 = fe_sub(fe_sqr(m), fe_add(s, s));
    const Fe y4 = fe_sqr(y2);
    const Fe y4_2 = fe_add(y4, y4);
    const Fe y4_4 = fe_add(y4_2, y4_2);
    const Fe y4_8 = fe_add(y4_4, y4_4);
    const Fe y3 = fe_sub(fe_mul(m, fe_sub(s, x3)), y4_8);
    const Fe yz = fe_mul(p.y, p.z);
    return Jac{x3, y3, fe_add(yz, yz)};
}

inline Jac jac_add(const Jac& p, const Jac& q) {
    if (fe_is_zero(p.z)) return q;
    if (fe_is_zero(q.z)) return p;
    const Fe z1z1 = fe_sqr(p.z);
    const Fe z2z2 = fe_sqr(q.z);
    const Fe u1 = fe_mul(p.x, z2z2);
    const Fe u2 = fe_mul(q.x, z1z1);
    const Fe s1 = fe_mul(p.y, fe_mul(q.z, z2z2));
    const Fe s2 = fe_mul(q.y, fe_mul(p.z, z1z1));
    const Fe h = fe_sub(u2, u1);
    const Fe r = fe_sub(s2, s1);
    if (fe_is_zero(h)) {
        if (fe_is_zero(r)) return jac_double(p);
        return Jac{};
    }
    const Fe hh = fe_sqr(h);
    const Fe hhh = fe_mul(h, hh);
    const Fe v = fe_mul(u1, hh);
    const Fe x3 = fe_sub(fe_sub(fe_sqr(r), hhh), fe_add(v, v));
    const Fe y3 = fe_sub(fe_mul(r, fe_sub(v, x3)), fe_mul(s1, hhh));
    const Fe z3 = fe_mul(fe_mul(p.z, q.z), h);
    return Jac{x3, y3, z3};
}

// Simultaneous multi-scalar multiplication u1*g + u2*q (Shamir's trick; public inputs only).
inline Jac jac_mul_add(const Jac& g, const uint32_t u1[12], const Jac& q, const uint32_t u2[12]) {
    const Jac gq = jac_add(g, q);
    Jac acc{};
    for (int i = 383; i >= 0; --i) {
        acc = jac_double(acc);
        const uint32_t b1 = (u1[i >> 5] >> (i & 31)) & 1u;
        const uint32_t b2 = (u2[i >> 5] >> (i & 31)) & 1u;
        if (b1 && b2) acc = jac_add(acc, gq);
        else if (b1)  acc = jac_add(acc, g);
        else if (b2)  acc = jac_add(acc, q);
    }
    return acc;
}

inline bool on_curve(const Fe& x, const Fe& y) {
    if (u384_cmp(x.v, kP) >= 0 || u384_cmp(y.v, kP) >= 0) return false;
    if (fe_is_zero(x) && fe_is_zero(y)) return false;
    const Fe y2 = fe_sqr(y);
    const Fe x3 = fe_mul(fe_sqr(x), x);
    const Fe three_x = fe_add(fe_add(x, x), x);
    Fe b{};
    for (int i = 0; i < 12; ++i) b.v[i] = kB[i];
    const Fe rhs = fe_add(fe_sub(x3, three_x), b);
    return u384_cmp(y2.v, rhs.v) == 0;
}

} // namespace p384_detail

// Verify a raw P-384 ECDSA signature (r_be, s_be) over 48-byte hash integer msg_hash
// against uncompressed affine public key pub_xy = X(48) || Y(48) (FIPS 186-4).
inline bool ecdsa_p384_verify(const uint8_t pub_xy[96], const uint8_t msg_hash[48],
                              const uint8_t r_be[48], const uint8_t s_be[48]) {
    using namespace p384_detail;
    if (!pub_xy || !msg_hash || !r_be || !s_be) return false;

    uint32_t r[12]{}, s[12]{};
    u384_from_be(r, r_be);
    u384_from_be(s, s_be);
    if (u384_is_zero(r) || u384_cmp(r, kN) >= 0) return false;
    if (u384_is_zero(s) || u384_cmp(s, kN) >= 0) return false;

    Jac q{};
    fe_from_be(q.x, pub_xy);
    fe_from_be(q.y, pub_xy + 48);
    q.z.v[0] = 1u;
    if (!on_curve(q.x, q.y)) return false;

    uint32_t z[12]{};
    u384_from_be(z, msg_hash);
    if (u384_cmp(z, kN) >= 0) (void)u384_sub(z, z, kN);

    uint32_t w_m[12]{}, u1[12]{}, u2[12]{};
    sc_inv_mont(w_m, s);
    sc_mont_mul(u1, z, w_m); // z * s^(-1) mod n
    sc_mont_mul(u2, r, w_m); // r * s^(-1) mod n

    Jac g{};
    for (int i = 0; i < 12; ++i) {
        g.x.v[i] = kGx[i];
        g.y.v[i] = kGy[i];
    }
    g.z.v[0] = 1u;

    const Jac pt = jac_mul_add(g, u1, q, u2);
    if (fe_is_zero(pt.z)) return false;

    const Fe zi = fe_inv(pt.z);
    const Fe ax = fe_mul(pt.x, fe_sqr(zi));
    uint32_t x1[12]{};
    for (int i = 0; i < 12; ++i) x1[i] = ax.v[i];
    if (u384_cmp(x1, kN) >= 0) (void)u384_sub(x1, x1, kN);
    return u384_cmp(x1, r) == 0;
}

} // namespace brwsr
