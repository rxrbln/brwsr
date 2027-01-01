// TLS 1.2 & 1.3 client over krnl crypto (X25519/P-256 + AES-128/256-GCM/ChaCha20-Poly1305 + SHA-256/384) with optional OpenSSL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/tls.h"

#include "abi/endian.h"
#include "core/str.h"
#include "net/socket.h"
#include "net/webcrypto.h"
#include "crypto/aead.h"
#include "crypto/gcm.h"
#include "crypto/hmac.h"
#if __has_include("crypto/p256.h")
#include "crypto/p256.h"
#define BRWSR_HAS_P256 1
#endif
#include "crypto/sha256.h"
#include "crypto/sha512.h"
#include "crypto/x25519.h"
#include "net/p384.h"
#include "net/public_suffix.h"
#include "net/security.h"

#include <algorithm>
#ifndef _WIN32
#include <arpa/inet.h>
#endif
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef BRWSR_KRNL
#include <mutex>
#ifndef _WIN32
#ifndef __APPLE__
#include <sys/random.h>
#else
#include <stdlib.h>
#endif
#endif
#endif

#ifdef BRWSR_HAS_OPENSSL
#include <deque>
#include <list>
#include <unordered_map>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace brwsr {

namespace {

int64_t tls_monotonic_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

bool wait_fd_cancelable(int fd, short events, const CancelToken& cancel, int64_t deadline_ms,
                        bool* out_cancelled = nullptr, bool* out_timed_out = nullptr) {
    for (;;) {
        if (cancel.is_cancelled()) {
            if (out_cancelled) *out_cancelled = true;
            return false;
        }
        int64_t rem = deadline_ms - tls_monotonic_ms();
        if (rem <= 0) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        int slice = static_cast<int>(std::min<int64_t>(rem, 50));
        auto pfd = sockets::poll_fd(fd, events);
        int pr = sockets::poll(&pfd, 1, slice);
        if (pr > 0) return true;
        if (pr < 0 && errno != EINTR) return false;
    }
}

bool read_exact_cancelable(int fd, uint8_t* dst, size_t n, const CancelToken& cancel, int64_t deadline_ms) {
    size_t got = 0;
    while (got < n) {
        if (cancel.gen != nullptr || deadline_ms > 0) {
            const int64_t eff_deadline = (deadline_ms > 0) ? deadline_ms : (tls_monotonic_ms() + 10000);
            if (!wait_fd_cancelable(fd, POLLIN, cancel, eff_deadline)) return false;
        }
        ssize_t r = sockets::recv(fd, dst + got, n - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (cancel.gen == nullptr && deadline_ms <= 0) {
                if (!wait_fd_cancelable(fd, POLLIN, cancel, tls_monotonic_ms() + 10000)) return false;
            }
            continue;
        }
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool write_all_cancelable(int fd, const uint8_t* src, size_t n, const CancelToken& cancel, int64_t deadline_ms) {
    size_t sent = 0;
    while (sent < n) {
        if (cancel.gen != nullptr || deadline_ms > 0) {
            const int64_t eff_deadline = (deadline_ms > 0) ? deadline_ms : (tls_monotonic_ms() + 10000);
            if (!wait_fd_cancelable(fd, POLLOUT, cancel, eff_deadline)) return false;
        }
        ssize_t w = sockets::send(fd, src + sent, n - sent, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (cancel.gen == nullptr && deadline_ms <= 0) {
                if (!wait_fd_cancelable(fd, POLLOUT, cancel, tls_monotonic_ms() + 10000)) return false;
            }
            continue;
        }
        if (w <= 0) return false;
        sent += static_cast<size_t>(w);
    }
    return true;
}

bool fill_random(uint8_t* out, size_t n) {
#ifdef _WIN32
    return try_webcrypto_random(out, n);
#else
    if (!out || n == 0) return true;
    size_t got = 0;
#if defined(__APPLE__)
    arc4random_buf(out, n); // no getrandom() on macOS; kernel CSPRNG, cannot fail
    return true;
#elif !defined(BRWSR_KRNL)
    while (got < n) {
        ssize_t r = ::getrandom(out + got, n - got, 0);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == ENOSYS) break; // fallback to /dev/urandom on older kernels
        return false;
    }
    if (got == n) return true;
#endif
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    while (got < n) {
        ssize_t r = ::read(fd, out + got, n - got);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);
    return got == n;
#endif
}

// ---------------------------------------------------------------------------
// Native X.509 DER Parser, BigInt RSA / ECDSA-P256 Verifier & RFC 6125 Host Check
// ---------------------------------------------------------------------------

enum class HashAlg : uint8_t {
    None = 0,
    Sha256,
    Sha384,
    Sha512,
};

size_t hash_digest_len(HashAlg alg) {
    switch (alg) {
    case HashAlg::Sha256: return 32u;
    case HashAlg::Sha384: return 48u;
    case HashAlg::Sha512: return 64u;
    default: return 0u;
    }
}

bool compute_hash(HashAlg alg, const uint8_t* data, size_t len, uint8_t out[64]) {
    const uint8_t empty = 0;
    const void* ptr = (len > 0 && data) ? static_cast<const void*>(data) : static_cast<const void*>(&empty);
    if (alg == HashAlg::Sha256) {
        crypto::Sha256().update(ptr, len).final(out);
        return true;
    }
    if (alg == HashAlg::Sha384) {
        crypto::Sha384().update(ptr, len).final(out);
        return true;
    }
    if (alg == HashAlg::Sha512) {
        crypto::Sha512().update(ptr, len).final(out);
        return true;
    }
    return false;
}

// Big-endian unsigned integer comparison & CIOS Montgomery modular exponentiation (up to 4096-bit).
constexpr size_t kMaxBigLimbs = 128u; // 128 * 32 = 4096 bits

int limbs_cmp(const uint32_t* a, const uint32_t* b, size_t n) {
    for (size_t i = n; i > 0; --i) {
        if (a[i - 1] < b[i - 1]) return -1;
        if (a[i - 1] > b[i - 1]) return 1;
    }
    return 0;
}

uint32_t limbs_sub(uint32_t* r, const uint32_t* a, const uint32_t* b, size_t n) {
    uint64_t borrow = 0;
    for (size_t i = 0; i < n; ++i) {
        uint64_t av = a[i];
        uint64_t bv = static_cast<uint64_t>(b[i]) + borrow;
        if (av >= bv) {
            r[i] = static_cast<uint32_t>(av - bv);
            borrow = 0;
        } else {
            r[i] = static_cast<uint32_t>((1ULL << 32) + av - bv);
            borrow = 1;
        }
    }
    return static_cast<uint32_t>(borrow);
}

void limbs_from_be(uint32_t* out, size_t nlimbs, const uint8_t* be, size_t be_len) {
    std::memset(out, 0, nlimbs * sizeof(uint32_t));
    for (size_t i = 0; i < be_len; ++i) {
        const size_t rev = be_len - 1u - i;
        const size_t limb = rev / 4u;
        const size_t shift = (rev % 4u) * 8u;
        if (limb < nlimbs) {
            out[limb] |= static_cast<uint32_t>(be[i]) << shift;
        }
    }
}

void limbs_to_be(uint8_t* out, size_t out_len, const uint32_t* a, size_t nlimbs) {
    std::memset(out, 0, out_len);
    for (size_t i = 0; i < out_len; ++i) {
        const size_t rev = out_len - 1u - i;
        const size_t limb = rev / 4u;
        const size_t shift = (rev % 4u) * 8u;
        out[i] = (limb < nlimbs) ? static_cast<uint8_t>((a[limb] >> shift) & 0xFFu) : 0u;
    }
}

uint32_t mont_n0_inv(uint32_t n0) {
    uint32_t inv = 1u;
    for (int i = 0; i < 5; ++i) inv *= (2u - n0 * inv);
    return 0u - inv;
}

void mont_mul(uint32_t* r, const uint32_t* a, const uint32_t* b,
              const uint32_t* mod, uint32_t n0_inv, size_t n) {
    uint32_t t[kMaxBigLimbs + 2]{};
    for (size_t i = 0; i < n; ++i) {
        uint64_t carry = 0;
        const uint64_t ai = a[i];
        for (size_t j = 0; j < n; ++j) {
            carry += static_cast<uint64_t>(t[j]) + ai * b[j];
            t[j] = static_cast<uint32_t>(carry);
            carry >>= 32;
        }
        carry += t[n];
        t[n] = static_cast<uint32_t>(carry);
        t[n + 1] = static_cast<uint32_t>(carry >> 32);

        const uint32_t m = t[0] * n0_inv;
        carry = static_cast<uint64_t>(t[0]) + static_cast<uint64_t>(m) * mod[0];
        carry >>= 32;
        for (size_t j = 1; j < n; ++j) {
            carry += static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(m) * mod[j];
            t[j - 1] = static_cast<uint32_t>(carry);
            carry >>= 32;
        }
        carry += t[n];
        t[n - 1] = static_cast<uint32_t>(carry);
        t[n] = t[n + 1] + static_cast<uint32_t>(carry >> 32);
    }
    if (t[n] != 0u || limbs_cmp(t, mod, n) >= 0) {
        limbs_sub(t, t, mod, n);
    }
    std::memcpy(r, t, n * sizeof(uint32_t));
}

void mont_compute_r2(uint32_t* r2, const uint32_t* mod, size_t n) {
    std::memset(r2, 0, n * sizeof(uint32_t));
    r2[0] = 1u;
    const size_t total_bits = n * 64u;
    for (size_t step = 0; step < total_bits; ++step) {
        uint64_t carry = 0;
        for (size_t i = 0; i < n; ++i) {
            carry += static_cast<uint64_t>(r2[i]) << 1;
            r2[i] = static_cast<uint32_t>(carry);
            carry >>= 32;
        }
        if (carry != 0u || limbs_cmp(r2, mod, n) >= 0) {
            limbs_sub(r2, r2, mod, n);
        }
    }
}

bool rsa_mod_exp(const uint8_t* base_be, size_t base_len,
                 const uint8_t* exp_be, size_t exp_len,
                 const uint8_t* mod_be, size_t mod_len,
                 std::vector<uint8_t>& out_be) {
    if (!base_be || !exp_be || !mod_be || mod_len == 0 || mod_len > 512u || exp_len == 0) return false;
    if ((mod_be[mod_len - 1] & 1u) == 0u) return false; // modulus must be odd
    if (base_len > mod_len) {
        // Reject leading non-zero bytes exceeding modulus width
        for (size_t i = 0; i < base_len - mod_len; ++i) {
            if (base_be[i] != 0u) return false;
        }
        base_be += (base_len - mod_len);
        base_len = mod_len;
    }

    const size_t n = (mod_len + 3u) / 4u;
    if (n == 0 || n > kMaxBigLimbs) return false;

    uint32_t mod[kMaxBigLimbs]{};
    uint32_t base[kMaxBigLimbs]{};
    limbs_from_be(mod, n, mod_be, mod_len);
    limbs_from_be(base, n, base_be, base_len);
    if (limbs_cmp(base, mod, n) >= 0) return false; // RFC 8017: signature integer must be < n

    const uint32_t n0_inv = mont_n0_inv(mod[0]);
    uint32_t r2[kMaxBigLimbs]{};
    mont_compute_r2(r2, mod, n);

    uint32_t one[kMaxBigLimbs]{};
    one[0] = 1u;

    uint32_t base_m[kMaxBigLimbs]{};
    uint32_t acc_m[kMaxBigLimbs]{};
    mont_mul(base_m, base, r2, mod, n0_inv, n);
    mont_mul(acc_m, one, r2, mod, n0_inv, n);

    bool started = false;
    for (size_t byte_i = 0; byte_i < exp_len; ++byte_i) {
        const uint8_t eb = exp_be[byte_i];
        for (int bit = 7; bit >= 0; --bit) {
            const bool bset = ((eb >> bit) & 1u) != 0u;
            if (!started) {
                if (!bset) continue;
                started = true;
                std::memcpy(acc_m, base_m, n * sizeof(uint32_t));
                continue;
            }
            mont_mul(acc_m, acc_m, acc_m, mod, n0_inv, n);
            if (bset) mont_mul(acc_m, acc_m, base_m, mod, n0_inv, n);
        }
    }
    if (!started) return false;

    uint32_t res[kMaxBigLimbs]{};
    mont_mul(res, acc_m, one, mod, n0_inv, n);
    out_be.resize(mod_len);
    limbs_to_be(out_be.data(), mod_len, res, n);
    return true;
}

bool rsa_pkcs1_verify(const std::vector<uint8_t>& n_be, const std::vector<uint8_t>& e_be,
                      HashAlg alg, const uint8_t* msg, size_t msg_len,
                      const uint8_t* sig, size_t sig_len) {
    if (n_be.size() < 128u || sig_len != n_be.size()) return false;
    uint8_t digest[64]{};
    const size_t hlen = hash_digest_len(alg);
    if (hlen == 0 || !compute_hash(alg, msg, msg_len, digest)) return false;

    std::vector<uint8_t> em;
    if (!rsa_mod_exp(sig, sig_len, e_be.data(), e_be.size(), n_be.data(), n_be.size(), em)) return false;

    static constexpr uint8_t kPrefixSha256[19] = {
        0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20,
    };
    static constexpr uint8_t kPrefixSha384[19] = {
        0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04, 0x30,
    };
    static constexpr uint8_t kPrefixSha512[19] = {
        0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40,
    };
    const uint8_t* pfx = (alg == HashAlg::Sha256) ? kPrefixSha256
                       : (alg == HashAlg::Sha384) ? kPrefixSha384 : kPrefixSha512;
    const size_t t_len = 19u + hlen;
    if (em.size() < t_len + 11u) return false;

    // RFC 8017 §9.2: 0x00 || 0x01 || PS (>=8 bytes of 0xFF) || 0x00 || DigestInfo
    uint8_t diff = static_cast<uint8_t>(em[0] ^ 0x00u) | static_cast<uint8_t>(em[1] ^ 0x01u);
    const size_t ps_end = em.size() - t_len - 1u;
    for (size_t i = 2u; i < ps_end; ++i) diff |= static_cast<uint8_t>(em[i] ^ 0xFFu);
    diff |= em[ps_end];
    for (size_t i = 0; i < 19u; ++i) diff |= static_cast<uint8_t>(em[ps_end + 1u + i] ^ pfx[i]);
    for (size_t i = 0; i < hlen; ++i) diff |= static_cast<uint8_t>(em[ps_end + 20u + i] ^ digest[i]);
    return diff == 0u;
}

bool mgf1(HashAlg alg, const uint8_t* seed, size_t seed_len, uint8_t* mask, size_t mask_len) {
    const size_t hlen = hash_digest_len(alg);
    if (hlen == 0) return false;
    std::vector<uint8_t> buf(seed_len + 4u);
    if (seed_len) std::memcpy(buf.data(), seed, seed_len);
    uint8_t h[64]{};
    size_t pos = 0;
    for (uint32_t ctr = 0; pos < mask_len; ++ctr) {
        abi::wr_be32(buf.data() + seed_len, ctr);
        if (!compute_hash(alg, buf.data(), buf.size(), h)) return false;
        const size_t take = std::min(hlen, mask_len - pos);
        std::memcpy(mask + pos, h, take);
        pos += take;
    }
    return true;
}

bool rsa_pss_verify(const std::vector<uint8_t>& n_be, const std::vector<uint8_t>& e_be,
                    HashAlg alg, size_t salt_len, const uint8_t* msg, size_t msg_len,
                    const uint8_t* sig, size_t sig_len) {
    if (n_be.size() < 128u || sig_len != n_be.size()) return false;
    const size_t hlen = hash_digest_len(alg);
    if (hlen == 0) return false;

    uint8_t m_hash[64]{};
    if (!compute_hash(alg, msg, msg_len, m_hash)) return false;

    // Determine exact modulus bit length (n_be has no leading zero byte).
    size_t top_bits = 0;
    uint8_t msb = n_be[0];
    while (msb > 0) { ++top_bits; msb >>= 1; }
    const size_t mod_bits = (n_be.size() - 1u) * 8u + top_bits;
    if (mod_bits < 1024u) return false;
    const size_t em_bits = mod_bits - 1u;
    const size_t em_len = (em_bits + 7u) / 8u;
    if (em_len < hlen + salt_len + 2u) return false;

    std::vector<uint8_t> em_full;
    if (!rsa_mod_exp(sig, sig_len, e_be.data(), e_be.size(), n_be.data(), n_be.size(), em_full)) return false;
    size_t off = 0;
    if (em_len < em_full.size()) {
        for (size_t i = 0; i < em_full.size() - em_len; ++i) {
            if (em_full[i] != 0u) return false;
        }
        off = em_full.size() - em_len;
    }
    const uint8_t* em = em_full.data() + off;
    if (em[em_len - 1u] != 0xBCu) return false;

    const size_t unused_bits = 8u * em_len - em_bits;
    const uint8_t top_mask = unused_bits ? static_cast<uint8_t>(0xFFu << (8u - unused_bits)) : 0u;
    if ((em[0] & top_mask) != 0u) return false;

    const size_t db_len = em_len - hlen - 1u;
    const uint8_t* h_ptr = em + db_len;
    std::vector<uint8_t> db(db_len);
    if (!mgf1(alg, h_ptr, hlen, db.data(), db_len)) return false;
    for (size_t i = 0; i < db_len; ++i) db[i] ^= em[i];
    db[0] &= static_cast<uint8_t>(~top_mask);

    const size_t sep_idx = db_len - salt_len - 1u;
    for (size_t i = 0; i < sep_idx; ++i) {
        if (db[i] != 0x00u) return false;
    }
    if (db[sep_idx] != 0x01u) return false;

    std::vector<uint8_t> m_prime(8u + hlen + salt_len, 0u);
    std::memcpy(m_prime.data() + 8u, m_hash, hlen);
    if (salt_len > 0) std::memcpy(m_prime.data() + 8u + hlen, db.data() + sep_idx + 1u, salt_len);

    uint8_t h_prime[64]{};
    if (!compute_hash(alg, m_prime.data(), m_prime.size(), h_prime)) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < hlen; ++i) diff |= static_cast<uint8_t>(h_prime[i] ^ h_ptr[i]);
    return diff == 0u;
}

// Strict ASN.1 DER reader (rejects indefinite lengths, non-minimal lengths, and overflows).
struct DerSlice {
    const uint8_t* p = nullptr;
    const uint8_t* end = nullptr;
    bool empty() const { return p >= end; }
    size_t rem() const { return (p < end) ? static_cast<size_t>(end - p) : 0u; }
};

bool der_read_tlv(DerSlice& s, uint8_t& tag, DerSlice& val, DerSlice* whole = nullptr) {
    if (s.rem() < 2u) return false;
    const uint8_t* start = s.p;
    tag = *s.p++;
    if ((tag & 0x1Fu) == 0x1Fu) return false; // high-tag-number form unused in X.509
    uint8_t lb = *s.p++;
    size_t len = 0;
    if ((lb & 0x80u) == 0u) {
        len = lb;
    } else {
        const size_t nbytes = lb & 0x7Fu;
        if (nbytes == 0 || nbytes > 4u || s.rem() < nbytes) return false;
        if (s.p[0] == 0u) return false; // DER requires minimal length encoding
        for (size_t i = 0; i < nbytes; ++i) len = (len << 8) | *s.p++;
        if (len < 128u) return false; // DER requires short form for < 128
    }
    if (len > s.rem()) return false;
    val.p = s.p;
    val.end = s.p + len;
    s.p += len;
    if (whole) {
        whole->p = start;
        whole->end = s.p;
    }
    return true;
}

bool der_read_unsigned_int(DerSlice& s, std::vector<uint8_t>& out_be) {
    uint8_t tag = 0;
    DerSlice v;
    if (!der_read_tlv(s, tag, v) || tag != 0x02u || v.empty()) return false;
    if ((v.p[0] & 0x80u) != 0u) return false; // negative integer
    // DER canonical check: leading 0x00 only allowed when next byte has MSB set
    if (v.rem() > 1u && v.p[0] == 0x00u) {
        if ((v.p[1] & 0x80u) == 0u) return false;
        ++v.p;
    }
    out_be.assign(v.p, v.end);
    return !out_be.empty();
}

#ifdef BRWSR_HAS_P256
bool ecdsa_p256_verify(const uint8_t pub65[crypto::kP256Pub], HashAlg alg,
                       const uint8_t* msg, size_t msg_len,
                       const uint8_t* sig_der, size_t sig_der_len) {
    using namespace crypto::p256_detail;
    if (!pub65 || pub65[0] != 0x04u || !sig_der || sig_der_len < 8u) return false;
    if (alg != HashAlg::Sha256 && alg != HashAlg::Sha384 && alg != HashAlg::Sha512) return false;

    DerSlice s{sig_der, sig_der + sig_der_len};
    uint8_t tag = 0;
    DerSlice seq;
    if (!der_read_tlv(s, tag, seq) || tag != 0x30u || !s.empty()) return false;
    std::vector<uint8_t> r_be, s_be;
    if (!der_read_unsigned_int(seq, r_be) || !der_read_unsigned_int(seq, s_be) || !seq.empty()) return false;
    if (r_be.size() > 32u || s_be.size() > 32u) return false;

    uint32_t r[8]{}, sv[8]{};
    limbs_from_be(r, 8, r_be.data(), r_be.size());
    limbs_from_be(sv, 8, s_be.data(), s_be.size());

    auto is_zero_8 = [](const uint32_t a[8]) {
        uint32_t d = 0;
        for (int i = 0; i < 8; ++i) d |= a[i];
        return d == 0u;
    };
    if (is_zero_8(r) || fe_cmp(r, kN) >= 0) return false;
    if (is_zero_8(sv) || fe_cmp(sv, kN) >= 0) return false;

    Jac q{};
    fe_from_be(q.x, pub65 + 1);
    fe_from_be(q.y, pub65 + 33);
    q.z.v[0] = 1u;
    if (!on_curve(q.x, q.y)) return false;

    uint8_t digest[64]{};
    if (!compute_hash(alg, msg, msg_len, digest)) return false;
    // FIPS 186-4: leftmost 256 bits of hash, reduced mod n
    uint32_t z[8]{};
    limbs_from_be(z, 8, digest, 32u);
    if (fe_cmp(z, kN) >= 0) (void)u256_sub(z, z, kN);

    // Modular arithmetic mod kN using our CIOS Montgomery multiplier (kN[0] is odd!)
    const uint32_t n0_inv = mont_n0_inv(kN[0]);
    uint32_t r2[8]{};
    mont_compute_r2(r2, kN, 8);
    uint32_t one[8]{};
    one[0] = 1u;

    // s_inv = s^(n-2) mod n
    static constexpr uint32_t kNm2[8] = {
        0xFC63254Fu, 0xF3B9CAC2u, 0xA7179E84u, 0xBCE6FAADu,
        0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu,
    };
    uint32_t s_m[8]{}, inv_m[8]{};
    mont_mul(s_m, sv, r2, kN, n0_inv, 8);
    mont_mul(inv_m, one, r2, kN, n0_inv, 8);
    for (int i = 255; i >= 0; --i) {
        mont_mul(inv_m, inv_m, inv_m, kN, n0_inv, 8);
        if ((kNm2[i >> 5] >> (i & 31)) & 1u) {
            mont_mul(inv_m, inv_m, s_m, kN, n0_inv, 8);
        }
    }
    uint32_t s_inv[8]{};
    mont_mul(s_inv, inv_m, one, kN, n0_inv, 8);

    // u1 = z * s_inv mod n, u2 = r * s_inv mod n
    uint32_t z_m[8]{}, r_m[8]{}, u1_m[8]{}, u2_m[8]{}, u1[8]{}, u2[8]{};
    mont_mul(z_m, z, r2, kN, n0_inv, 8);
    mont_mul(r_m, r, r2, kN, n0_inv, 8);
    mont_mul(u1_m, z_m, inv_m, kN, n0_inv, 8);
    mont_mul(u2_m, r_m, inv_m, kN, n0_inv, 8);
    mont_mul(u1, u1_m, one, kN, n0_inv, 8);
    mont_mul(u2, u2_m, one, kN, n0_inv, 8);

    Jac g{};
    for (int i = 0; i < 8; ++i) {
        g.x.v[i] = kGx[i];
        g.y.v[i] = kGy[i];
    }
    g.z.v[0] = 1u;

    const Jac p1 = jac_mul(g, u1);
    const Jac p2 = jac_mul(q, u2);
    const Jac pt = jac_add(p1, p2);
    if (fe_is_zero(pt.z)) return false;

    const Fe zi = fe_inv(pt.z);
    const Fe ax = fe_mul(pt.x, fe_sqr(zi));
    uint32_t x1[8]{};
    std::memcpy(x1, ax.v, sizeof(x1));
    if (fe_cmp(x1, kN) >= 0) (void)u256_sub(x1, x1, kN);
    return fe_cmp(x1, r) == 0;
}
#endif

// Convert Gregorian civil date (UTC) to Unix epoch seconds (Howard Hinnant algorithm).
int64_t civil_to_epoch(int year, unsigned month, unsigned day, unsigned hour, unsigned min, unsigned sec) {
    if (month < 1u || month > 12u || day < 1u || day > 31u || hour > 23u || min > 59u || sec > 60u) {
        return INT64_MIN;
    }
    int y = year - (month <= 2u ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (month + (month > 2u ? static_cast<unsigned>(-3) : 9u)) + 2u) / 5u + day - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
    return days * 86400 + static_cast<int64_t>(hour) * 3600 + static_cast<int64_t>(min) * 60 + static_cast<int64_t>(sec);
}

bool der_read_x509_time(DerSlice& s, int64_t& out_epoch) {
    uint8_t tag = 0;
    DerSlice v;
    if (!der_read_tlv(s, tag, v)) return false;
    auto dec2 = [](const uint8_t* p, unsigned& out) -> bool {
        if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return false;
        out = static_cast<unsigned>((p[0] - '0') * 10 + (p[1] - '0'));
        return true;
    };
    unsigned yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    int full_year = 0;
    if (tag == 0x17u) {
        // UTCTime: YYMMDDHHMMSSZ (13 bytes)
        if (v.rem() != 13u || v.p[12] != 'Z') return false;
        if (!dec2(v.p, yr) || !dec2(v.p + 2, mo) || !dec2(v.p + 4, dy) ||
            !dec2(v.p + 6, hr) || !dec2(v.p + 8, mn) || !dec2(v.p + 10, sc)) return false;
        full_year = (yr >= 50u) ? (1900 + static_cast<int>(yr)) : (2000 + static_cast<int>(yr));
    } else if (tag == 0x18u) {
        // GeneralizedTime: YYYYMMDDHHMMSSZ (15 bytes)
        if (v.rem() != 15u || v.p[14] != 'Z') return false;
        unsigned cen = 0;
        if (!dec2(v.p, cen) || !dec2(v.p + 2, yr) || !dec2(v.p + 4, mo) || !dec2(v.p + 6, dy) ||
            !dec2(v.p + 8, hr) || !dec2(v.p + 10, mn) || !dec2(v.p + 12, sc)) return false;
        full_year = static_cast<int>(cen * 100u + yr);
    } else {
        return false;
    }
    const int64_t ep = civil_to_epoch(full_year, mo, dy, hr, mn, sc);
    if (ep == INT64_MIN) return false;
    out_epoch = ep;
    return true;
}

bool oid_eq(const DerSlice& oid, const uint8_t* expected, size_t expected_len) {
    return oid.rem() == expected_len && std::memcmp(oid.p, expected, expected_len) == 0;
}

enum class CertSigKind : uint8_t {
    Unknown = 0,
    RsaPkcs1Sha256,
    RsaPkcs1Sha384,
    RsaPkcs1Sha512,
    RsaPss,
    EcdsaSha256,
    EcdsaSha384,
    EcdsaSha512,
};

struct CertSigAlg {
    CertSigKind kind = CertSigKind::Unknown;
    HashAlg pss_hash = HashAlg::Sha256;
    size_t pss_salt_len = 32u;
};

bool parse_alg_identifier(DerSlice& s, CertSigAlg& out) {
    out = CertSigAlg{};
    uint8_t tag = 0;
    DerSlice seq, oid;
    if (!der_read_tlv(s, tag, seq) || tag != 0x30u) return false;
    if (!der_read_tlv(seq, tag, oid) || tag != 0x06u) return false;

    static constexpr uint8_t kOidRsaSha256[]   = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0b};
    static constexpr uint8_t kOidRsaSha384[]   = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0c};
    static constexpr uint8_t kOidRsaSha512[]   = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0d};
    static constexpr uint8_t kOidRsaPss[]      = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0a};
    static constexpr uint8_t kOidEcdsaSha256[] = {0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x02};
    static constexpr uint8_t kOidEcdsaSha384[] = {0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x03};
    static constexpr uint8_t kOidEcdsaSha512[] = {0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x04};
    static constexpr uint8_t kOidSha256[]      = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01};
    static constexpr uint8_t kOidSha384[]      = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02};
    static constexpr uint8_t kOidSha512[]      = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03};

    if (oid_eq(oid, kOidRsaSha256, sizeof(kOidRsaSha256))) {
        out.kind = CertSigKind::RsaPkcs1Sha256;
    } else if (oid_eq(oid, kOidRsaSha384, sizeof(kOidRsaSha384))) {
        out.kind = CertSigKind::RsaPkcs1Sha384;
    } else if (oid_eq(oid, kOidRsaSha512, sizeof(kOidRsaSha512))) {
        out.kind = CertSigKind::RsaPkcs1Sha512;
    } else if (oid_eq(oid, kOidEcdsaSha256, sizeof(kOidEcdsaSha256))) {
        out.kind = CertSigKind::EcdsaSha256;
    } else if (oid_eq(oid, kOidEcdsaSha384, sizeof(kOidEcdsaSha384))) {
        out.kind = CertSigKind::EcdsaSha384;
    } else if (oid_eq(oid, kOidEcdsaSha512, sizeof(kOidEcdsaSha512))) {
        out.kind = CertSigKind::EcdsaSha512;
    } else if (oid_eq(oid, kOidRsaPss, sizeof(kOidRsaPss))) {
        out.kind = CertSigKind::RsaPss;
        out.pss_hash = HashAlg::Sha256;
        out.pss_salt_len = 20u;
        if (!seq.empty()) {
            DerSlice pss_seq;
            if (der_read_tlv(seq, tag, pss_seq) && tag == 0x30u) {
                while (!pss_seq.empty()) {
                    uint8_t ptag = 0;
                    DerSlice pv;
                    if (!der_read_tlv(pss_seq, ptag, pv)) return false;
                    if (ptag == 0xA0u) {
                        DerSlice hseq, hoid;
                        if (der_read_tlv(pv, tag, hseq) && tag == 0x30u &&
                            der_read_tlv(hseq, tag, hoid) && tag == 0x06u) {
                            if (oid_eq(hoid, kOidSha256, sizeof(kOidSha256))) {
                                out.pss_hash = HashAlg::Sha256;
                                out.pss_salt_len = 32u;
                            } else if (oid_eq(hoid, kOidSha384, sizeof(kOidSha384))) {
                                out.pss_hash = HashAlg::Sha384;
                                out.pss_salt_len = 48u;
                            } else if (oid_eq(hoid, kOidSha512, sizeof(kOidSha512))) {
                                out.pss_hash = HashAlg::Sha512;
                                out.pss_salt_len = 64u;
                            } else {
                                out.kind = CertSigKind::Unknown;
                            }
                        }
                    } else if (ptag == 0xA2u) {
                        std::vector<uint8_t> sl;
                        if (der_read_unsigned_int(pv, sl) && sl.size() <= 2u) {
                            size_t val = 0;
                            for (uint8_t b : sl) val = (val << 8) | b;
                            out.pss_salt_len = val;
                        }
                    }
                }
            }
        }
    }
    return true;
}

struct ParsedX509 {
    enum class KeyType : uint8_t { Unknown = 0, Rsa, EcP256, EcP384 };

    std::vector<uint8_t> raw_der;
    std::vector<uint8_t> tbs_der;
    std::vector<uint8_t> issuer_der;
    std::vector<uint8_t> subject_der;
    std::vector<uint8_t> sig_value;
    CertSigAlg sig_alg;

    int version = 1; // 1, 2, or 3
    int64_t not_before = 0;
    int64_t not_after = 0;

    KeyType key_type = KeyType::Unknown;
    std::vector<uint8_t> rsa_n;
    std::vector<uint8_t> rsa_e;
    uint8_t ec_pub[97]{};

    std::string subject_cn;
    bool has_san = false;
    std::vector<std::string> san_dns;
    std::vector<std::vector<uint8_t>> san_ips;

    bool has_basic_constraints = false;
    bool is_ca = false;
    int32_t path_len_constraint = -1;

    bool has_key_usage = false;
    bool ku_key_cert_sign = false;
    bool ku_digital_signature = false;
};

void extract_cn_from_name(DerSlice name_seq, std::string& out_cn) {
    static constexpr uint8_t kOidCn[] = {0x55, 0x04, 0x03}; // 2.5.4.3
    while (!name_seq.empty()) {
        uint8_t tag = 0;
        DerSlice rdn_set;
        if (!der_read_tlv(name_seq, tag, rdn_set) || tag != 0x31u) return;
        while (!rdn_set.empty()) {
            DerSlice atv;
            if (!der_read_tlv(rdn_set, tag, atv) || tag != 0x30u) return;
            DerSlice oid, val;
            uint8_t otag = 0, vtag = 0;
            if (!der_read_tlv(atv, otag, oid) || otag != 0x06u) continue;
            if (!der_read_tlv(atv, vtag, val)) continue;
            if (oid_eq(oid, kOidCn, sizeof(kOidCn))) {
                out_cn.assign(reinterpret_cast<const char*>(val.p), val.rem());
            }
        }
    }
}

bool parse_x509_der(const uint8_t* der, size_t len, ParsedX509& out) {
    out = ParsedX509{};
    if (!der || len < 64u || len > 65536u) return false;
    out.raw_der.assign(der, der + len);

    DerSlice top{der, der + len};
    uint8_t tag = 0;
    DerSlice cert_seq;
    if (!der_read_tlv(top, tag, cert_seq) || tag != 0x30u || !top.empty()) return false;

    DerSlice tbs_val, tbs_whole;
    if (!der_read_tlv(cert_seq, tag, tbs_val, &tbs_whole) || tag != 0x30u) return false;
    out.tbs_der.assign(tbs_whole.p, tbs_whole.end);

    CertSigAlg outer_sig_alg;
    if (!parse_alg_identifier(cert_seq, outer_sig_alg)) return false;

    DerSlice sig_bs;
    if (!der_read_tlv(cert_seq, tag, sig_bs) || tag != 0x03u || sig_bs.empty() || sig_bs.p[0] != 0u) return false;
    out.sig_value.assign(sig_bs.p + 1, sig_bs.end);
    if (!cert_seq.empty()) return false;
    out.sig_alg = outer_sig_alg;

    // TBSCertificate
    DerSlice tbs = tbs_val;
    if (!tbs.empty() && tbs.p[0] == 0xA0u) {
        DerSlice ver_wrap;
        if (!der_read_tlv(tbs, tag, ver_wrap)) return false;
        std::vector<uint8_t> vb;
        if (!der_read_unsigned_int(ver_wrap, vb) || vb.size() != 1u || vb[0] > 2u || !ver_wrap.empty()) return false;
        out.version = static_cast<int>(vb[0]) + 1;
    }
    // serialNumber (allow any valid INTEGER)
    DerSlice serial;
    if (!der_read_tlv(tbs, tag, serial) || tag != 0x02u || serial.empty()) return false;

    // inner signature AlgorithmIdentifier (must match outer signatureAlgorithm)
    CertSigAlg inner_sig_alg;
    if (!parse_alg_identifier(tbs, inner_sig_alg)) return false;
    if (inner_sig_alg.kind != outer_sig_alg.kind) return false;

    // issuer Name
    DerSlice iss_val, iss_whole;
    if (!der_read_tlv(tbs, tag, iss_val, &iss_whole) || tag != 0x30u) return false;
    out.issuer_der.assign(iss_whole.p, iss_whole.end);

    // validity SEQUENCE { notBefore, notAfter }
    DerSlice val_seq;
    if (!der_read_tlv(tbs, tag, val_seq) || tag != 0x30u) return false;
    if (!der_read_x509_time(val_seq, out.not_before) ||
        !der_read_x509_time(val_seq, out.not_after) || !val_seq.empty()) return false;

    // subject Name
    DerSlice sub_val, sub_whole;
    if (!der_read_tlv(tbs, tag, sub_val, &sub_whole) || tag != 0x30u) return false;
    out.subject_der.assign(sub_whole.p, sub_whole.end);
    extract_cn_from_name(sub_val, out.subject_cn);

    // subjectPublicKeyInfo
    DerSlice spki_seq, spki_alg, spki_oid, spki_bits;
    if (!der_read_tlv(tbs, tag, spki_seq) || tag != 0x30u) return false;
    if (!der_read_tlv(spki_seq, tag, spki_alg) || tag != 0x30u) return false;
    if (!der_read_tlv(spki_alg, tag, spki_oid) || tag != 0x06u) return false;
    if (!der_read_tlv(spki_seq, tag, spki_bits) || tag != 0x03u || spki_bits.empty() || spki_bits.p[0] != 0u) return false;
    DerSlice pk_bytes{spki_bits.p + 1, spki_bits.end};

    static constexpr uint8_t kOidRsaEnc[]   = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x01};
    static constexpr uint8_t kOidEcPubKey[] = {0x2a,0x86,0x48,0xce,0x3d,0x02,0x01};
    static constexpr uint8_t kOidSecp256r1[] = {0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07};

    if (oid_eq(spki_oid, kOidRsaEnc, sizeof(kOidRsaEnc))) {
        DerSlice rsa_seq;
        if (der_read_tlv(pk_bytes, tag, rsa_seq) && tag == 0x30u && pk_bytes.empty()) {
            std::vector<uint8_t> n_be, e_be;
            if (der_read_unsigned_int(rsa_seq, n_be) && der_read_unsigned_int(rsa_seq, e_be) && rsa_seq.empty()) {
                if (n_be.size() >= 128u && n_be.size() <= 512u && (n_be.back() & 1u) != 0u &&
                    !e_be.empty() && e_be.size() <= 8u && (e_be.back() & 1u) != 0u) {
                    out.key_type = ParsedX509::KeyType::Rsa;
                    out.rsa_n = std::move(n_be);
                    out.rsa_e = std::move(e_be);
                }
            }
        }
    } else if (oid_eq(spki_oid, kOidEcPubKey, sizeof(kOidEcPubKey))) {
        DerSlice curve_oid;
        if (!spki_alg.empty() && der_read_tlv(spki_alg, tag, curve_oid) && tag == 0x06u &&
            spki_alg.empty() && pk_bytes.rem() && pk_bytes.p[0] == 0x04u) {
            static constexpr uint8_t kOidSecp384r1[] = {0x2b, 0x81, 0x04, 0x00, 0x22};
            if (oid_eq(curve_oid, kOidSecp256r1, sizeof(kOidSecp256r1)) && pk_bytes.rem() == 65u) {
                out.key_type = ParsedX509::KeyType::EcP256;
                std::memcpy(out.ec_pub, pk_bytes.p, 65u);
            } else if (oid_eq(curve_oid, kOidSecp384r1, sizeof(kOidSecp384r1)) && pk_bytes.rem() == 97u) {
                out.key_type = ParsedX509::KeyType::EcP384;
                std::memcpy(out.ec_pub, pk_bytes.p, 97u);
            }
        }
    }

    // Optional fields: issuerUniqueID [1], subjectUniqueID [2], extensions [3]
    while (!tbs.empty()) {
        uint8_t ftag = 0;
        DerSlice fv;
        if (!der_read_tlv(tbs, ftag, fv)) return false;
        if (ftag == 0xA3u) {
            DerSlice ext_list;
            if (!der_read_tlv(fv, tag, ext_list) || tag != 0x30u || !fv.empty()) return false;
            static constexpr uint8_t kOidBasicConstraints[] = {0x55, 0x1d, 0x13}; // 2.5.29.19
            static constexpr uint8_t kOidKeyUsage[]         = {0x55, 0x1d, 0x0f}; // 2.5.29.15
            static constexpr uint8_t kOidSan[]              = {0x55, 0x1d, 0x11}; // 2.5.29.17

            while (!ext_list.empty()) {
                DerSlice ext_seq, eoid, eval;
                if (!der_read_tlv(ext_list, tag, ext_seq) || tag != 0x30u) return false;
                if (!der_read_tlv(ext_seq, tag, eoid) || tag != 0x06u) return false;
                // Optional critical BOOLEAN
                if (!ext_seq.empty() && ext_seq.p[0] == 0x01u) {
                    DerSlice crit;
                    if (!der_read_tlv(ext_seq, tag, crit)) return false;
                }
                if (!der_read_tlv(ext_seq, tag, eval) || tag != 0x04u || !ext_seq.empty()) return false;

                if (oid_eq(eoid, kOidBasicConstraints, sizeof(kOidBasicConstraints))) {
                    out.has_basic_constraints = true;
                    DerSlice bc_seq;
                    if (der_read_tlv(eval, tag, bc_seq) && tag == 0x30u) {
                        if (!bc_seq.empty() && bc_seq.p[0] == 0x01u) {
                            DerSlice bval;
                            if (der_read_tlv(bc_seq, tag, bval) && bval.rem() == 1u) {
                                out.is_ca = (bval.p[0] != 0x00u);
                            }
                        }
                        if (!bc_seq.empty() && bc_seq.p[0] == 0x02u) {
                            std::vector<uint8_t> pl;
                            if (der_read_unsigned_int(bc_seq, pl) && pl.size() <= 2u) {
                                int32_t v = 0;
                                for (uint8_t b : pl) v = (v << 8) | b;
                                out.path_len_constraint = v;
                            }
                        }
                    }
                } else if (oid_eq(eoid, kOidKeyUsage, sizeof(kOidKeyUsage))) {
                    out.has_key_usage = true;
                    DerSlice ku_bs;
                    if (der_read_tlv(eval, tag, ku_bs) && tag == 0x03u && ku_bs.rem() >= 2u) {
                        const uint8_t bits0 = ku_bs.p[1];
                        out.ku_digital_signature = (bits0 & 0x80u) != 0u; // bit 0
                        out.ku_key_cert_sign     = (bits0 & 0x04u) != 0u; // bit 5
                    }
                } else if (oid_eq(eoid, kOidSan, sizeof(kOidSan))) {
                    out.has_san = true;
                    DerSlice san_seq;
                    if (der_read_tlv(eval, tag, san_seq) && tag == 0x30u) {
                        while (!san_seq.empty()) {
                            uint8_t gtag = 0;
                            DerSlice gval;
                            if (!der_read_tlv(san_seq, gtag, gval)) break;
                            if (gtag == 0x82u) { // [2] dNSName
                                out.san_dns.emplace_back(reinterpret_cast<const char*>(gval.p), gval.rem());
                            } else if (gtag == 0x87u && (gval.rem() == 4u || gval.rem() == 16u)) { // [7] iPAddress
                                out.san_ips.emplace_back(gval.p, gval.end);
                            }
                        }
                    }
                }
            }
        }
    }
    return true;
}

bool ecdsa_p384_verify_der(const uint8_t pub97[97], HashAlg alg,
                           const uint8_t* msg, size_t msg_len,
                           const uint8_t* sig_der, size_t sig_der_len) {
    if (!pub97 || pub97[0] != 0x04u || !sig_der || sig_der_len < 8u) return false;
    if (alg != HashAlg::Sha256 && alg != HashAlg::Sha384 && alg != HashAlg::Sha512) return false;

    DerSlice s{sig_der, sig_der + sig_der_len};
    uint8_t tag = 0;
    DerSlice seq;
    if (!der_read_tlv(s, tag, seq) || tag != 0x30u || !s.empty()) return false;
    std::vector<uint8_t> r_vec, s_vec;
    if (!der_read_unsigned_int(seq, r_vec) || !der_read_unsigned_int(seq, s_vec) || !seq.empty()) return false;
    if (r_vec.size() > 48u || s_vec.size() > 48u) return false;

    uint8_t r_be[48]{}, s_be[48]{};
    std::memcpy(r_be + (48u - r_vec.size()), r_vec.data(), r_vec.size());
    std::memcpy(s_be + (48u - s_vec.size()), s_vec.data(), s_vec.size());

    uint8_t digest[64]{};
    if (!compute_hash(alg, msg, msg_len, digest)) return false;

    // FIPS 186-4 §6.4: hashes shorter than 384 bits are right-aligned as big-endian integers;
    // hashes >= 384 bits are truncated to their leftmost 384 bits (48 bytes).
    uint8_t hash48[48]{};
    const size_t hlen = hash_digest_len(alg);
    if (hlen < 48u) {
        std::memcpy(hash48 + (48u - hlen), digest, hlen);
    } else {
        std::memcpy(hash48, digest, 48u);
    }
    return ecdsa_p384_verify(pub97 + 1, hash48, r_be, s_be);
}

bool verify_pub_signature(const ParsedX509& signer, const CertSigAlg& alg,
                          const uint8_t* msg, size_t msg_len,
                          const uint8_t* sig, size_t sig_len) {
    switch (alg.kind) {
    case CertSigKind::RsaPkcs1Sha256:
        return signer.key_type == ParsedX509::KeyType::Rsa &&
               rsa_pkcs1_verify(signer.rsa_n, signer.rsa_e, HashAlg::Sha256, msg, msg_len, sig, sig_len);
    case CertSigKind::RsaPkcs1Sha384:
        return signer.key_type == ParsedX509::KeyType::Rsa &&
               rsa_pkcs1_verify(signer.rsa_n, signer.rsa_e, HashAlg::Sha384, msg, msg_len, sig, sig_len);
    case CertSigKind::RsaPkcs1Sha512:
        return signer.key_type == ParsedX509::KeyType::Rsa &&
               rsa_pkcs1_verify(signer.rsa_n, signer.rsa_e, HashAlg::Sha512, msg, msg_len, sig, sig_len);
    case CertSigKind::RsaPss:
        return signer.key_type == ParsedX509::KeyType::Rsa &&
               rsa_pss_verify(signer.rsa_n, signer.rsa_e, alg.pss_hash, alg.pss_salt_len, msg, msg_len, sig, sig_len);
    case CertSigKind::EcdsaSha256:
        if (signer.key_type == ParsedX509::KeyType::EcP384)
            return ecdsa_p384_verify_der(signer.ec_pub, HashAlg::Sha256, msg, msg_len, sig, sig_len);
#ifdef BRWSR_HAS_P256
        return signer.key_type == ParsedX509::KeyType::EcP256 &&
               ecdsa_p256_verify(signer.ec_pub, HashAlg::Sha256, msg, msg_len, sig, sig_len);
#else
        return false;
#endif
    case CertSigKind::EcdsaSha384:
        if (signer.key_type == ParsedX509::KeyType::EcP384)
            return ecdsa_p384_verify_der(signer.ec_pub, HashAlg::Sha384, msg, msg_len, sig, sig_len);
#ifdef BRWSR_HAS_P256
        return signer.key_type == ParsedX509::KeyType::EcP256 &&
               ecdsa_p256_verify(signer.ec_pub, HashAlg::Sha384, msg, msg_len, sig, sig_len);
#else
        return false;
#endif
    case CertSigKind::EcdsaSha512:
        if (signer.key_type == ParsedX509::KeyType::EcP384)
            return ecdsa_p384_verify_der(signer.ec_pub, HashAlg::Sha512, msg, msg_len, sig, sig_len);
#ifdef BRWSR_HAS_P256
        return signer.key_type == ParsedX509::KeyType::EcP256 &&
               ecdsa_p256_verify(signer.ec_pub, HashAlg::Sha512, msg, msg_len, sig, sig_len);
#else
        return false;
#endif
    default:
        return false;
    }
}

bool verify_tls_sig_scheme(const ParsedX509& leaf, uint16_t sig_scheme,
                           const uint8_t* msg, size_t msg_len,
                           const uint8_t* sig, size_t sig_len,
                           bool is_tls13 = false) {
    if (is_tls13) {
        if (sig_scheme == 0x0403u && leaf.key_type != ParsedX509::KeyType::EcP256) return false;
        if (sig_scheme == 0x0503u && leaf.key_type != ParsedX509::KeyType::EcP384) return false;
    }
    CertSigAlg alg;
    switch (sig_scheme) {
    case 0x0401u: alg.kind = CertSigKind::RsaPkcs1Sha256; break;
    case 0x0501u: alg.kind = CertSigKind::RsaPkcs1Sha384; break;
    case 0x0601u: alg.kind = CertSigKind::RsaPkcs1Sha512; break;
    case 0x0804u: alg.kind = CertSigKind::RsaPss; alg.pss_hash = HashAlg::Sha256; alg.pss_salt_len = 32u; break;
    case 0x0805u: alg.kind = CertSigKind::RsaPss; alg.pss_hash = HashAlg::Sha384; alg.pss_salt_len = 48u; break;
    case 0x0806u: alg.kind = CertSigKind::RsaPss; alg.pss_hash = HashAlg::Sha512; alg.pss_salt_len = 64u; break;
    case 0x0403u: alg.kind = CertSigKind::EcdsaSha256; break;
    case 0x0503u: alg.kind = CertSigKind::EcdsaSha384; break;
    default: return false;
    }
    return verify_pub_signature(leaf, alg, msg, msg_len, sig, sig_len);
}

// RFC 6125 hostname / wildcard & IP SAN matching.
bool dns_pattern_matches(std::string_view pattern, std::string_view host) {
    if (pattern.empty() || host.empty()) return false;
    if (pattern.find('\0') != std::string_view::npos) return false;
    if (pattern.back() == '.') pattern.remove_suffix(1);
    if (host.back() == '.') host.remove_suffix(1);
    if (pattern.empty() || host.empty()) return false;

    const std::string p = ascii_lower(pattern);
    const std::string h = ascii_lower(host);
    if (p == h) return true;

    // Single-label leftmost wildcard only: "*.example.com"
    if (p.size() > 2u && p[0] == '*' && p[1] == '.') {
        std::string_view suffix(p.data() + 2, p.size() - 2);
        // Reject additional wildcards, bare TLDs ("*.com"), or public suffixes ("*.co.uk")
        if (suffix.find('*') != std::string_view::npos) return false;
        if (suffix.find('.') == std::string_view::npos) return false;
        if (is_public_suffix(suffix)) return false;
        // Host must have exactly one non-empty label before "." + suffix
        const size_t dot = h.find('.');
        if (dot == std::string::npos || dot == 0) return false;
        return std::string_view(h.data() + dot + 1, h.size() - dot - 1) == suffix;
    }
    return false;
}

bool x509_matches_hostname(const ParsedX509& leaf, std::string_view hostname) {
    std::string_view h = trim_view(hostname);
    if (h.empty()) return false;
    if (h.size() >= 2u && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);

    // IP literal must match SAN iPAddress (never DNS wildcard or CN)
    struct in_addr v4{};
    struct in6_addr v6{};
    const std::string hstr(h);
    if (::inet_pton(AF_INET, hstr.c_str(), &v4) == 1) {
        for (const auto& ip : leaf.san_ips) {
            if (ip.size() == 4u && std::memcmp(ip.data(), &v4, 4u) == 0) return true;
        }
        return false;
    }
    if (::inet_pton(AF_INET6, hstr.c_str(), &v6) == 1) {
        for (const auto& ip : leaf.san_ips) {
            if (ip.size() == 16u && std::memcmp(ip.data(), &v6, 16u) == 0) return true;
        }
        return false;
    }

    // RFC 6125 §6.4.4: if any dNSName SAN is present, ignore Subject CN
    if (!leaf.san_dns.empty()) {
        for (const auto& dns : leaf.san_dns) {
            if (dns_pattern_matches(dns, h)) return true;
        }
        return false;
    }
    if (!leaf.subject_cn.empty()) {
        return dns_pattern_matches(leaf.subject_cn, h);
    }
    return false;
}

bool decode_pem_base64(std::string_view b64, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char c : b64) {
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        if (c == '=') break;
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    return !out.empty();
}

struct RootCaStore {
#ifndef BRWSR_KRNL
    std::mutex mu;
#endif
    bool system_loaded = false;
    std::vector<ParsedX509> system_roots;
    std::vector<ParsedX509> extra_roots;

    void parse_pem_into(std::string_view pem, std::vector<ParsedX509>& dst) {
        static constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----";
        static constexpr std::string_view kEnd   = "-----END CERTIFICATE-----";
        size_t pos = 0;
        while (pos < pem.size()) {
            size_t b = pem.find(kBegin, pos);
            if (b == std::string_view::npos) break;
            b += kBegin.size();
            size_t e = pem.find(kEnd, b);
            if (e == std::string_view::npos) break;
            pos = e + kEnd.size();
            std::vector<uint8_t> der;
            if (decode_pem_base64(pem.substr(b, e - b), der)) {
                ParsedX509 cert;
                if (parse_x509_der(der.data(), der.size(), cert)) {
                    dst.push_back(std::move(cert));
                }
            }
        }
    }

    void ensure_system_loaded_locked() {
        if (system_loaded) return;
        system_loaded = true;
        static constexpr const char* kPaths[] = {
            "/etc/ssl/certs/ca-certificates.crt",
#ifdef BRWSR_KRNL
            "/ext2/etc/ssl/certs/ca-certificates.crt",
#else
            "/etc/pki/tls/certs/ca-bundle.crt",
            "/etc/ssl/ca-bundle.pem",
            "/etc/ssl/cert.pem",
#endif
        };
        for (const char* path : kPaths) {
            FILE* fp = std::fopen(path, "rb");
            if (!fp) {
#ifdef BRWSR_KRNL
                // Fail closed on access or I/O errors.
                if (errno != ENOENT) return;
#endif
                continue;
            }
            std::string pem;
            char buf[16384];
            for (size_t n; (n = std::fread(buf, 1, sizeof(buf), fp)) > 0;) pem.append(buf, n);
            const bool failed = std::ferror(fp);
            std::fclose(fp);
            if (failed) return;
            parse_pem_into(pem, system_roots);
#ifdef BRWSR_KRNL
            return; // An empty system store deliberately trusts no public roots.
#else
            if (!system_roots.empty()) break;
#endif
        }
    }
};

RootCaStore g_root_ca_store;

bool verify_x509_chain_impl(const std::vector<std::vector<uint8_t>>& cert_chain_der,
                            std::string_view hostname,
                            int64_t now_epoch,
                            std::string& error,
                            const std::vector<std::vector<uint8_t>>* custom_roots,
                            ParsedX509* out_leaf) {
    if (cert_chain_der.empty() || cert_chain_der.size() > 10u) {
        error = "TLS invalid certificate chain length";
        return false;
    }
    const int64_t now = (now_epoch != 0) ? now_epoch : static_cast<int64_t>(::time(nullptr));

    std::vector<ParsedX509> chain(cert_chain_der.size());
    for (size_t i = 0; i < cert_chain_der.size(); ++i) {
        if (!parse_x509_der(cert_chain_der[i].data(), cert_chain_der[i].size(), chain[i])) {
            error = "TLS malformed X.509 certificate";
            return false;
        }
        if (now < chain[i].not_before) {
            error = "TLS certificate not yet valid";
            return false;
        }
        if (now > chain[i].not_after) {
            error = "TLS certificate expired";
            return false;
        }
    }

    if (!x509_matches_hostname(chain[0], hostname)) {
        error = "TLS certificate hostname mismatch";
        return false;
    }

    // Build root candidate list (custom_roots if provided, else extra_roots + system_roots)
    std::vector<ParsedX509> custom_parsed;
    if (custom_roots) {
        custom_parsed.reserve(custom_roots->size());
        for (const auto& rder : *custom_roots) {
            ParsedX509 rc;
            if (parse_x509_der(rder.data(), rder.size(), rc)) custom_parsed.push_back(std::move(rc));
        }
    }

    auto root_is_valid_ca = [now](const ParsedX509& root) -> bool {
        if (now < root.not_before || now > root.not_after) return false;
        if (root.has_basic_constraints && !root.is_ca) return false;
        if (root.has_key_usage && !root.ku_key_cert_sign) return false;
        return true;
    };

    auto signed_by_any_root = [&](const ParsedX509& cert, size_t intermediates_below) -> bool {
        auto check_list = [&](const std::vector<ParsedX509>& roots) -> bool {
            for (const auto& root : roots) {
                if (cert.issuer_der != root.subject_der) continue;
                if (!root_is_valid_ca(root)) continue;
                if (root.path_len_constraint >= 0 &&
                    static_cast<int32_t>(intermediates_below) > root.path_len_constraint) continue;
                if (verify_pub_signature(root, cert.sig_alg,
                                         cert.tbs_der.data(), cert.tbs_der.size(),
                                         cert.sig_value.data(), cert.sig_value.size())) {
                    return true;
                }
            }
            return false;
        };
        if (custom_roots) return check_list(custom_parsed);
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_root_ca_store.mu);
#endif
        g_root_ca_store.ensure_system_loaded_locked();
        return check_list(g_root_ca_store.extra_roots) || check_list(g_root_ca_store.system_roots);
    };

    auto exact_pinned_root = [&](const ParsedX509& cert) -> bool {
        auto check_list = [&](const std::vector<ParsedX509>& roots) -> bool {
            for (const auto& root : roots) {
                if (cert.raw_der == root.raw_der) return true;
            }
            return false;
        };
        if (custom_roots) return check_list(custom_parsed);
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_root_ca_store.mu);
#endif
        g_root_ca_store.ensure_system_loaded_locked();
        return check_list(g_root_ca_store.extra_roots) || check_list(g_root_ca_store.system_roots);
    };

    // Walk chain from leaf (0) upward until a trusted root signs chain[i] (or leaf is a pinned trusted cert).
    for (size_t i = 0; i < chain.size(); ++i) {
        if (i == 0 && exact_pinned_root(chain[0]) &&
            verify_pub_signature(chain[0], chain[0].sig_alg,
                                 chain[0].tbs_der.data(), chain[0].tbs_der.size(),
                                 chain[0].sig_value.data(), chain[0].sig_value.size())) {
            if (out_leaf) *out_leaf = std::move(chain[0]);
            return true;
        }
        if (signed_by_any_root(chain[i], i)) {
            if (out_leaf) *out_leaf = std::move(chain[0]);
            return true;
        }
        if (i + 1u < chain.size()) {
            const ParsedX509& issuer = chain[i + 1u];
            if (chain[i].issuer_der != issuer.subject_der) {
                error = "TLS certificate chain issuer mismatch";
                return false;
            }
            if (!issuer.is_ca) {
                error = "TLS intermediate certificate is not a CA";
                return false;
            }
            if (issuer.has_key_usage && !issuer.ku_key_cert_sign) {
                error = "TLS intermediate certificate lacks keyCertSign";
                return false;
            }
            if (issuer.path_len_constraint >= 0 &&
                static_cast<int32_t>(i) > issuer.path_len_constraint) {
                error = "TLS certificate chain pathLenConstraint exceeded";
                return false;
            }
            if (!verify_pub_signature(issuer, chain[i].sig_alg,
                                      chain[i].tbs_der.data(), chain[i].tbs_der.size(),
                                      chain[i].sig_value.data(), chain[i].sig_value.size())) {
                error = "TLS certificate chain signature verification failed";
                return false;
            }
        }
    }

    error = "TLS certificate chain untrusted (no matching root CA)";
    return false;
}

template <class H>
void hkdf_extract_h(uint8_t prk[H::kHash], const uint8_t* salt, size_t salt_len, const uint8_t* ikm, size_t ikm_len) {
    uint8_t zero[H::kHash]{};
    if (!salt || salt_len == 0) {
        salt = zero;
        salt_len = H::kHash;
    }
    crypto::hmac<H>(prk, salt, salt_len, ikm, ikm_len);
}

template <class H>
void hkdf_expand_label_h(uint8_t* out, size_t out_len, const uint8_t secret[H::kHash],
                         const char* label, const uint8_t* ctx, size_t ctx_len) {
    const size_t l_len = std::strlen(label);
    const size_t full_l = 6 + l_len; // "tls13 " + label
    std::vector<uint8_t> info;
    info.reserve(2 + 1 + full_l + 1 + ctx_len + 1);
    info.push_back(static_cast<uint8_t>(out_len >> 8));
    info.push_back(static_cast<uint8_t>(out_len & 0xFF));
    info.push_back(static_cast<uint8_t>(full_l));
    const char* pfx = "tls13 ";
    info.insert(info.end(), pfx, pfx + 6);
    info.insert(info.end(), label, label + l_len);
    info.push_back(static_cast<uint8_t>(ctx_len));
    if (ctx_len) info.insert(info.end(), ctx, ctx + ctx_len);

    uint8_t t[H::kHash]{};
    size_t t_len = 0, pos = 0;
    uint8_t ctr = 1;
    while (pos < out_len) {
        crypto::Hmac<H> hm(secret, H::kHash);
        if (t_len) hm.update(t, t_len);
        hm.update(info.data(), info.size());
        hm.update(&ctr, 1);
        hm.final(t);
        t_len = H::kHash;
        size_t take = (out_len - pos < H::kHash) ? (out_len - pos) : H::kHash;
        std::memcpy(out + pos, t, take);
        pos += take;
        ++ctr;
    }
}

template <class H>
void derive_secret_h(uint8_t out[H::kHash], const uint8_t secret[H::kHash], const char* label,
                     const uint8_t transcript_hash[H::kHash]) {
    hkdf_expand_label_h<H>(out, H::kHash, secret, label, transcript_hash, H::kHash);
}

// TLS 1.2 PRF (RFC 5246 §5): P_hash(secret, label || seed)
template <class H>
void tls12_prf_h(uint8_t* out, size_t out_len, const uint8_t* secret, size_t secret_len,
                 const char* label, const uint8_t* seed, size_t seed_len) {
    const size_t l_len = std::strlen(label);
    std::vector<uint8_t> full_seed;
    full_seed.reserve(l_len + seed_len);
    full_seed.insert(full_seed.end(), label, label + l_len);
    if (seed_len) full_seed.insert(full_seed.end(), seed, seed + seed_len);

    uint8_t a[H::kHash]{};
    crypto::hmac<H>(a, secret, secret_len, full_seed.data(), full_seed.size());

    size_t pos = 0;
    uint8_t block[H::kHash]{};
    while (pos < out_len) {
        crypto::Hmac<H> hm(secret, secret_len);
        hm.update(a, H::kHash);
        hm.update(full_seed.data(), full_seed.size());
        hm.final(block);
        size_t take = (out_len - pos < H::kHash) ? (out_len - pos) : H::kHash;
        std::memcpy(out + pos, block, take);
        pos += take;
        if (pos < out_len) {
            crypto::hmac<H>(a, secret, secret_len, a, H::kHash);
        }
    }
    crypto::wipe(a, sizeof(a));
    crypto::wipe(block, sizeof(block));
}

void tls12_prf(bool use_sha384, uint8_t* out, size_t out_len, const uint8_t* secret, size_t secret_len,
               const char* label, const uint8_t* seed, size_t seed_len) {
    if (use_sha384) tls12_prf_h<crypto::Sha384>(out, out_len, secret, secret_len, label, seed, seed_len);
    else            tls12_prf_h<crypto::Sha256>(out, out_len, secret, secret_len, label, seed, seed_len);
}

bool is_tls13_suite(uint16_t cs) { return cs == 0x1301 || cs == 0x1302 || cs == 0x1303; }
bool is_tls12_suite(uint16_t cs) {
    return cs == 0xC02F || cs == 0xC02B || cs == 0xC030 || cs == 0xC02C || cs == 0xCCA8 || cs == 0xCCA9;
}
bool is_sha384_suite(uint16_t cs) { return cs == 0x1302 || cs == 0xC030 || cs == 0xC02C; }
bool is_chacha_suite(uint16_t cs) { return cs == 0x1303 || cs == 0xCCA8 || cs == 0xCCA9; }
size_t suite_key_len(uint16_t cs) {
    return (cs == 0x1301 || cs == 0xC02F || cs == 0xC02B) ? 16u : 32u;
}

void make_nonce(uint8_t out[12], const uint8_t iv[12], uint64_t seq) {
    std::memcpy(out, iv, 12);
    for (int i = 0; i < 8; ++i)
        out[11 - i] ^= static_cast<uint8_t>((seq >> (8 * i)) & 0xFF);
}

void make_tls12_aad(uint8_t aad[13], uint64_t seq, uint8_t type, uint8_t ver_hi, uint8_t ver_lo, size_t plain_len) {
    abi::wr_be64(aad, seq);
    aad[8] = type;
    aad[9] = ver_hi;
    aad[10] = ver_lo;
    aad[11] = static_cast<uint8_t>((plain_len >> 8) & 0xFF);
    aad[12] = static_cast<uint8_t>(plain_len & 0xFF);
}

#ifdef BRWSR_HAS_OPENSSL
// Namespace-scope OpenSSL shared context & LRU single-use TLS 1.3 ticket FIFO cache
// (RFC 8446 §C.4: store up to 4 tickets per (host, port) and pop on use; safe under -fno-threadsafe-statics)
struct SslSessionCache {
    static constexpr size_t kMaxHosts = 256;
    static constexpr size_t kMaxTicketsPerHost = 4;
    struct Entry {
        std::deque<SSL_SESSION*> tickets;
        std::list<std::string>::iterator lru_it;
    };
    std::mutex mu;
    std::list<std::string> lru;
    std::unordered_map<std::string, Entry> map;

    ~SslSessionCache() {
        for (auto& kv : map) {
            for (SSL_SESSION* s : kv.second.tickets) {
                if (s) SSL_SESSION_free(s);
            }
        }
        map.clear();
        lru.clear();
    }

    // Takes ownership of one reference to `sess`.
    void put(const std::string& key, SSL_SESSION* sess) {
        if (key.empty() || !sess) {
            if (sess) SSL_SESSION_free(sess);
            return;
        }
        std::lock_guard<std::mutex> lk(mu);
        auto it = map.find(key);
        if (it != map.end()) {
            while (it->second.tickets.size() >= kMaxTicketsPerHost) {
                if (it->second.tickets.front()) SSL_SESSION_free(it->second.tickets.front());
                it->second.tickets.pop_front();
            }
            it->second.tickets.push_back(sess);
            lru.splice(lru.begin(), lru, it->second.lru_it);
            return;
        }
        while (map.size() >= kMaxHosts && !lru.empty()) {
            const std::string& old_key = lru.back();
            auto oit = map.find(old_key);
            if (oit != map.end()) {
                for (SSL_SESSION* s : oit->second.tickets) {
                    if (s) SSL_SESSION_free(s);
                }
                map.erase(oit);
            }
            lru.pop_back();
        }
        lru.push_front(key);
        Entry e;
        e.tickets.push_back(sess);
        e.lru_it = lru.begin();
        map.emplace(key, std::move(e));
    }

    // Pops the oldest ticket from the FIFO queue and transfers ownership to caller
    // (caller must SSL_SESSION_free), or returns nullptr if none are queued.
    SSL_SESSION* pop(const std::string& key) {
        if (key.empty()) return nullptr;
        std::lock_guard<std::mutex> lk(mu);
        auto it = map.find(key);
        if (it == map.end() || it->second.tickets.empty()) return nullptr;
        SSL_SESSION* sess = it->second.tickets.front();
        it->second.tickets.pop_front();
        if (it->second.tickets.empty()) {
            lru.erase(it->second.lru_it);
            map.erase(it);
        } else {
            lru.splice(lru.begin(), lru, it->second.lru_it);
        }
        return sess;
    }
};

SslSessionCache g_ssl_session_cache;
std::once_flag  g_ssl_ctx_once;
SSL_CTX*        g_shared_ssl_ctx = nullptr;
int             g_ssl_key_ex_idx = -1;

int on_openssl_new_session(SSL* ssl, SSL_SESSION* sess) {
    if (!ssl || !sess || g_ssl_key_ex_idx < 0) return 0;
    const auto* key = static_cast<const std::string*>(SSL_get_ex_data(ssl, g_ssl_key_ex_idx));
    if (!key || key->empty()) return 0;
    // Returning 1 transfers ownership of `sess` to our cache.
    g_ssl_session_cache.put(*key, sess);
    return 1;
}

SSL_CTX* get_shared_ssl_ctx() {
    std::call_once(g_ssl_ctx_once, []() {
        SSL_CTX* c = SSL_CTX_new(TLS_client_method());
        if (c) {
#ifdef _WIN32
            // Honor OpenSSL's explicit CA file alongside the native trust store.
            const char* ca = std::getenv("SSL_CERT_FILE");
            if (SSL_CTX_load_verify_store(c, "org.openssl.winstore:") != 1 ||
                (ca && *ca && SSL_CTX_load_verify_file(c, ca) != 1)) {
                SSL_CTX_free(c);
                return;
            }
#else
            SSL_CTX_set_default_verify_paths(c);
#endif
            SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
            SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
            SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE |
                                SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
                                SSL_MODE_RELEASE_BUFFERS);
            SSL_CTX_set_session_cache_mode(c, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
            g_ssl_key_ex_idx = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
            SSL_CTX_sess_set_new_cb(c, on_openssl_new_session);
        }
        g_shared_ssl_ctx = c;
    });
    return g_shared_ssl_ctx;
}
#endif

} // namespace

struct TlsStream::Impl {
    bool first_byte_timeout = false;
    int fd = -1;
    bool is_nonblock = false;
#ifdef BRWSR_HAS_OPENSSL
    SSL_CTX* ctx = nullptr;
    SSL*     ssl = nullptr;
    bool     io_error = false;
    std::string session_key;
#endif
    // Native krnl-crypto TLS 1.2 & TLS 1.3 state
    bool     native_ready = false;
    bool     is_tls12 = false;
    std::string negotiated_alpn_proto;
    uint16_t cipher_suite = 0x1301;
    uint8_t  c_key[32]{}, c_iv[12]{};
    uint8_t  s_key[32]{}, s_iv[12]{};
    uint64_t c_seq = 0, s_seq = 0;
    // Cached AES-GCM key schedules (rebuilt only when c_key/s_key change, not per-record)
    std::unique_ptr<crypto::AesGcm> c_gcm;
    std::unique_ptr<crypto::AesGcm> s_gcm;
    std::vector<uint8_t> rx_plain;
    size_t   rx_off = 0;
    // Non-blocking partial record assembly for native TLS
    std::vector<uint8_t> nb_raw_rx;
    std::vector<uint8_t> nb_raw_tx;
    size_t   nb_tx_off = 0;

    void refresh_key_schedules() {
        c_gcm.reset();
        s_gcm.reset();
        if (!is_chacha_suite(cipher_suite)) {
            const size_t klen = suite_key_len(cipher_suite);
            c_gcm = std::make_unique<crypto::AesGcm>(c_key, klen);
            s_gcm = std::make_unique<crypto::AesGcm>(s_key, klen);
        }
    }

    bool build_record(uint8_t type, const uint8_t* data, size_t len, bool encrypt, std::vector<uint8_t>& out) {
        if (!encrypt) {
            out.resize(5 + len);
            out[0] = type;
            out[1] = 0x03;
            out[2] = 0x03;
            out[3] = static_cast<uint8_t>(len >> 8);
            out[4] = static_cast<uint8_t>(len & 0xFF);
            if (len) std::memcpy(out.data() + 5, data, len);
            return true;
        }
        if (len > 16384) return false;

        if (is_tls12) {
            const uint64_t seq = c_seq++;
            uint8_t aad[13];
            make_tls12_aad(aad, seq, type, 0x03, 0x03, len);
            if (is_chacha_suite(cipher_suite)) {
                // RFC 7905: ChaCha20-Poly1305 in TLS 1.2 (no explicit nonce)
                const size_t wire_len = len + crypto::kAeadTag;
                out.resize(5 + wire_len);
                out[0] = type;
                out[1] = 0x03;
                out[2] = 0x03;
                out[3] = static_cast<uint8_t>(wire_len >> 8);
                out[4] = static_cast<uint8_t>(wire_len & 0xFF);
                uint8_t nonce[12];
                make_nonce(nonce, c_iv, seq);
                crypto::aead_seal(out.data() + 5, c_key, nonce, aad, sizeof(aad), data, len);
            } else {
                // RFC 5288: AES-GCM in TLS 1.2 (8-byte explicit nonce + ciphertext + 16-byte tag)
                const size_t wire_len = 8 + len + crypto::kAeadTag;
                out.resize(5 + wire_len);
                out[0] = type;
                out[1] = 0x03;
                out[2] = 0x03;
                out[3] = static_cast<uint8_t>(wire_len >> 8);
                out[4] = static_cast<uint8_t>(wire_len & 0xFF);
                uint8_t nonce[12];
                std::memcpy(nonce, c_iv, 4);
                abi::wr_be64(nonce + 4, seq);
                std::memcpy(out.data() + 5, nonce + 4, 8);
                if (!c_gcm) c_gcm = std::make_unique<crypto::AesGcm>(c_key, suite_key_len(cipher_suite));
                c_gcm->seal(out.data() + 13, out.data() + 13 + len, nonce, aad, sizeof(aad), data, len);
            }
            return true;
        }

        // TLS 1.3 record (RFC 8446 §5.2)
        std::vector<uint8_t> inner(len + 1);
        if (len) std::memcpy(inner.data(), data, len);
        inner[len] = type;

        const size_t ct_len = inner.size() + crypto::kAeadTag;
        out.resize(5 + ct_len);
        out[0] = 23;
        out[1] = 0x03;
        out[2] = 0x03;
        out[3] = static_cast<uint8_t>(ct_len >> 8);
        out[4] = static_cast<uint8_t>(ct_len & 0xFF);
        uint8_t nonce[12];
        make_nonce(nonce, c_iv, c_seq++);
        if (!is_chacha_suite(cipher_suite)) {
            if (!c_gcm) c_gcm = std::make_unique<crypto::AesGcm>(c_key, suite_key_len(cipher_suite));
            c_gcm->seal(out.data() + 5, out.data() + 5 + inner.size(), nonce, out.data(), 5, inner.data(), inner.size());
        } else {
            crypto::aead_seal(out.data() + 5, c_key, nonce, out.data(), 5, inner.data(), inner.size());
        }
        return true;
    }

    bool send_record(uint8_t type, const uint8_t* data, size_t len, bool encrypt,
                     const CancelToken& cancel = {}, int64_t deadline_ms = 0) {
        std::vector<uint8_t> wire;
        if (!build_record(type, data, len, encrypt, wire)) return false;
        return write_all_cancelable(fd, wire.data(), wire.size(), cancel, deadline_ms);
    }

    bool decrypt_record_payload(const uint8_t hdr[5], const uint8_t* raw, size_t rec_len,
                                uint8_t& out_type, std::vector<uint8_t>& out_payload, bool decrypt) {
        if (!decrypt || (!is_tls12 && hdr[0] == 20)) {
            out_type = hdr[0];
            out_payload.assign(raw, raw + rec_len);
            return true;
        }
        if (is_tls12) {
            const uint64_t seq = s_seq++;
            if (is_chacha_suite(cipher_suite)) {
                if (rec_len < crypto::kAeadTag) return false;
                const size_t plain_len = rec_len - crypto::kAeadTag;
                uint8_t aad[13];
                make_tls12_aad(aad, seq, hdr[0], hdr[1], hdr[2], plain_len);
                uint8_t nonce[12];
                make_nonce(nonce, s_iv, seq);
                std::vector<uint8_t> plain(plain_len);
                if (!crypto::aead_open(plain.data(), s_key, nonce, aad, sizeof(aad), raw, rec_len)) return false;
                out_type = hdr[0];
                out_payload = std::move(plain);
                return true;
            }
            if (rec_len < 8 + crypto::kAeadTag) return false;
            const size_t plain_len = rec_len - 8 - crypto::kAeadTag;
            uint8_t aad[13];
            make_tls12_aad(aad, seq, hdr[0], hdr[1], hdr[2], plain_len);
            uint8_t nonce[12];
            std::memcpy(nonce, s_iv, 4);
            std::memcpy(nonce + 4, raw, 8);
            std::vector<uint8_t> plain(plain_len);
            if (!s_gcm) s_gcm = std::make_unique<crypto::AesGcm>(s_key, suite_key_len(cipher_suite));
            if (!s_gcm->open(plain.data(), raw + 8 + plain_len, nonce, aad, sizeof(aad), raw + 8, plain_len)) return false;
            out_type = hdr[0];
            out_payload = std::move(plain);
            return true;
        }

        // TLS 1.3 record decryption
        if (hdr[0] != 23 || rec_len < crypto::kAeadTag + 1) return false;
        uint8_t nonce[12];
        make_nonce(nonce, s_iv, s_seq++);
        std::vector<uint8_t> plain(rec_len - crypto::kAeadTag);
        bool ok = false;
        if (!is_chacha_suite(cipher_suite)) {
            if (!s_gcm) s_gcm = std::make_unique<crypto::AesGcm>(s_key, suite_key_len(cipher_suite));
            ok = s_gcm->open(plain.data(), raw + plain.size(), nonce, hdr, 5, raw, plain.size());
        } else {
            ok = crypto::aead_open(plain.data(), s_key, nonce, hdr, 5, raw, rec_len);
        }
        if (!ok) return false;
        while (!plain.empty() && plain.back() == 0) plain.pop_back();
        if (plain.empty()) return false;
        out_type = plain.back();
        plain.pop_back();
        out_payload = std::move(plain);
        return true;
    }

    bool read_raw_exact(uint8_t* dst, size_t n, const CancelToken& cancel, int64_t deadline_ms) {
        size_t taken = 0;
        if (!nb_raw_rx.empty()) {
            taken = std::min(n, nb_raw_rx.size());
            std::memcpy(dst, nb_raw_rx.data(), taken);
            nb_raw_rx.erase(nb_raw_rx.begin(), nb_raw_rx.begin() + static_cast<ptrdiff_t>(taken));
        }
        if (taken < n) {
            return read_exact_cancelable(fd, dst + taken, n - taken, cancel, deadline_ms);
        }
        return true;
    }

    bool recv_record(uint8_t& out_type, std::vector<uint8_t>& out_payload, bool decrypt,
                     const CancelToken& cancel = {}, int64_t deadline_ms = 0) {
        uint8_t hdr[5];
        if (!read_raw_exact(hdr, 5, cancel, deadline_ms)) return false;
        const size_t rec_len = (static_cast<size_t>(hdr[3]) << 8) | hdr[4];
        if (rec_len > 18432) return false;
        std::vector<uint8_t> raw(rec_len);
        if (rec_len && !read_raw_exact(raw.data(), rec_len, cancel, deadline_ms)) return false;
        return decrypt_record_payload(hdr, raw.data(), rec_len, out_type, out_payload, decrypt);
    }

    void parse_alpn_extension(const uint8_t* data, size_t el) {
        if (el < 4) return;
        const size_t list_len = abi::rd_be16(data);
        if (list_len < 2 || 2 + list_len > el) return;
        const size_t proto_len = data[2];
        if (proto_len == 0 || 3 + proto_len > 2 + list_len) return;
        negotiated_alpn_proto.assign(reinterpret_cast<const char*>(data + 3), proto_len);
    }

    bool recv_hs_msg(std::vector<uint8_t>& hs_buf, std::vector<uint8_t>& out_msg, bool decrypt,
                     const CancelToken& cancel, int64_t deadline_ms, std::string& error) {
        for (;;) {
            if (hs_buf.size() >= 4) {
                const size_t ml = (static_cast<size_t>(hs_buf[1]) << 16) |
                                  (static_cast<size_t>(hs_buf[2]) << 8) | hs_buf[3];
                if (ml > 262144) { error = "TLS handshake message too large"; return false; }
                if (hs_buf.size() >= 4 + ml) {
                    out_msg.assign(hs_buf.begin(), hs_buf.begin() + static_cast<ptrdiff_t>(4 + ml));
                    hs_buf.erase(hs_buf.begin(), hs_buf.begin() + static_cast<ptrdiff_t>(4 + ml));
                    return true;
                }
            }
            uint8_t rtype = 0;
            std::vector<uint8_t> rec;
            if (!recv_record(rtype, rec, decrypt, cancel, deadline_ms)) {
                error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS handshake record error";
                return false;
            }
            if (rtype == 20) continue; // TLS 1.3 middlebox ChangeCipherSpec
            if (rtype == 21) {
                if (rec.size() >= 2) {
                    error = "TLS alert " + std::to_string(rec[1]);
                } else {
                    error = "TLS alert during handshake";
                }
                return false;
            }
            if (rtype != 22) continue;
            hs_buf.insert(hs_buf.end(), rec.begin(), rec.end());
        }
    }

    template <class H>
    bool finish_tls13(const std::string& host, const uint8_t shared[32], H& transcript, std::vector<uint8_t>& hs_buf,
                      const CancelToken& cancel, int64_t deadline_ms, std::string& error) {
        constexpr size_t HL = H::kHash;
        const size_t key_len = suite_key_len(cipher_suite);

        uint8_t zero_h[HL]{}, empty_hash[HL]{};
        H().final(empty_hash);
        uint8_t early[HL]{}, derived[HL]{}, hs_secret[HL]{};
        hkdf_extract_h<H>(early, zero_h, HL, zero_h, HL);
        derive_secret_h<H>(derived, early, "derived", empty_hash);
        hkdf_extract_h<H>(hs_secret, derived, HL, shared, 32);

        uint8_t sh_hash[HL]{};
        H t_copy = transcript;
        t_copy.final(sh_hash);

        uint8_t c_hs[HL]{}, s_hs[HL]{};
        derive_secret_h<H>(c_hs, hs_secret, "c hs traffic", sh_hash);
        derive_secret_h<H>(s_hs, hs_secret, "s hs traffic", sh_hash);
        hkdf_expand_label_h<H>(c_key, key_len, c_hs, "key", nullptr, 0);
        hkdf_expand_label_h<H>(c_iv, 12, c_hs, "iv", nullptr, 0);
        hkdf_expand_label_h<H>(s_key, key_len, s_hs, "key", nullptr, 0);
        hkdf_expand_label_h<H>(s_iv, 12, s_hs, "iv", nullptr, 0);
        c_seq = s_seq = 0;
        is_tls12 = false;
        refresh_key_schedules();

        bool got_cert = false;
        bool got_cert_verify = false;
        ParsedX509 leaf_cert;
        bool got_finished = false;
        while (!got_finished) {
            std::vector<uint8_t> msg;
            if (!recv_hs_msg(hs_buf, msg, true, cancel, deadline_ms, error)) return false;
            const uint8_t mt = msg[0];
            const size_t ml = msg.size() - 4;
            if (mt == 8 && ml >= 2) {
                // RFC 8446 §4.3.1: EncryptedExtensions carries TLS 1.3 ALPN (0x0010)
                const uint8_t* ee = msg.data() + 4;
                const size_t ee_len = abi::rd_be16(ee);
                size_t ep = 2;
                const size_t ee_end = (2 + ee_len <= ml) ? (2 + ee_len) : ml;
                while (ep + 4 <= ee_end) {
                    uint16_t et = abi::rd_be16(ee + ep);
                    uint16_t el = abi::rd_be16(ee + ep + 2);
                    ep += 4;
                    if (ep + el > ee_end) break;
                    if (et == 0x0010) parse_alpn_extension(ee + ep, el);
                    ep += el;
                }
            } else if (mt == 11) {
                // RFC 8446 §4.4.2: TLS 1.3 Certificate
                const uint8_t* cp = msg.data() + 4;
                if (ml < 4u) { error = "TLS malformed Certificate"; return false; }
                const size_t ctx_len = cp[0];
                if (1u + ctx_len + 3u > ml) { error = "TLS malformed Certificate"; return false; }
                size_t pos = 1u + ctx_len;
                const size_t list_len = (static_cast<size_t>(cp[pos]) << 16) |
                                        (static_cast<size_t>(cp[pos + 1]) << 8) | cp[pos + 2];
                pos += 3u;
                if (pos + list_len > ml) { error = "TLS truncated Certificate list"; return false; }
                const size_t list_end = pos + list_len;
                std::vector<std::vector<uint8_t>> chain_der;
                while (pos + 3u <= list_end) {
                    const size_t clen = (static_cast<size_t>(cp[pos]) << 16) |
                                        (static_cast<size_t>(cp[pos + 1]) << 8) | cp[pos + 2];
                    pos += 3u;
                    if (pos + clen + 2u > list_end) { error = "TLS truncated Certificate entry"; return false; }
                    chain_der.emplace_back(cp + pos, cp + pos + clen);
                    pos += clen;
                    const size_t ext_len = abi::rd_be16(cp + pos);
                    pos += 2u;
                    if (pos + ext_len > list_end) { error = "TLS truncated Certificate extensions"; return false; }
                    pos += ext_len;
                }
                if (!verify_x509_chain_impl(chain_der, host, 0, error, nullptr, &leaf_cert)) {
                    return false;
                }
                got_cert = true;
            } else if (mt == 15) {
                // RFC 8446 §4.4.3: TLS 1.3 CertificateVerify
                if (!got_cert || ml < 4u) {
                    error = "TLS unexpected or malformed CertificateVerify";
                    return false;
                }
                const uint8_t* cv = msg.data() + 4;
                const uint16_t sig_scheme = abi::rd_be16(cv);
                const size_t sig_len = abi::rd_be16(cv + 2);
                if (4u + sig_len != ml) {
                    error = "TLS truncated CertificateVerify signature";
                    return false;
                }
                uint8_t thash[HL]{};
                H t_cv = transcript;
                t_cv.final(thash);
                static constexpr char kCtxLabel[] = "TLS 1.3, server CertificateVerify";
                uint8_t signed_buf[64u + 33u + 1u + HL];
                std::memset(signed_buf, 0x20, 64u);
                std::memcpy(signed_buf + 64u, kCtxLabel, 33u);
                signed_buf[64u + 33u] = 0x00u;
                std::memcpy(signed_buf + 64u + 34u, thash, HL);
                if (!verify_tls_sig_scheme(leaf_cert, sig_scheme, signed_buf, sizeof(signed_buf), cv + 4, sig_len, true)) {
                    error = "TLS CertificateVerify signature verification failed";
                    return false;
                }
                got_cert_verify = true;
            }
            if (mt == 20) {
                if (!got_cert || !got_cert_verify) {
                    error = "TLS server omitted Certificate or CertificateVerify";
                    return false;
                }
                if (ml != HL) { error = "TLS malformed Finished"; return false; }
                uint8_t pre_hash[HL]{}, s_fin_key[HL]{}, expected_fin[HL]{};
                H t_pre = transcript;
                t_pre.final(pre_hash);
                hkdf_expand_label_h<H>(s_fin_key, HL, s_hs, "finished", nullptr, 0);
                crypto::hmac<H>(expected_fin, s_fin_key, HL, pre_hash, HL);
                uint8_t diff = 0;
                for (size_t i = 0; i < HL; ++i) diff |= (msg[4 + i] ^ expected_fin[i]);
                if (diff != 0) { error = "TLS server Finished MAC mismatch"; return false; }
                transcript.update(msg.data(), msg.size());
                got_finished = true;
                break;
            }
            transcript.update(msg.data(), msg.size());
        }

        uint8_t sf_hash[HL]{};
        H t_sf = transcript;
        t_sf.final(sf_hash);

        uint8_t fin_key[HL]{}, verify[HL]{};
        hkdf_expand_label_h<H>(fin_key, HL, c_hs, "finished", nullptr, 0);
        crypto::hmac<H>(verify, fin_key, HL, sf_hash, HL);
        uint8_t cfin[4 + HL];
        cfin[0] = 20; cfin[1] = 0; cfin[2] = 0; cfin[3] = static_cast<uint8_t>(HL);
        std::memcpy(cfin + 4, verify, HL);
        if (!send_record(22, cfin, sizeof(cfin), true, cancel, deadline_ms)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send Finished failed";
            return false;
        }

        // Derive application traffic keys & cache AES-GCM key schedules once
        uint8_t d2[HL]{}, master[HL]{}, c_ap[HL]{}, s_ap[HL]{};
        derive_secret_h<H>(d2, hs_secret, "derived", empty_hash);
        hkdf_extract_h<H>(master, d2, HL, zero_h, HL);
        derive_secret_h<H>(c_ap, master, "c ap traffic", sf_hash);
        derive_secret_h<H>(s_ap, master, "s ap traffic", sf_hash);
        hkdf_expand_label_h<H>(c_key, key_len, c_ap, "key", nullptr, 0);
        hkdf_expand_label_h<H>(c_iv, 12, c_ap, "iv", nullptr, 0);
        hkdf_expand_label_h<H>(s_key, key_len, s_ap, "key", nullptr, 0);
        hkdf_expand_label_h<H>(s_iv, 12, s_ap, "iv", nullptr, 0);
        c_seq = s_seq = 0;
        refresh_key_schedules();
        native_ready = true;
        return true;
    }

    bool native_handshake(const std::string& host, std::string& error, bool offer_h2,
                          const CancelToken& cancel, int timeout_ms) {
        first_byte_timeout = false;
        negotiated_alpn_proto.clear();
        is_tls12 = false;
        const int64_t deadline_ms = (timeout_ms > 0) ? (tls_monotonic_ms() + timeout_ms) : 0;
        // Batch all 128 bytes of entropy from OS CSPRNG (fail closed if unavailable).
        uint8_t rnd_pool[128];
        if (!fill_random(rnd_pool, sizeof(rnd_pool))) {
            error = "TLS CSPRNG entropy unavailable";
            return false;
        }
        const uint8_t* x25519_priv = rnd_pool;
#ifdef BRWSR_HAS_P256
        const uint8_t* p256_priv   = rnd_pool + 32;
#endif
        const uint8_t* client_rnd  = rnd_pool + 64;
        const uint8_t* sid         = rnd_pool + 96;
        uint8_t x25519_pub[32];
#ifdef BRWSR_HAS_P256
        uint8_t p256_pub[crypto::kP256Pub];
#endif
        if (!crypto::x25519_public(x25519_pub, x25519_priv)) {
            error = "x25519 keygen failed";
            return false;
        }
#ifdef BRWSR_HAS_P256
        if (!crypto::p256_public(p256_pub, p256_priv)) {
            error = "p256 keygen failed";
            return false;
        }
#endif

        std::vector<uint8_t> exts;
        auto push_u16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(static_cast<uint8_t>(x >> 8));
            v.push_back(static_cast<uint8_t>(x & 0xFF));
        };
        if (!host.empty()) {
            push_u16(exts, 0x0000);
            push_u16(exts, static_cast<uint16_t>(host.size() + 5));
            push_u16(exts, static_cast<uint16_t>(host.size() + 3));
            exts.push_back(0x00);
            push_u16(exts, static_cast<uint16_t>(host.size()));
            exts.insert(exts.end(), host.begin(), host.end());
        }
        if (offer_h2) {
            static constexpr uint8_t kAlpnList[] = { 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
            push_u16(exts, 0x0010);
            push_u16(exts, static_cast<uint16_t>(sizeof(kAlpnList) + 2));
            push_u16(exts, static_cast<uint16_t>(sizeof(kAlpnList)));
            exts.insert(exts.end(), kAlpnList, kAlpnList + sizeof(kAlpnList));
        }
        // supported_groups: x25519 (0x001d)[, secp256r1 (0x0017)]
#ifdef BRWSR_HAS_P256
        push_u16(exts, 0x000a); push_u16(exts, 6); push_u16(exts, 4); push_u16(exts, 0x001d); push_u16(exts, 0x0017);
#else
        push_u16(exts, 0x000a); push_u16(exts, 4); push_u16(exts, 2); push_u16(exts, 0x001d);
#endif
        // ec_point_formats (RFC 4492 for TLS 1.2 ECDHE): uncompressed (0)
        push_u16(exts, 0x000b); push_u16(exts, 2); exts.push_back(1); exts.push_back(0);
        // extended_master_secret (RFC 7627)
        push_u16(exts, 0x0017); push_u16(exts, 0);
        // signature_algorithms (algorithms verified natively: ECDSA-P256/P384, RSA-PSS, RSA-PKCS#1)
        static constexpr uint16_t kSigAlgs[] = {
            0x0403, 0x0503, 0x0804, 0x0805, 0x0806, 0x0401, 0x0501, 0x0601
        };
        push_u16(exts, 0x000d);
        push_u16(exts, static_cast<uint16_t>(sizeof(kSigAlgs) + 2));
        push_u16(exts, static_cast<uint16_t>(sizeof(kSigAlgs)));
        for (uint16_t sa : kSigAlgs) push_u16(exts, sa);
        // supported_versions: TLS 1.3 (0x0304), TLS 1.2 (0x0303)
        push_u16(exts, 0x002b); push_u16(exts, 5); exts.push_back(4); push_u16(exts, 0x0304); push_u16(exts, 0x0303);
        // key_share: X25519 (36 bytes)[ + P-256 (69 bytes) = 105 bytes]
#ifdef BRWSR_HAS_P256
        push_u16(exts, 0x0033); push_u16(exts, 107); push_u16(exts, 105);
        push_u16(exts, 0x001d); push_u16(exts, 32);
        exts.insert(exts.end(), x25519_pub, x25519_pub + 32);
        push_u16(exts, 0x0017); push_u16(exts, static_cast<uint16_t>(sizeof(p256_pub)));
        exts.insert(exts.end(), p256_pub, p256_pub + sizeof(p256_pub));
#else
        push_u16(exts, 0x0033); push_u16(exts, 38); push_u16(exts, 36);
        push_u16(exts, 0x001d); push_u16(exts, 32);
        exts.insert(exts.end(), x25519_pub, x25519_pub + 32);
#endif

        static constexpr uint16_t kCiphers[] = {
            0x1301, 0x1302, 0x1303, // TLS 1.3: AES-128-GCM, AES-256-GCM, ChaCha20-Poly1305
            0xC02F, 0xC02B,         // TLS 1.2: ECDHE-RSA/ECDSA-AES128-GCM-SHA256
            0xC030, 0xC02C,         // TLS 1.2: ECDHE-RSA/ECDSA-AES256-GCM-SHA384
            0xCCA8, 0xCCA9,         // TLS 1.2: ECDHE-RSA/ECDSA-CHACHA20-POLY1305-SHA256
        };

        std::vector<uint8_t> ch;
        ch.push_back(1);
        ch.push_back(0); ch.push_back(0); ch.push_back(0);
        push_u16(ch, 0x0303);
        ch.insert(ch.end(), client_rnd, client_rnd + 32);
        ch.push_back(32);
        ch.insert(ch.end(), sid, sid + 32);
        push_u16(ch, static_cast<uint16_t>(sizeof(kCiphers)));
        for (uint16_t cs : kCiphers) push_u16(ch, cs);
        ch.push_back(1); ch.push_back(0);
        push_u16(ch, static_cast<uint16_t>(exts.size()));
        ch.insert(ch.end(), exts.begin(), exts.end());
        size_t ch_body = ch.size() - 4;
        ch[1] = static_cast<uint8_t>((ch_body >> 16) & 0xFF);
        ch[2] = static_cast<uint8_t>((ch_body >> 8) & 0xFF);
        ch[3] = static_cast<uint8_t>(ch_body & 0xFF);

        crypto::Sha256 transcript256;
        crypto::Sha384 transcript384;
        transcript256.update(ch.data(), ch.size());
        transcript384.update(ch.data(), ch.size());
        if (!send_record(22, ch.data(), ch.size(), false, cancel, deadline_ms)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send ClientHello failed";
            return false;
        }

        std::vector<uint8_t> hs_buf;
#ifdef BRWSR_KRNL
        // Only a silent peer is retryable. Once a record arrives, all errors are final.
        if (deadline_ms > 0 && !wait_fd_cancelable(fd, POLLIN, cancel, deadline_ms, nullptr, &first_byte_timeout)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" :
                    first_byte_timeout ? "TLS timeout waiting for ServerHello" : "TLS handshake poll failed";
            return false;
        }
#endif
        std::vector<uint8_t> sh;
        if (!recv_hs_msg(hs_buf, sh, false, cancel, deadline_ms, error)) return false;
        if (sh.size() < 42 || sh[0] != 2) {
            error = "TLS expected ServerHello";
            return false;
        }
        transcript256.update(sh.data(), sh.size());
        transcript384.update(sh.data(), sh.size());

        const uint16_t sh_legacy_ver = abi::rd_be16(sh.data() + 4);
        uint8_t server_rnd[32];
        std::memcpy(server_rnd, sh.data() + 6, 32);

        size_t p = 4 + 2 + 32;
        if (p >= sh.size()) { error = "TLS malformed ServerHello"; return false; }
        size_t sid_len = sh[p++];
        if (p + sid_len + 3 > sh.size()) { error = "TLS malformed ServerHello"; return false; }
        cipher_suite = abi::rd_be16(sh.data() + p + sid_len);
        p += sid_len + 2 + 1;

        uint16_t selected_ver = sh_legacy_ver;
        uint16_t ks_group = 0;
        std::vector<uint8_t> ks_pub;
        bool use_ems = false;
        if (p + 2 <= sh.size()) {
            size_t ext_len = abi::rd_be16(sh.data() + p);
            p += 2;
            size_t ext_end = (p + ext_len <= sh.size()) ? (p + ext_len) : sh.size();
            while (p + 4 <= ext_end) {
                uint16_t et = abi::rd_be16(sh.data() + p);
                uint16_t el = abi::rd_be16(sh.data() + p + 2);
                p += 4;
                if (p + el > ext_end) break;
                if (et == 0x002b && el == 2) {
                    selected_ver = abi::rd_be16(sh.data() + p);
                } else if (et == 0x0033 && el >= 4) {
                    uint16_t grp = abi::rd_be16(sh.data() + p);
                    uint16_t klen = abi::rd_be16(sh.data() + p + 2);
                    if (4u + klen <= el) {
                        ks_group = grp;
                        ks_pub.assign(sh.data() + p + 4, sh.data() + p + 4 + klen);
                    }
                } else if (et == 0x0010) {
                    parse_alpn_extension(sh.data() + p, el);
                } else if (et == 0x0017 && el == 0) {
                    use_ems = true;
                }
                p += el;
            }
        }

        // Branch 1: TLS 1.3 (RFC 8446)
        if (selected_ver == 0x0304 || is_tls13_suite(cipher_suite)) {
            static constexpr uint8_t kHrrMagic[32] = {
                0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11,
                0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
                0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E,
                0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C,
            };
            if (std::memcmp(server_rnd, kHrrMagic, 32) == 0) {
                error = "TLS HelloRetryRequest unsupported";
                return false;
            }
            if (!is_tls13_suite(cipher_suite)) {
                error = "TLS 1.3 server selected unsupported cipher suite";
                return false;
            }
            uint8_t shared[32]{};
            if (ks_group == 0x001d && ks_pub.size() == 32) {
                if (!crypto::x25519(shared, x25519_priv, ks_pub.data())) {
                    error = "TLS x25519 shared secret failed";
                    return false;
                }
#ifdef BRWSR_HAS_P256
            } else if (ks_group == 0x0017 && ks_pub.size() == crypto::kP256Pub) {
                if (!crypto::p256_shared(shared, p256_priv, ks_pub.data())) {
                    error = "TLS p256 shared secret failed";
                    return false;
                }
#endif
            } else {
                error = "TLS server returned unsupported key_share";
                return false;
            }
            if (is_sha384_suite(cipher_suite)) {
                return finish_tls13<crypto::Sha384>(host, shared, transcript384, hs_buf, cancel, deadline_ms, error);
            }
            return finish_tls13<crypto::Sha256>(host, shared, transcript256, hs_buf, cancel, deadline_ms, error);
        }

        // Branch 2: TLS 1.2 ECDHE (RFC 5246 + RFC 4492 + RFC 5288 / RFC 7905)
        if (selected_ver != 0x0303 || !is_tls12_suite(cipher_suite)) {
            error = "TLS server selected unsupported version or cipher suite";
            return false;
        }
        const bool use_sha384 = is_sha384_suite(cipher_suite);

        bool got_cert = false, got_ske = false, got_cert_req = false, got_shd = false;
        ParsedX509 leaf_cert;
        uint8_t pms[32]{};
        std::vector<uint8_t> cke_pub;
        while (!got_shd) {
            std::vector<uint8_t> msg;
            if (!recv_hs_msg(hs_buf, msg, false, cancel, deadline_ms, error)) return false;
            transcript256.update(msg.data(), msg.size());
            transcript384.update(msg.data(), msg.size());
            const uint8_t mt = msg[0];
            const size_t ml = msg.size() - 4;
            if (mt == 11) {
                // RFC 5246 §7.4.2: TLS 1.2 Certificate
                const uint8_t* cp = msg.data() + 4;
                if (ml < 3u) { error = "TLS malformed Certificate"; return false; }
                const size_t list_len = (static_cast<size_t>(cp[0]) << 16) |
                                        (static_cast<size_t>(cp[1]) << 8) | cp[2];
                if (3u + list_len > ml) { error = "TLS truncated Certificate list"; return false; }
                size_t pos = 3u;
                const size_t list_end = 3u + list_len;
                std::vector<std::vector<uint8_t>> chain_der;
                while (pos + 3u <= list_end) {
                    const size_t clen = (static_cast<size_t>(cp[pos]) << 16) |
                                        (static_cast<size_t>(cp[pos + 1]) << 8) | cp[pos + 2];
                    pos += 3u;
                    if (pos + clen > list_end) { error = "TLS truncated Certificate entry"; return false; }
                    chain_der.emplace_back(cp + pos, cp + pos + clen);
                    pos += clen;
                }
                if (!verify_x509_chain_impl(chain_der, host, 0, error, nullptr, &leaf_cert)) {
                    return false;
                }
                got_cert = true;
            } else if (mt == 12) {
                // ServerKeyExchange (ECDHE named_curve) + signature verification (RFC 5246 §7.4.3)
                if (!got_cert) { error = "TLS ServerKeyExchange without Certificate"; return false; }
                if (ml < 5u) { error = "TLS malformed ServerKeyExchange"; return false; }
                const uint8_t* b = msg.data() + 4;
                if (b[0] != 3) { error = "TLS unsupported EC curve type"; return false; }
                const uint16_t curve = abi::rd_be16(b + 1);
                const size_t plen = b[3];
                const size_t params_len = 4u + plen;
                if (params_len + 4u > ml) { error = "TLS truncated ServerKeyExchange signature"; return false; }
                const uint16_t sig_scheme = abi::rd_be16(b + params_len);
                const size_t sig_len = abi::rd_be16(b + params_len + 2u);
                if (params_len + 4u + sig_len > ml) { error = "TLS truncated ServerKeyExchange signature"; return false; }

                std::vector<uint8_t> signed_params(64u + params_len);
                std::memcpy(signed_params.data(), client_rnd, 32u);
                std::memcpy(signed_params.data() + 32u, server_rnd, 32u);
                std::memcpy(signed_params.data() + 64u, b, params_len);
                if (!verify_tls_sig_scheme(leaf_cert, sig_scheme,
                                           signed_params.data(), signed_params.size(),
                                           b + params_len + 4u, sig_len)) {
                    error = "TLS ServerKeyExchange signature verification failed";
                    return false;
                }

                if (curve == 0x001d && plen == 32) {
                    if (!crypto::x25519(pms, x25519_priv, b + 4)) {
                        error = "TLS x25519 shared secret failed";
                        return false;
                    }
                    cke_pub.assign(x25519_pub, x25519_pub + 32);
                    got_ske = true;
#ifdef BRWSR_HAS_P256
                } else if (curve == 0x0017 && plen == crypto::kP256Pub) {
                    if (!crypto::p256_shared(pms, p256_priv, b + 4)) {
                        error = "TLS p256 shared secret failed";
                        return false;
                    }
                    cke_pub.assign(p256_pub, p256_pub + sizeof(p256_pub));
                    got_ske = true;
#endif
                } else {
                    error = "TLS unsupported ECDHE named curve";
                    return false;
                }
            } else if (mt == 13) {
                got_cert_req = true;
            } else if (mt == 14) {
                got_shd = true;
            }
        }
        if (!got_cert || !got_ske) {
            error = "TLS missing Certificate or ServerKeyExchange";
            return false;
        }

        if (got_cert_req) {
            static constexpr uint8_t kEmptyCert[7] = { 11, 0, 0, 3, 0, 0, 0 };
            transcript256.update(kEmptyCert, sizeof(kEmptyCert));
            transcript384.update(kEmptyCert, sizeof(kEmptyCert));
            if (!send_record(22, kEmptyCert, sizeof(kEmptyCert), false, cancel, deadline_ms)) {
                error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send Certificate failed";
                return false;
            }
        }

        // Send ClientKeyExchange
        std::vector<uint8_t> cke;
        const size_t cke_body = 1 + cke_pub.size();
        cke.reserve(4 + cke_body);
        cke.push_back(16);
        cke.push_back(0);
        cke.push_back(static_cast<uint8_t>((cke_body >> 8) & 0xFF));
        cke.push_back(static_cast<uint8_t>(cke_body & 0xFF));
        cke.push_back(static_cast<uint8_t>(cke_pub.size()));
        cke.insert(cke.end(), cke_pub.begin(), cke_pub.end());
        transcript256.update(cke.data(), cke.size());
        transcript384.update(cke.data(), cke.size());
        if (!send_record(22, cke.data(), cke.size(), false, cancel, deadline_ms)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send ClientKeyExchange failed";
            return false;
        }

        auto snapshot_hash = [&](uint8_t out[48]) -> size_t {
            if (use_sha384) {
                crypto::Sha384 t = transcript384;
                t.final(out);
                return 48;
            }
            crypto::Sha256 t = transcript256;
            t.final(out);
            return 32;
        };

        uint8_t master[48]{};
        if (use_ems) {
            uint8_t shash[48]{};
            const size_t shlen = snapshot_hash(shash);
            tls12_prf(use_sha384, master, 48, pms, 32, "extended master secret", shash, shlen);
        } else {
            uint8_t seed[64];
            std::memcpy(seed, client_rnd, 32);
            std::memcpy(seed + 32, server_rnd, 32);
            tls12_prf(use_sha384, master, 48, pms, 32, "master secret", seed, 64);
        }
        crypto::wipe(pms, sizeof(pms));

        const size_t key_len = suite_key_len(cipher_suite);
        const size_t iv_len = is_chacha_suite(cipher_suite) ? 12u : 4u;
        uint8_t key_seed[64];
        std::memcpy(key_seed, server_rnd, 32);
        std::memcpy(key_seed + 32, client_rnd, 32);
        uint8_t key_block[2 * 32 + 2 * 12]{};
        tls12_prf(use_sha384, key_block, 2 * key_len + 2 * iv_len, master, 48, "key expansion", key_seed, 64);
        std::memcpy(c_key, key_block, key_len);
        std::memcpy(s_key, key_block + key_len, key_len);
        std::memset(c_iv, 0, sizeof(c_iv));
        std::memset(s_iv, 0, sizeof(s_iv));
        std::memcpy(c_iv, key_block + 2 * key_len, iv_len);
        std::memcpy(s_iv, key_block + 2 * key_len + iv_len, iv_len);
        crypto::wipe(key_block, sizeof(key_block));

        c_seq = s_seq = 0;
        is_tls12 = true;
        refresh_key_schedules();

        // Send ChangeCipherSpec
        static constexpr uint8_t kCcs = 1;
        if (!send_record(20, &kCcs, 1, false, cancel, deadline_ms)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send ChangeCipherSpec failed";
            return false;
        }

        // Send encrypted client Finished
        uint8_t cf_hash[48]{};
        const size_t cf_hlen = snapshot_hash(cf_hash);
        uint8_t cfin[16]{};
        cfin[0] = 20; cfin[1] = 0; cfin[2] = 0; cfin[3] = 12;
        tls12_prf(use_sha384, cfin + 4, 12, master, 48, "client finished", cf_hash, cf_hlen);
        transcript256.update(cfin, sizeof(cfin));
        transcript384.update(cfin, sizeof(cfin));
        if (!send_record(22, cfin, sizeof(cfin), true, cancel, deadline_ms)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send Finished failed";
            return false;
        }

        // Receive optional plaintext NewSessionTicket (RFC 5077) then ChangeCipherSpec
        for (;;) {
            uint8_t rtype = 0;
            std::vector<uint8_t> rec;
            if (!recv_record(rtype, rec, false, cancel, deadline_ms)) {
                error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS expected ChangeCipherSpec";
                return false;
            }
            if (rtype == 20) break;
            if (rtype == 21) {
                error = (rec.size() >= 2) ? ("TLS alert " + std::to_string(rec[1])) : "TLS alert during handshake";
                return false;
            }
            if (rtype == 22) {
                // RFC 5077: NewSessionTicket before CCS is included in handshake transcript
                transcript256.update(rec.data(), rec.size());
                transcript384.update(rec.data(), rec.size());
            }
        }

        // Receive encrypted server Finished
        uint8_t sf_rtype = 0;
        std::vector<uint8_t> sfin;
        if (!recv_record(sf_rtype, sfin, true, cancel, deadline_ms) || sf_rtype != 22 ||
            sfin.size() != 16 || sfin[0] != 20 || sfin[1] != 0 || sfin[2] != 0 || sfin[3] != 12) {
            error = (sf_rtype == 21 && sfin.size() >= 2)
                        ? ("TLS alert " + std::to_string(sfin[1]))
                        : (cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS invalid server Finished");
            return false;
        }
        uint8_t sf_hash[48]{}, expected_sf[12]{};
        const size_t sf_hlen = snapshot_hash(sf_hash);
        tls12_prf(use_sha384, expected_sf, 12, master, 48, "server finished", sf_hash, sf_hlen);
        crypto::wipe(master, sizeof(master));
        uint8_t diff = 0;
        for (size_t i = 0; i < 12; ++i) diff |= (sfin[4 + i] ^ expected_sf[i]);
        if (diff != 0) {
            error = "TLS server Finished MAC mismatch";
            return false;
        }

        native_ready = true;
        return true;
    }
};

TlsStream::TlsStream() : _impl(std::make_unique<Impl>()) {}
TlsStream::~TlsStream() { close(); }

bool TlsStream::connect(int sock_fd, const std::string& host, std::string& error, bool offer_h2) {
    return connect(sock_fd, host, error, offer_h2, 443, CancelToken{}, 5000);
}

bool TlsStream::connect(int sock_fd, const std::string& host, std::string& error, bool offer_h2,
                        uint16_t port, const CancelToken& cancel, int timeout_ms) {
    _impl->fd = sock_fd;
    _impl->is_nonblock = false;
    if (host.empty() || host.size() > 255) { error = "TLS invalid hostname"; return false; }
    if (cancel.is_cancelled()) { error = "TLS handshake cancelled"; return false; }

    int orig_flags = sockets::get_flags(sock_fd);
    _impl->is_nonblock = (orig_flags >= 0 && (orig_flags & sockets::kNonblocking) != 0);

#ifdef BRWSR_HAS_OPENSSL
    SSL_CTX* shared_ctx = get_shared_ssl_ctx();
    if (!shared_ctx) { error = "SSL_CTX_new failed"; return false; }
    _impl->ssl = SSL_new(shared_ctx);
    if (!_impl->ssl) { error = "SSL_new failed"; return false; }
    if (offer_h2) {
        static constexpr unsigned char kAlpn[] = { 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
        SSL_set_alpn_protos(_impl->ssl, kAlpn, sizeof(kAlpn));
    }
    SSL_set_fd(_impl->ssl, sock_fd);

    // Session resumption ticket FIFO queue keyed by (lowercase host, port)
    _impl->session_key.clear();
    _impl->session_key.reserve(host.size() + 8);
    for (char c : host) {
        _impl->session_key.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c);
    }
    _impl->session_key.push_back(':');
    _impl->session_key += std::to_string(port);
    if (g_ssl_key_ex_idx >= 0) {
        SSL_set_ex_data(_impl->ssl, g_ssl_key_ex_idx, &_impl->session_key);
    }
    if (SSL_SESSION* cached_sess = g_ssl_session_cache.pop(_impl->session_key)) {
        SSL_set_session(_impl->ssl, cached_sess);
        SSL_SESSION_free(cached_sess);
    }

    // RFC 6125 / RFC 9110: enforce hostname or IP literal SAN verification
    struct in_addr v4{};
    struct in6_addr v6{};
    const bool is_ip = (::inet_pton(AF_INET, host.c_str(), &v4) == 1) ||
                       (::inet_pton(AF_INET6, host.c_str(), &v6) == 1);
    if (is_ip) {
        X509_VERIFY_PARAM* param = SSL_get0_param(_impl->ssl);
        if (!param || X509_VERIFY_PARAM_set1_ip_asc(param, host.c_str()) != 1) {
            error = "TLS IP verification setup failed";
            close();
            return false;
        }
    } else {
        SSL_set_tlsext_host_name(_impl->ssl, host.c_str());
        SSL_set_hostflags(_impl->ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
#if OPENSSL_VERSION_MAJOR >= 4
        // OpenSSL 4 deprecates SSL_set1_host(): same SAN dNSName reference identifier, DNS names only
        if (SSL_set1_dnsname(_impl->ssl, host.c_str()) != 1) {
#else
        if (SSL_set1_host(_impl->ssl, host.c_str()) != 1) {
#endif
            error = "TLS hostname verification setup failed";
            close();
            return false;
        }
    }

    // Non-blocking handshake loop with <=50 ms cancel-aware poll slices.
    // Avoid changing the socket mode when it is already nonblocking.
    if (!_impl->is_nonblock && orig_flags >= 0) {
        sockets::set_flags(sock_fd, orig_flags | sockets::kNonblocking);
    }
    const int64_t deadline_ms = tls_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
    bool hs_ok = false;
    bool cancelled = false;
    bool timed_out = false;
    for (;;) {
        if (cancel.is_cancelled()) { cancelled = true; break; }
        int r = SSL_connect(_impl->ssl);
        if (r == 1) {
            hs_ok = true;
            break;
        }
        int err = SSL_get_error(_impl->ssl, r);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            short ev = (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
            if (!wait_fd_cancelable(sock_fd, ev, cancel, deadline_ms, &cancelled, &timed_out)) {
                break;
            }
            continue;
        }
        break;
    }
    if (!_impl->is_nonblock && orig_flags >= 0) {
        sockets::set_flags(sock_fd, orig_flags);
    }

    if (!hs_ok) {
        _impl->io_error = true;
        if (cancelled) {
            error = "TLS handshake cancelled";
        } else if (timed_out) {
            error = "TLS handshake timed out";
        } else {
            long vr = SSL_get_verify_result(_impl->ssl);
            error = (vr != X509_V_OK) ? ("TLS certificate verification failed: " + std::string(X509_verify_cert_error_string(vr)))
                                      : "TLS handshake failed";
        }
        close();
        return false;
    }
    if (SSL_get_verify_result(_impl->ssl) != X509_V_OK) {
        _impl->io_error = true;
        error = "TLS certificate verification failed";
        close();
        return false;
    }
    return true;
#else
    (void)port;
    return _impl->native_handshake(host, error, offer_h2, cancel, timeout_ms);
#endif
}

size_t TlsStream::pending() const {
#ifdef BRWSR_HAS_OPENSSL
    if (_impl->ssl) {
        int p = SSL_pending(_impl->ssl);
        return p > 0 ? static_cast<size_t>(p) : 0;
    }
#else
    if (_impl->rx_off < _impl->rx_plain.size()) return _impl->rx_plain.size() - _impl->rx_off;
#endif
    return 0;
}

bool TlsStream::first_byte_timed_out() const { return _impl && _impl->first_byte_timeout; }

std::string TlsStream::negotiated_alpn() const {
#ifdef BRWSR_HAS_OPENSSL
    if (_impl->ssl) {
        const unsigned char* data = nullptr;
        unsigned int len = 0;
        SSL_get0_alpn_selected(_impl->ssl, &data, &len);
        if (data && len > 0) return std::string(reinterpret_cast<const char*>(data), len);
    }
    return {};
#else
    return _impl->negotiated_alpn_proto;
#endif
}

ssize_t TlsStream::read(uint8_t* buf, size_t len) {
#ifdef BRWSR_HAS_OPENSSL
    if (!_impl->ssl) return -1;
    int r = SSL_read(_impl->ssl, buf, static_cast<int>(len));
    if (r < 0) _impl->io_error = true;
    return r < 0 ? -1 : r;
#else
    if (!_impl->native_ready) return -1;
    if (_impl->rx_off < _impl->rx_plain.size()) {
        size_t avail = _impl->rx_plain.size() - _impl->rx_off;
        size_t take = avail < len ? avail : len;
        std::memcpy(buf, _impl->rx_plain.data() + _impl->rx_off, take);
        _impl->rx_off += take;
        if (_impl->rx_off == _impl->rx_plain.size()) {
            _impl->rx_plain.clear();
            _impl->rx_off = 0;
        }
        return static_cast<ssize_t>(take);
    }
    for (;;) {
        uint8_t rtype = 0;
        std::vector<uint8_t> rec;
        if (!_impl->recv_record(rtype, rec, true)) return 0;
        if (rtype == 23) {
            if (rec.empty()) continue;
            size_t take = rec.size() < len ? rec.size() : len;
            std::memcpy(buf, rec.data(), take);
            if (take < rec.size()) {
                _impl->rx_plain.assign(rec.begin() + static_cast<ptrdiff_t>(take), rec.end());
                _impl->rx_off = 0;
            }
            return static_cast<ssize_t>(take);
        }
        if (rtype == 21) return 0;
    }
#endif
}

ssize_t TlsStream::write(const uint8_t* buf, size_t len) {
#ifdef BRWSR_HAS_OPENSSL
    if (!_impl->ssl) return -1;
    int w = SSL_write(_impl->ssl, buf, static_cast<int>(len));
    if (w < 0) _impl->io_error = true;
    return w < 0 ? -1 : w;
#else
    if (!_impl->native_ready) return -1;
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = (len - sent > 16384) ? 16384 : (len - sent);
        if (!_impl->send_record(23, buf + sent, chunk, true)) return -1;
        sent += chunk;
    }
    return static_cast<ssize_t>(sent);
#endif
}

ssize_t TlsStream::read_cancelable(uint8_t* buf, size_t len, const CancelToken& cancel, int timeout_ms,
                                   bool* out_cancelled, bool* out_timed_out) {
    if (out_cancelled) *out_cancelled = false;
    if (out_timed_out) *out_timed_out = false;
    if (cancel.is_cancelled()) {
        if (out_cancelled) *out_cancelled = true;
        return -1;
    }
#ifdef BRWSR_HAS_OPENSSL
    if (!_impl->ssl || _impl->fd < 0) return -1;
    if (SSL_pending(_impl->ssl) > 0) {
        int r = SSL_read(_impl->ssl, buf, static_cast<int>(len));
        if (r < 0) { _impl->io_error = true; return -1; }
        return r;
    }
    const int64_t deadline_ms = tls_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    int orig_flags = -1;
    if (!_impl->is_nonblock) {
        orig_flags = sockets::get_flags(_impl->fd);
        if (orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
            sockets::set_flags(_impl->fd, orig_flags | sockets::kNonblocking);
        } else if (orig_flags >= 0) {
            _impl->is_nonblock = true;
        }
    }
    ssize_t ret = -1;
    for (;;) {
        if (cancel.is_cancelled()) {
            if (out_cancelled) *out_cancelled = true;
            ret = -1;
            break;
        }
        int r = SSL_read(_impl->ssl, buf, static_cast<int>(len));
        if (r > 0) {
            ret = r;
            break;
        }
        int err = SSL_get_error(_impl->ssl, r);
        if (err == SSL_ERROR_ZERO_RETURN) {
            ret = 0;
            break;
        }
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            short ev = (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
            if (!wait_fd_cancelable(_impl->fd, ev, cancel, deadline_ms, out_cancelled, out_timed_out)) {
                ret = -1;
                break;
            }
            continue;
        }
        if (r == 0 && err == SSL_ERROR_SYSCALL && errno == 0) {
            ret = 0;
            break;
        }
        _impl->io_error = true;
        ret = -1;
        break;
    }
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
        sockets::set_flags(_impl->fd, orig_flags);
    }
    return ret;
#else
    if (!_impl->native_ready || _impl->fd < 0) return -1;
    if (_impl->rx_off < _impl->rx_plain.size()) {
        return read(buf, len);
    }
    const int64_t deadline_ms = tls_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    for (;;) {
        if (_impl->nb_raw_rx.empty()) {
            if (!wait_fd_cancelable(_impl->fd, POLLIN, cancel, deadline_ms, out_cancelled, out_timed_out)) {
                return -1;
            }
        }
        uint8_t rtype = 0;
        std::vector<uint8_t> rec;
        if (!_impl->recv_record(rtype, rec, true, cancel, deadline_ms)) {
            if (cancel.is_cancelled()) {
                if (out_cancelled) *out_cancelled = true;
                return -1;
            }
            if (tls_monotonic_ms() >= deadline_ms) {
                if (out_timed_out) *out_timed_out = true;
                return -1;
            }
            return 0;
        }
        if (rtype == 23) {
            if (rec.empty()) continue;
            size_t take = rec.size() < len ? rec.size() : len;
            std::memcpy(buf, rec.data(), take);
            if (take < rec.size()) {
                _impl->rx_plain.assign(rec.begin() + static_cast<ptrdiff_t>(take), rec.end());
                _impl->rx_off = 0;
            }
            return static_cast<ssize_t>(take);
        }
        if (rtype == 21) return 0;
    }
#endif
}

ssize_t TlsStream::write_cancelable(const uint8_t* buf, size_t len, const CancelToken& cancel, int timeout_ms,
                                    bool* out_cancelled, bool* out_timed_out) {
    if (out_cancelled) *out_cancelled = false;
    if (out_timed_out) *out_timed_out = false;
    if (cancel.is_cancelled()) {
        if (out_cancelled) *out_cancelled = true;
        return -1;
    }
#ifdef BRWSR_HAS_OPENSSL
    if (!_impl->ssl || _impl->fd < 0) return -1;
    const int64_t deadline_ms = tls_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    int orig_flags = -1;
    if (!_impl->is_nonblock) {
        orig_flags = sockets::get_flags(_impl->fd);
        if (orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
            sockets::set_flags(_impl->fd, orig_flags | sockets::kNonblocking);
        } else if (orig_flags >= 0) {
            _impl->is_nonblock = true;
        }
    }
    ssize_t ret = -1;
    for (;;) {
        if (cancel.is_cancelled()) {
            if (out_cancelled) *out_cancelled = true;
            ret = -1;
            break;
        }
        int w = SSL_write(_impl->ssl, buf, static_cast<int>(len));
        if (w > 0) {
            ret = w;
            break;
        }
        int err = SSL_get_error(_impl->ssl, w);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            short ev = (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
            if (!wait_fd_cancelable(_impl->fd, ev, cancel, deadline_ms, out_cancelled, out_timed_out)) {
                ret = -1;
                break;
            }
            continue;
        }
        _impl->io_error = true;
        ret = -1;
        break;
    }
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
        sockets::set_flags(_impl->fd, orig_flags);
    }
    return ret;
#else
    if (!_impl->native_ready || _impl->fd < 0) return -1;
    const int64_t deadline_ms = tls_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = (len - sent > 16384) ? 16384 : (len - sent);
        if (!_impl->send_record(23, buf + sent, chunk, true, cancel, deadline_ms)) {
            if (cancel.is_cancelled() && out_cancelled) *out_cancelled = true;
            else if (tls_monotonic_ms() >= deadline_ms && out_timed_out) *out_timed_out = true;
            return -1;
        }
        sent += chunk;
    }
    return static_cast<ssize_t>(sent);
#endif
}

TlsIoResult TlsStream::try_read_nonblock(uint8_t* buf, size_t len, size_t& out_bytes) {
    out_bytes = 0;
#ifdef BRWSR_HAS_OPENSSL
    if (!_impl->ssl) return TlsIoResult::Error;
    int r = SSL_read(_impl->ssl, buf, static_cast<int>(len));
    if (r > 0) {
        out_bytes = static_cast<size_t>(r);
        return TlsIoResult::Ok;
    }
    int err = SSL_get_error(_impl->ssl, r);
    if (err == SSL_ERROR_WANT_READ) return TlsIoResult::WantRead;
    if (err == SSL_ERROR_WANT_WRITE) return TlsIoResult::WantWrite;
    if (err == SSL_ERROR_ZERO_RETURN || (r == 0 && err == SSL_ERROR_SYSCALL && errno == 0)) {
        return TlsIoResult::Eof;
    }
    _impl->io_error = true;
    return TlsIoResult::Error;
#else
    if (!_impl->native_ready || _impl->fd < 0) return TlsIoResult::Error;
    if (_impl->rx_off < _impl->rx_plain.size()) {
        size_t avail = _impl->rx_plain.size() - _impl->rx_off;
        size_t take = avail < len ? avail : len;
        std::memcpy(buf, _impl->rx_plain.data() + _impl->rx_off, take);
        _impl->rx_off += take;
        if (_impl->rx_off == _impl->rx_plain.size()) {
            _impl->rx_plain.clear();
            _impl->rx_off = 0;
        }
        out_bytes = take;
        return TlsIoResult::Ok;
    }
    for (;;) {
        uint8_t tmp[4096];
        ssize_t r = sockets::recv(_impl->fd, tmp, sizeof(tmp), 0);
        if (r > 0) {
            _impl->nb_raw_rx.insert(_impl->nb_raw_rx.end(), tmp, tmp + r);
        } else if (r == 0) {
            if (_impl->nb_raw_rx.empty()) return TlsIoResult::Eof;
            return TlsIoResult::Error;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (_impl->nb_raw_rx.size() < 5) return TlsIoResult::WantRead;
            } else if (errno == EINTR) {
                continue;
            } else {
                return TlsIoResult::Error;
            }
        }
        while (_impl->nb_raw_rx.size() >= 5) {
            const size_t rec_len = (static_cast<size_t>(_impl->nb_raw_rx[3]) << 8) | _impl->nb_raw_rx[4];
            if (rec_len > 18432) return TlsIoResult::Error;
            if (_impl->nb_raw_rx.size() < 5 + rec_len) return TlsIoResult::WantRead;
            uint8_t hdr[5];
            std::memcpy(hdr, _impl->nb_raw_rx.data(), 5);
            uint8_t rtype = 0;
            std::vector<uint8_t> rec;
            bool ok = _impl->decrypt_record_payload(hdr, _impl->nb_raw_rx.data() + 5, rec_len, rtype, rec, true);
            _impl->nb_raw_rx.erase(_impl->nb_raw_rx.begin(),
                                   _impl->nb_raw_rx.begin() + static_cast<ptrdiff_t>(5 + rec_len));
            if (!ok) return TlsIoResult::Error;
            if (rtype == 23 && !rec.empty()) {
                size_t take = rec.size() < len ? rec.size() : len;
                std::memcpy(buf, rec.data(), take);
                if (take < rec.size()) {
                    _impl->rx_plain.assign(rec.begin() + static_cast<ptrdiff_t>(take), rec.end());
                    _impl->rx_off = 0;
                }
                out_bytes = take;
                return TlsIoResult::Ok;
            }
            if (rtype == 21) return TlsIoResult::Eof;
        }
    }
#endif
}

TlsIoResult TlsStream::try_write_nonblock(const uint8_t* buf, size_t len, size_t& out_bytes) {
    out_bytes = 0;
    if (len == 0) return TlsIoResult::Ok;
#ifdef BRWSR_HAS_OPENSSL
    if (!_impl->ssl) return TlsIoResult::Error;
    int w = SSL_write(_impl->ssl, buf, static_cast<int>(len));
    if (w > 0) {
        out_bytes = static_cast<size_t>(w);
        return TlsIoResult::Ok;
    }
    int err = SSL_get_error(_impl->ssl, w);
    if (err == SSL_ERROR_WANT_WRITE) return TlsIoResult::WantWrite;
    if (err == SSL_ERROR_WANT_READ) return TlsIoResult::WantRead;
    _impl->io_error = true;
    return TlsIoResult::Error;
#else
    if (!_impl->native_ready || _impl->fd < 0) return TlsIoResult::Error;
    if (_impl->nb_tx_off >= _impl->nb_raw_tx.size()) {
        size_t chunk = (len > 16384) ? 16384 : len;
        if (!_impl->build_record(23, buf, chunk, true, _impl->nb_raw_tx)) return TlsIoResult::Error;
        _impl->nb_tx_off = 0;
        out_bytes = chunk;
    }
    while (_impl->nb_tx_off < _impl->nb_raw_tx.size()) {
        ssize_t w = sockets::send(_impl->fd, _impl->nb_raw_tx.data() + _impl->nb_tx_off,
                           _impl->nb_raw_tx.size() - _impl->nb_tx_off, 0);
        if (w > 0) {
            _impl->nb_tx_off += static_cast<size_t>(w);
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return (out_bytes > 0) ? TlsIoResult::Ok : TlsIoResult::WantWrite;
        } else {
            return TlsIoResult::Error;
        }
    }
    _impl->nb_raw_tx.clear();
    _impl->nb_tx_off = 0;
    return TlsIoResult::Ok;
#endif
}

TlsIdleState TlsStream::check_idle_alive() {
    if (_impl->fd < 0) return TlsIdleState::Dead;
#ifdef BRWSR_HAS_OPENSSL
    if (!_impl->ssl) return TlsIdleState::Dead;
    if (SSL_pending(_impl->ssl) > 0) return TlsIdleState::HasAppData;

    auto pfd = sockets::poll_fd(_impl->fd, POLLIN);
    int pr = sockets::poll(&pfd, 1, 0);
    if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return TlsIdleState::Dead;
    if (pr == 0 || (pfd.revents & POLLIN) == 0) return TlsIdleState::Alive;

    // Socket has readable TLS records: drain non-application records (e.g. TLS 1.3 NewSessionTicket)
    // via non-blocking SSL_peek without consuming application bytes.
    int orig_flags = -1;
    if (!_impl->is_nonblock) {
        orig_flags = sockets::get_flags(_impl->fd);
        if (orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
            sockets::set_flags(_impl->fd, orig_flags | sockets::kNonblocking);
        } else if (orig_flags >= 0) {
            _impl->is_nonblock = true;
        }
    }
    uint8_t b = 0;
    int r = SSL_peek(_impl->ssl, &b, 1);
    int err = (r <= 0) ? SSL_get_error(_impl->ssl, r) : SSL_ERROR_NONE;
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
        sockets::set_flags(_impl->fd, orig_flags);
    }

    if (r > 0) return TlsIdleState::HasAppData;
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        // Only post-handshake control records (NewSessionTicket) were present and cleanly drained!
        return TlsIdleState::Alive;
    }
    _impl->io_error = true;
    return TlsIdleState::Dead;
#else
    if (!_impl->native_ready) return TlsIdleState::Dead;
    if (_impl->rx_off < _impl->rx_plain.size()) return TlsIdleState::HasAppData;

    auto pfd = sockets::poll_fd(_impl->fd, POLLIN);
    int pr = sockets::poll(&pfd, 1, 0);
    if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return TlsIdleState::Dead;
    if (pr == 0 || (pfd.revents & POLLIN) == 0) return TlsIdleState::Alive;

    // Drain any TLS 1.3 NewSessionTicket (handshake type 22) records cleanly without blocking.
    int orig_flags = -1;
    if (!_impl->is_nonblock) {
        orig_flags = sockets::get_flags(_impl->fd);
        if (orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
            sockets::set_flags(_impl->fd, orig_flags | sockets::kNonblocking);
        } else if (orig_flags >= 0) {
            _impl->is_nonblock = true;
        }
    }
    uint8_t dummy = 0;
    size_t got = 0;
    TlsIoResult res = try_read_nonblock(&dummy, 1, got);
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & sockets::kNonblocking) == 0) {
        sockets::set_flags(_impl->fd, orig_flags);
    }
    if (res == TlsIoResult::WantRead || res == TlsIoResult::WantWrite) {
        return TlsIdleState::Alive;
    }
    if (res == TlsIoResult::Ok && got > 0) {
        // Push the 1 peeked byte back to the front of rx_plain
        _impl->rx_plain.insert(_impl->rx_plain.begin() + static_cast<ptrdiff_t>(_impl->rx_off), dummy);
        return TlsIdleState::HasAppData;
    }
    return TlsIdleState::Dead;
#endif
}

void TlsStream::close() {
#ifdef BRWSR_HAS_OPENSSL
    if (_impl->ssl) {
        if (g_ssl_key_ex_idx >= 0) {
            SSL_set_ex_data(_impl->ssl, g_ssl_key_ex_idx, nullptr);
        }
        if (!_impl->io_error) SSL_shutdown(_impl->ssl);
        SSL_free(_impl->ssl);
        _impl->ssl = nullptr;
    }
    if (_impl->ctx) {
        SSL_CTX_free(_impl->ctx);
        _impl->ctx = nullptr;
    }
    _impl->io_error = false;
    _impl->session_key.clear();
#endif
    _impl->c_gcm.reset();
    _impl->s_gcm.reset();
    _impl->nb_raw_rx.clear();
    _impl->nb_raw_tx.clear();
    _impl->nb_tx_off = 0;
    _impl->rx_plain.clear();
    _impl->rx_off = 0;
    _impl->native_ready = false;
    _impl->is_tls12 = false;
    _impl->negotiated_alpn_proto.clear();
    _impl->is_nonblock = false;
    _impl->fd = -1;
}

bool tls_fill_csprng(uint8_t* out, size_t n) {
    return fill_random(out, n);
}

bool tls_add_trusted_root_ca_der(const uint8_t* der, size_t len) {
    ParsedX509 cert;
    if (!parse_x509_der(der, len, cert)) return false;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_root_ca_store.mu);
#endif
    g_root_ca_store.extra_roots.push_back(std::move(cert));
    return true;
}

size_t tls_add_trusted_root_ca_pem(std::string_view pem) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_root_ca_store.mu);
#endif
    const size_t before = g_root_ca_store.extra_roots.size();
    g_root_ca_store.parse_pem_into(pem, g_root_ca_store.extra_roots);
    return g_root_ca_store.extra_roots.size() - before;
}

void tls_clear_extra_root_cas() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_root_ca_store.mu);
#endif
    g_root_ca_store.extra_roots.clear();
}

bool verify_x509_chain(const std::vector<std::vector<uint8_t>>& cert_chain_der,
                       std::string_view hostname,
                       int64_t now_epoch,
                       std::string& error,
                       const std::vector<std::vector<uint8_t>>* custom_roots) {
    return verify_x509_chain_impl(cert_chain_der, hostname, now_epoch, error, custom_roots, nullptr);
}

} // namespace brwsr
