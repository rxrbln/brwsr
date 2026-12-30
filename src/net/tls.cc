// TLS 1.2 & 1.3 client over krnl crypto (X25519/P-256 + AES-128/256-GCM/ChaCha20-Poly1305 + SHA-256/384) with optional OpenSSL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/tls.h"

#include "abi/endian.h"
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

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifdef BRWSR_HAS_OPENSSL
#include <deque>
#include <list>
#include <mutex>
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
        struct pollfd pfd{fd, events, 0};
        int pr = ::poll(&pfd, 1, slice);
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
        ssize_t r = ::recv(fd, dst + got, n - got, 0);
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
        ssize_t w = ::send(fd, src + sent, n - sent, 0);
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

void fill_random(uint8_t* out, size_t n) {
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < n) {
            ssize_t r = ::read(fd, out + got, n - got);
            if (r <= 0) break;
            got += static_cast<size_t>(r);
        }
        ::close(fd);
        if (got == n) return;
    }
    uint64_t s = 0x9E3779B97F4A7C15ULL ^ reinterpret_cast<uintptr_t>(out);
    for (size_t i = 0; i < n; ++i) {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        out[i] = static_cast<uint8_t>((s * 0x2545F4914F6CDD1DULL) >> 56);
    }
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
            SSL_CTX_set_default_verify_paths(c);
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
    bool finish_tls13(const uint8_t shared[32], H& transcript, std::vector<uint8_t>& hs_buf,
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
            }
            if (mt == 20) {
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
        negotiated_alpn_proto.clear();
        is_tls12 = false;
        const int64_t deadline_ms = (timeout_ms > 0) ? (tls_monotonic_ms() + timeout_ms) : 0;
        // Batch all 128 bytes of entropy into a single /dev/urandom open/read/close.
        uint8_t rnd_pool[128];
        fill_random(rnd_pool, sizeof(rnd_pool));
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
        // signature_algorithms
        static constexpr uint16_t kSigAlgs[] = {
            0x0403, 0x0503, 0x0804, 0x0805, 0x0806, 0x0807, 0x0401, 0x0501, 0x0601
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
                return finish_tls13<crypto::Sha384>(shared, transcript384, hs_buf, cancel, deadline_ms, error);
            }
            return finish_tls13<crypto::Sha256>(shared, transcript256, hs_buf, cancel, deadline_ms, error);
        }

        // Branch 2: TLS 1.2 ECDHE (RFC 5246 + RFC 4492 + RFC 5288 / RFC 7905)
        if (selected_ver != 0x0303 || !is_tls12_suite(cipher_suite)) {
            error = "TLS server selected unsupported version or cipher suite";
            return false;
        }
        const bool use_sha384 = is_sha384_suite(cipher_suite);

        bool got_ske = false, got_cert_req = false, got_shd = false;
        uint8_t pms[32]{};
        std::vector<uint8_t> cke_pub;
        while (!got_shd) {
            std::vector<uint8_t> msg;
            if (!recv_hs_msg(hs_buf, msg, false, cancel, deadline_ms, error)) return false;
            transcript256.update(msg.data(), msg.size());
            transcript384.update(msg.data(), msg.size());
            const uint8_t mt = msg[0];
            const size_t ml = msg.size() - 4;
            if (mt == 12) {
                // ServerKeyExchange (ECDHE named_curve)
                if (ml < 5) { error = "TLS malformed ServerKeyExchange"; return false; }
                const uint8_t* b = msg.data() + 4;
                if (b[0] != 3) { error = "TLS unsupported EC curve type"; return false; }
                const uint16_t curve = abi::rd_be16(b + 1);
                const size_t plen = b[3];
                if (4 + plen > ml) { error = "TLS truncated ServerKeyExchange"; return false; }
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
        if (!got_ske) {
            error = "TLS missing ServerKeyExchange";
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

    int orig_flags = ::fcntl(sock_fd, F_GETFL, 0);
    _impl->is_nonblock = (orig_flags >= 0 && (orig_flags & O_NONBLOCK) != 0);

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
        if (SSL_set1_host(_impl->ssl, host.c_str()) != 1) {
            error = "TLS hostname verification setup failed";
            close();
            return false;
        }
    }

    // Non-blocking handshake loop with <=50 ms cancel-aware poll slices.
    // Zero fcntl() syscalls when socket is already permanently O_NONBLOCK.
    if (!_impl->is_nonblock && orig_flags >= 0) {
        ::fcntl(sock_fd, F_SETFL, orig_flags | O_NONBLOCK);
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
        ::fcntl(sock_fd, F_SETFL, orig_flags);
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
        orig_flags = ::fcntl(_impl->fd, F_GETFL, 0);
        if (orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
            ::fcntl(_impl->fd, F_SETFL, orig_flags | O_NONBLOCK);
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
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
        ::fcntl(_impl->fd, F_SETFL, orig_flags);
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
        orig_flags = ::fcntl(_impl->fd, F_GETFL, 0);
        if (orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
            ::fcntl(_impl->fd, F_SETFL, orig_flags | O_NONBLOCK);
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
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
        ::fcntl(_impl->fd, F_SETFL, orig_flags);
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
        ssize_t r = ::recv(_impl->fd, tmp, sizeof(tmp), 0);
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
        ssize_t w = ::send(_impl->fd, _impl->nb_raw_tx.data() + _impl->nb_tx_off,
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

    struct pollfd pfd{_impl->fd, POLLIN | POLLERR | POLLHUP, 0};
    int pr = ::poll(&pfd, 1, 0);
    if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return TlsIdleState::Dead;
    if (pr == 0 || (pfd.revents & POLLIN) == 0) return TlsIdleState::Alive;

    // Socket has readable TLS records: drain non-application records (e.g. TLS 1.3 NewSessionTicket)
    // via non-blocking SSL_peek without consuming application bytes.
    int orig_flags = -1;
    if (!_impl->is_nonblock) {
        orig_flags = ::fcntl(_impl->fd, F_GETFL, 0);
        if (orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
            ::fcntl(_impl->fd, F_SETFL, orig_flags | O_NONBLOCK);
        } else if (orig_flags >= 0) {
            _impl->is_nonblock = true;
        }
    }
    uint8_t b = 0;
    int r = SSL_peek(_impl->ssl, &b, 1);
    int err = (r <= 0) ? SSL_get_error(_impl->ssl, r) : SSL_ERROR_NONE;
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
        ::fcntl(_impl->fd, F_SETFL, orig_flags);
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

    struct pollfd pfd{_impl->fd, POLLIN | POLLERR | POLLHUP, 0};
    int pr = ::poll(&pfd, 1, 0);
    if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return TlsIdleState::Dead;
    if (pr == 0 || (pfd.revents & POLLIN) == 0) return TlsIdleState::Alive;

    // Drain any TLS 1.3 NewSessionTicket (handshake type 22) records cleanly without blocking.
    int orig_flags = -1;
    if (!_impl->is_nonblock) {
        orig_flags = ::fcntl(_impl->fd, F_GETFL, 0);
        if (orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
            ::fcntl(_impl->fd, F_SETFL, orig_flags | O_NONBLOCK);
        } else if (orig_flags >= 0) {
            _impl->is_nonblock = true;
        }
    }
    uint8_t dummy = 0;
    size_t got = 0;
    TlsIoResult res = try_read_nonblock(&dummy, 1, got);
    if (!_impl->is_nonblock && orig_flags >= 0 && (orig_flags & O_NONBLOCK) == 0) {
        ::fcntl(_impl->fd, F_SETFL, orig_flags);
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

} // namespace brwsr
