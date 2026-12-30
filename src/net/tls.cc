// TLS 1.3 client over krnl crypto (X25519 + ChaCha20-Poly1305/AES-GCM + SHA-256) with optional OpenSSL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/tls.h"

#include "abi/endian.h"
#include "crypto/aead.h"
#include "crypto/gcm.h"
#include "crypto/hmac.h"
#include "crypto/sha256.h"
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

#ifndef BRWSR_KRNL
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
#endif

bool read_exact_cancelable(int fd, uint8_t* dst, size_t n, const CancelToken& cancel, int64_t deadline_ms) {
    size_t got = 0;
    while (got < n) {
#ifndef BRWSR_KRNL
        if (cancel.gen != nullptr || deadline_ms > 0) {
            if (!wait_fd_cancelable(fd, POLLIN, cancel, deadline_ms)) return false;
        }
#else
        (void)cancel;
        (void)deadline_ms;
#endif
        ssize_t r = ::recv(fd, dst + got, n - got, 0);
        if (r < 0 && errno == EINTR) continue;
#ifndef BRWSR_KRNL
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (cancel.gen == nullptr && deadline_ms <= 0) {
                if (!wait_fd_cancelable(fd, POLLIN, cancel, tls_monotonic_ms() + 10000)) return false;
            }
            continue;
        }
#endif
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool write_all_cancelable(int fd, const uint8_t* src, size_t n, const CancelToken& cancel, int64_t deadline_ms) {
    size_t sent = 0;
    while (sent < n) {
#ifndef BRWSR_KRNL
        if (cancel.gen != nullptr || deadline_ms > 0) {
            if (!wait_fd_cancelable(fd, POLLOUT, cancel, deadline_ms)) return false;
        }
#else
        (void)cancel;
        (void)deadline_ms;
#endif
        ssize_t w = ::send(fd, src + sent, n - sent, 0);
        if (w < 0 && errno == EINTR) continue;
#ifndef BRWSR_KRNL
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (cancel.gen == nullptr && deadline_ms <= 0) {
                if (!wait_fd_cancelable(fd, POLLOUT, cancel, tls_monotonic_ms() + 10000)) return false;
            }
            continue;
        }
#endif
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

void hkdf_extract(uint8_t prk[32], const uint8_t* salt, size_t salt_len, const uint8_t* ikm, size_t ikm_len) {
    uint8_t zero[32]{};
    if (!salt || salt_len == 0) {
        salt = zero;
        salt_len = 32;
    }
    crypto::hmac<crypto::Sha256>(prk, salt, salt_len, ikm, ikm_len);
}

void hkdf_expand_label(uint8_t* out, size_t out_len, const uint8_t secret[32],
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

    uint8_t t[32]{};
    size_t t_len = 0, pos = 0;
    uint8_t ctr = 1;
    while (pos < out_len) {
        crypto::Hmac<crypto::Sha256> hm(secret, 32);
        if (t_len) hm.update(t, t_len);
        hm.update(info.data(), info.size());
        hm.update(&ctr, 1);
        hm.final(t);
        t_len = 32;
        size_t take = (out_len - pos < 32) ? (out_len - pos) : 32;
        std::memcpy(out + pos, t, take);
        pos += take;
        ++ctr;
    }
}

void derive_secret(uint8_t out[32], const uint8_t secret[32], const char* label, const uint8_t transcript_hash[32]) {
    hkdf_expand_label(out, 32, secret, label, transcript_hash, 32);
}

void make_nonce(uint8_t out[12], const uint8_t iv[12], uint64_t seq) {
    std::memcpy(out, iv, 12);
    for (int i = 0; i < 8; ++i)
        out[11 - i] ^= static_cast<uint8_t>((seq >> (8 * i)) & 0xFF);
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
    // Native krnl-crypto TLS 1.3 state (TLS_AES_128_GCM_SHA256 + TLS_CHACHA20_POLY1305_SHA256)
    bool     native_ready = false;
    uint16_t cipher_suite = 0x1301;
    uint8_t  c_key[32]{}, c_iv[12]{};
    uint8_t  s_key[32]{}, s_iv[12]{};
    uint64_t c_seq = 0, s_seq = 0;
    // Cached AES-GCM key schedules (rebuilt only when c_key/s_key change, not per-record)
    std::unique_ptr<crypto::AesGcm> c_gcm;
    std::unique_ptr<crypto::AesGcm> s_gcm;
    std::vector<uint8_t> rx_plain;
    size_t   rx_off = 0;
    // Non-blocking partial record assembly for native TLS 1.3
    std::vector<uint8_t> nb_raw_rx;
    std::vector<uint8_t> nb_raw_tx;
    size_t   nb_tx_off = 0;

    void refresh_key_schedules() {
        c_gcm.reset();
        s_gcm.reset();
        if (cipher_suite == 0x1301) {
            c_gcm = std::make_unique<crypto::AesGcm>(c_key, 16);
            s_gcm = std::make_unique<crypto::AesGcm>(s_key, 16);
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
        if (cipher_suite == 0x1301) {
            if (!c_gcm) c_gcm = std::make_unique<crypto::AesGcm>(c_key, 16);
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
        if (!decrypt || hdr[0] == 20) {
            out_type = hdr[0];
            out_payload.assign(raw, raw + rec_len);
            return true;
        }
        if (hdr[0] != 23 || rec_len < crypto::kAeadTag + 1) return false;
        uint8_t nonce[12];
        make_nonce(nonce, s_iv, s_seq++);
        std::vector<uint8_t> plain(rec_len - crypto::kAeadTag);
        bool ok = false;
        if (cipher_suite == 0x1301) {
            if (!s_gcm) s_gcm = std::make_unique<crypto::AesGcm>(s_key, 16);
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

    bool recv_record(uint8_t& out_type, std::vector<uint8_t>& out_payload, bool decrypt,
                     const CancelToken& cancel = {}, int64_t deadline_ms = 0) {
        uint8_t hdr[5];
        if (!read_exact_cancelable(fd, hdr, 5, cancel, deadline_ms)) return false;
        const size_t rec_len = (static_cast<size_t>(hdr[3]) << 8) | hdr[4];
        if (rec_len > 18432) return false;
        std::vector<uint8_t> raw(rec_len);
        if (rec_len && !read_exact_cancelable(fd, raw.data(), rec_len, cancel, deadline_ms)) return false;
        return decrypt_record_payload(hdr, raw.data(), rec_len, out_type, out_payload, decrypt);
    }

    bool native_handshake(const std::string& host, std::string& error,
                          const CancelToken& cancel, int timeout_ms) {
        const int64_t deadline_ms = (timeout_ms > 0) ? (tls_monotonic_ms() + timeout_ms) : 0;
        uint8_t priv[32], pub[32], rnd[32], sid[32];
        fill_random(priv, 32);
        fill_random(rnd, 32);
        fill_random(sid, 32);
        if (!crypto::x25519_public(pub, priv)) {
            error = "x25519 keygen failed";
            return false;
        }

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
        push_u16(exts, 0x000a); push_u16(exts, 4); push_u16(exts, 2); push_u16(exts, 0x001d);
        push_u16(exts, 0x000d); push_u16(exts, 12); push_u16(exts, 10);
        push_u16(exts, 0x0403); push_u16(exts, 0x0804); push_u16(exts, 0x0807); push_u16(exts, 0x0503); push_u16(exts, 0x0401);
        push_u16(exts, 0x002b); push_u16(exts, 3); exts.push_back(2); push_u16(exts, 0x0304);
        push_u16(exts, 0x0033); push_u16(exts, 38); push_u16(exts, 36); push_u16(exts, 0x001d); push_u16(exts, 32);
        exts.insert(exts.end(), pub, pub + 32);

        std::vector<uint8_t> ch;
        ch.push_back(1);
        ch.push_back(0); ch.push_back(0); ch.push_back(0);
        push_u16(ch, 0x0303);
        ch.insert(ch.end(), rnd, rnd + 32);
        ch.push_back(32);
        ch.insert(ch.end(), sid, sid + 32);
        push_u16(ch, 4);
        push_u16(ch, 0x1301);
        push_u16(ch, 0x1303);
        ch.push_back(1); ch.push_back(0);
        push_u16(ch, static_cast<uint16_t>(exts.size()));
        ch.insert(ch.end(), exts.begin(), exts.end());
        size_t ch_body = ch.size() - 4;
        ch[1] = static_cast<uint8_t>((ch_body >> 16) & 0xFF);
        ch[2] = static_cast<uint8_t>((ch_body >> 8) & 0xFF);
        ch[3] = static_cast<uint8_t>(ch_body & 0xFF);

        crypto::Sha256 transcript;
        transcript.update(ch.data(), ch.size());
        if (!send_record(22, ch.data(), ch.size(), false, cancel, deadline_ms)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send ClientHello failed";
            return false;
        }

        uint8_t rtype = 0;
        std::vector<uint8_t> sh;
        if (!recv_record(rtype, sh, false, cancel, deadline_ms) || rtype != 22 || sh.size() < 42 || sh[0] != 2) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS expected ServerHello";
            return false;
        }
        transcript.update(sh.data(), sh.size());

        size_t p = 4 + 2 + 32;
        if (p >= sh.size()) return false;
        size_t sid_len = sh[p++];
        if (p + sid_len + 3 > sh.size()) return false;
        cipher_suite = abi::rd_be16(sh.data() + p + sid_len);
        if (cipher_suite != 0x1301 && cipher_suite != 0x1303) {
            error = "TLS server selected unsupported cipher suite";
            return false;
        }
        const size_t key_len = (cipher_suite == 0x1301) ? 16u : 32u;
        p += sid_len + 2 + 1;
        if (p + 2 > sh.size()) return false;
        size_t ext_len = abi::rd_be16(sh.data() + p);
        p += 2;
        uint8_t srv_pub[32]{};
        bool got_key = false;
        size_t ext_end = (p + ext_len <= sh.size()) ? p + ext_len : sh.size();
        while (p + 4 <= ext_end) {
            uint16_t et = abi::rd_be16(sh.data() + p);
            uint16_t el = abi::rd_be16(sh.data() + p + 2);
            p += 4;
            if (p + el > ext_end) break;
            if (et == 0x0033 && el == 36 && abi::rd_be16(sh.data() + p) == 0x001d && abi::rd_be16(sh.data() + p + 2) == 32) {
                std::memcpy(srv_pub, sh.data() + p + 4, 32);
                got_key = true;
            }
            p += el;
        }
        if (!got_key) {
            error = "TLS server did not return x25519 key_share";
            return false;
        }

        uint8_t shared[32]{};
        if (!crypto::x25519(shared, priv, srv_pub)) {
            error = "TLS x25519 shared secret failed";
            return false;
        }

        uint8_t zero32[32]{}, empty_hash[32]{};
        crypto::Sha256().final(empty_hash);
        uint8_t early[32]{}, derived[32]{}, hs_secret[32]{};
        hkdf_extract(early, zero32, 32, zero32, 32);
        derive_secret(derived, early, "derived", empty_hash);
        hkdf_extract(hs_secret, derived, 32, shared, 32);

        uint8_t sh_hash[32]{};
        crypto::Sha256 t_copy = transcript;
        t_copy.final(sh_hash);

        uint8_t c_hs[32]{}, s_hs[32]{};
        derive_secret(c_hs, hs_secret, "c hs traffic", sh_hash);
        derive_secret(s_hs, hs_secret, "s hs traffic", sh_hash);
        hkdf_expand_label(c_key, key_len, c_hs, "key", nullptr, 0);
        hkdf_expand_label(c_iv, 12, c_hs, "iv", nullptr, 0);
        hkdf_expand_label(s_key, key_len, s_hs, "key", nullptr, 0);
        hkdf_expand_label(s_iv, 12, s_hs, "iv", nullptr, 0);
        c_seq = s_seq = 0;
        refresh_key_schedules();

        bool got_finished = false;
        std::vector<uint8_t> hs_buf;
        while (!got_finished) {
            std::vector<uint8_t> rec;
            if (!recv_record(rtype, rec, true, cancel, deadline_ms)) {
                error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS handshake record error";
                return false;
            }
            if (rtype == 20) continue;
            if (rtype == 21) { error = "TLS alert during handshake"; return false; }
            if (rtype != 22) continue;
            hs_buf.insert(hs_buf.end(), rec.begin(), rec.end());
            size_t off = 0;
            while (off + 4 <= hs_buf.size()) {
                uint8_t mt = hs_buf[off];
                size_t ml = (static_cast<size_t>(hs_buf[off + 1]) << 16) |
                            (static_cast<size_t>(hs_buf[off + 2]) << 8) | hs_buf[off + 3];
                if (off + 4 + ml > hs_buf.size()) break;
                if (mt == 20) {
                    if (ml != 32) { error = "TLS malformed Finished"; return false; }
                    uint8_t pre_hash[32]{}, s_fin_key[32]{}, expected_fin[32]{};
                    crypto::Sha256 t_pre = transcript;
                    t_pre.final(pre_hash);
                    hkdf_expand_label(s_fin_key, 32, s_hs, "finished", nullptr, 0);
                    crypto::hmac<crypto::Sha256>(expected_fin, s_fin_key, 32, pre_hash, 32);
                    uint8_t diff = 0;
                    for (size_t i = 0; i < 32; ++i) diff |= (hs_buf[off + 4 + i] ^ expected_fin[i]);
                    if (diff != 0) { error = "TLS server Finished MAC mismatch"; return false; }
                    transcript.update(hs_buf.data() + off, 4 + ml);
                    off += 4 + ml;
                    got_finished = true;
                    break;
                }
                transcript.update(hs_buf.data() + off, 4 + ml);
                off += 4 + ml;
            }
            hs_buf.erase(hs_buf.begin(), hs_buf.begin() + static_cast<ptrdiff_t>(off));
        }

        uint8_t sf_hash[32]{};
        crypto::Sha256 t_sf = transcript;
        t_sf.final(sf_hash);

        uint8_t fin_key[32]{}, verify[32]{};
        hkdf_expand_label(fin_key, 32, c_hs, "finished", nullptr, 0);
        crypto::hmac<crypto::Sha256>(verify, fin_key, 32, sf_hash, 32);
        uint8_t cfin[36];
        cfin[0] = 20; cfin[1] = 0; cfin[2] = 0; cfin[3] = 32;
        std::memcpy(cfin + 4, verify, 32);
        if (!send_record(22, cfin, sizeof(cfin), true, cancel, deadline_ms)) {
            error = cancel.is_cancelled() ? "TLS handshake cancelled" : "TLS send Finished failed";
            return false;
        }

        // Derive application traffic keys & cache AES-GCM key schedules once
        uint8_t d2[32]{}, master[32]{}, c_ap[32]{}, s_ap[32]{};
        derive_secret(d2, hs_secret, "derived", empty_hash);
        hkdf_extract(master, d2, 32, zero32, 32);
        derive_secret(c_ap, master, "c ap traffic", sf_hash);
        derive_secret(s_ap, master, "s ap traffic", sf_hash);
        hkdf_expand_label(c_key, key_len, c_ap, "key", nullptr, 0);
        hkdf_expand_label(c_iv, 12, c_ap, "iv", nullptr, 0);
        hkdf_expand_label(s_key, key_len, s_ap, "key", nullptr, 0);
        hkdf_expand_label(s_iv, 12, s_ap, "iv", nullptr, 0);
        c_seq = s_seq = 0;
        refresh_key_schedules();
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

#ifndef BRWSR_KRNL
    int orig_flags = ::fcntl(sock_fd, F_GETFL, 0);
    _impl->is_nonblock = (orig_flags >= 0 && (orig_flags & O_NONBLOCK) != 0);
#endif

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
    (void)offer_h2;
    (void)port;
    return _impl->native_handshake(host, error, cancel, timeout_ms);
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
#endif
    return {};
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
#ifdef BRWSR_KRNL
    (void)timeout_ms;
    return read(buf, len);
#elif defined(BRWSR_HAS_OPENSSL)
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
        if (!wait_fd_cancelable(_impl->fd, POLLIN, cancel, deadline_ms, out_cancelled, out_timed_out)) {
            return -1;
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
#ifdef BRWSR_KRNL
    (void)timeout_ms;
    return write(buf, len);
#elif defined(BRWSR_HAS_OPENSSL)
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
#ifdef BRWSR_KRNL
    return (pending() > 0) ? TlsIdleState::HasAppData : TlsIdleState::Alive;
#elif defined(BRWSR_HAS_OPENSSL)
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
    _impl->is_nonblock = false;
    _impl->fd = -1;
}

} // namespace brwsr
