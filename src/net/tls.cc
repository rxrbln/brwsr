// TLS 1.3 client over krnl crypto (X25519 + ChaCha20-Poly1305 + SHA-256) with optional OpenSSL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/tls.h"

#include "abi/endian.h"
#include "crypto/aead.h"
#include "crypto/gcm.h"
#include "crypto/hmac.h"
#include "crypto/sha256.h"
#include "crypto/x25519.h"

#include <arpa/inet.h>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#ifdef BRWSR_HAS_OPENSSL
#include <mutex>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace brwsr {

namespace {

bool read_exact(int fd, uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = ::recv(fd, dst + got, n - got, 0);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool write_all(int fd, const uint8_t* src, size_t n) {
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = ::send(fd, src + sent, n - sent, 0);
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
    // Fallback deterministic mixer if /dev/urandom is unavailable on minimal targets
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

} // namespace

struct TlsStream::Impl {
    int fd = -1;
#ifdef BRWSR_HAS_OPENSSL
    SSL_CTX* ctx = nullptr;
    SSL*     ssl = nullptr;
    bool     io_error = false;
#endif
    // Native krnl-crypto TLS 1.3 state (TLS_AES_128_GCM_SHA256 + TLS_CHACHA20_POLY1305_SHA256)
    bool     native_ready = false;
    uint16_t cipher_suite = 0x1301;
    uint8_t  c_key[32]{}, c_iv[12]{};
    uint8_t  s_key[32]{}, s_iv[12]{};
    uint64_t c_seq = 0, s_seq = 0;
    std::vector<uint8_t> rx_plain;
    size_t   rx_off = 0;

    bool send_record(uint8_t type, const uint8_t* data, size_t len, bool encrypt) {
        if (!encrypt) {
            uint8_t hdr[5] = {type, 0x03, 0x03, static_cast<uint8_t>(len >> 8), static_cast<uint8_t>(len & 0xFF)};
            return write_all(fd, hdr, 5) && write_all(fd, data, len);
        }
        if (len > 16384) return false;
        std::vector<uint8_t> inner(len + 1);
        if (len) std::memcpy(inner.data(), data, len);
        inner[len] = type;

        const size_t ct_len = inner.size() + crypto::kAeadTag;
        uint8_t hdr[5] = {23, 0x03, 0x03, static_cast<uint8_t>(ct_len >> 8), static_cast<uint8_t>(ct_len & 0xFF)};
        uint8_t nonce[12];
        make_nonce(nonce, c_iv, c_seq++);
        std::vector<uint8_t> ct(ct_len);
        if (cipher_suite == 0x1301) {
            crypto::AesGcm gcm(c_key, 16);
            gcm.seal(ct.data(), ct.data() + inner.size(), nonce, hdr, 5, inner.data(), inner.size());
        } else {
            crypto::aead_seal(ct.data(), c_key, nonce, hdr, 5, inner.data(), inner.size());
        }
        return write_all(fd, hdr, 5) && write_all(fd, ct.data(), ct.size());
    }

    bool recv_record(uint8_t& out_type, std::vector<uint8_t>& out_payload, bool decrypt) {
        uint8_t hdr[5];
        if (!read_exact(fd, hdr, 5)) return false;
        const size_t rec_len = (static_cast<size_t>(hdr[3]) << 8) | hdr[4];
        if (rec_len > 18432) return false;
        std::vector<uint8_t> raw(rec_len);
        if (rec_len && !read_exact(fd, raw.data(), rec_len)) return false;

        if (!decrypt || hdr[0] == 20) {
            out_type = hdr[0];
            out_payload = std::move(raw);
            return true;
        }
        if (hdr[0] != 23 || rec_len < crypto::kAeadTag + 1) return false;
        uint8_t nonce[12];
        make_nonce(nonce, s_iv, s_seq++);
        std::vector<uint8_t> plain(rec_len - crypto::kAeadTag);
        bool ok = false;
        if (cipher_suite == 0x1301) {
            crypto::AesGcm gcm(s_key, 16);
            ok = gcm.open(plain.data(), raw.data() + plain.size(), nonce, hdr, 5, raw.data(), plain.size());
        } else {
            ok = crypto::aead_open(plain.data(), s_key, nonce, hdr, 5, raw.data(), rec_len);
        }
        if (!ok) return false;
        while (!plain.empty() && plain.back() == 0) plain.pop_back();
        if (plain.empty()) return false;
        out_type = plain.back();
        plain.pop_back();
        out_payload = std::move(plain);
        return true;
    }

    bool native_handshake(const std::string& host, std::string& error) {
        uint8_t priv[32], pub[32], rnd[32], sid[32];
        fill_random(priv, 32);
        fill_random(rnd, 32);
        fill_random(sid, 32);
        if (!crypto::x25519_public(pub, priv)) {
            error = "x25519 keygen failed";
            return false;
        }

        // Build TLS 1.3 ClientHello (SNI, supported_versions=0x0304, key_share=x25519, sig_algs)
        std::vector<uint8_t> exts;
        auto push_u16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(static_cast<uint8_t>(x >> 8));
            v.push_back(static_cast<uint8_t>(x & 0xFF));
        };
        // SNI
        if (!host.empty()) {
            push_u16(exts, 0x0000);
            push_u16(exts, static_cast<uint16_t>(host.size() + 5));
            push_u16(exts, static_cast<uint16_t>(host.size() + 3));
            exts.push_back(0x00);
            push_u16(exts, static_cast<uint16_t>(host.size()));
            exts.insert(exts.end(), host.begin(), host.end());
        }
        // supported_groups (x25519 = 0x001d)
        push_u16(exts, 0x000a); push_u16(exts, 4); push_u16(exts, 2); push_u16(exts, 0x001d);
        // signature_algorithms
        push_u16(exts, 0x000d); push_u16(exts, 12); push_u16(exts, 10);
        push_u16(exts, 0x0403); push_u16(exts, 0x0804); push_u16(exts, 0x0807); push_u16(exts, 0x0503); push_u16(exts, 0x0401);
        // supported_versions (TLS 1.3 = 0x0304)
        push_u16(exts, 0x002b); push_u16(exts, 3); exts.push_back(2); push_u16(exts, 0x0304);
        // key_share (x25519)
        push_u16(exts, 0x0033); push_u16(exts, 38); push_u16(exts, 36); push_u16(exts, 0x001d); push_u16(exts, 32);
        exts.insert(exts.end(), pub, pub + 32);

        std::vector<uint8_t> ch;
        ch.push_back(1); // ClientHello
        ch.push_back(0); ch.push_back(0); ch.push_back(0); // length placeholder
        push_u16(ch, 0x0303);
        ch.insert(ch.end(), rnd, rnd + 32);
        ch.push_back(32);
        ch.insert(ch.end(), sid, sid + 32);
        push_u16(ch, 4);
        push_u16(ch, 0x1301); // TLS_AES_128_GCM_SHA256
        push_u16(ch, 0x1303); // TLS_CHACHA20_POLY1305_SHA256
        ch.push_back(1); ch.push_back(0); // compression null
        push_u16(ch, static_cast<uint16_t>(exts.size()));
        ch.insert(ch.end(), exts.begin(), exts.end());
        size_t ch_body = ch.size() - 4;
        ch[1] = static_cast<uint8_t>((ch_body >> 16) & 0xFF);
        ch[2] = static_cast<uint8_t>((ch_body >> 8) & 0xFF);
        ch[3] = static_cast<uint8_t>(ch_body & 0xFF);

        crypto::Sha256 transcript;
        transcript.update(ch.data(), ch.size());
        if (!send_record(22, ch.data(), ch.size(), false)) {
            error = "TLS send ClientHello failed";
            return false;
        }

        // Receive ServerHello
        uint8_t rtype = 0;
        std::vector<uint8_t> sh;
        if (!recv_record(rtype, sh, false) || rtype != 22 || sh.size() < 42 || sh[0] != 2) {
            error = "TLS expected ServerHello";
            return false;
        }
        transcript.update(sh.data(), sh.size());

        // Parse ServerHello to find server x25519 key_share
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
        p += sid_len + 2 + 1; // sid + cipher + comp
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

        // Read encrypted handshake messages until server Finished (type 20)
        bool got_finished = false;
        std::vector<uint8_t> hs_buf;
        while (!got_finished) {
            std::vector<uint8_t> rec;
            if (!recv_record(rtype, rec, true)) {
                error = "TLS handshake record error";
                return false;
            }
            if (rtype == 20) continue; // ChangeCipherSpec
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
                    // RFC 8446 §4.4.4: verify Server Finished HMAC against transcript up to Finished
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

        // Send Client Finished
        uint8_t fin_key[32]{}, verify[32]{};
        hkdf_expand_label(fin_key, 32, c_hs, "finished", nullptr, 0);
        crypto::hmac<crypto::Sha256>(verify, fin_key, 32, sf_hash, 32);
        uint8_t cfin[36];
        cfin[0] = 20; cfin[1] = 0; cfin[2] = 0; cfin[3] = 32;
        std::memcpy(cfin + 4, verify, 32);
        if (!send_record(22, cfin, sizeof(cfin), true)) {
            error = "TLS send Finished failed";
            return false;
        }

        // Derive application traffic keys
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
        native_ready = true;
        return true;
    }
};

TlsStream::TlsStream() : _impl(std::make_unique<Impl>()) {}
TlsStream::~TlsStream() { close(); }

bool TlsStream::connect(int sock_fd, const std::string& host, std::string& error, bool offer_h2) {
    _impl->fd = sock_fd;
    if (host.empty() || host.size() > 255) { error = "TLS invalid hostname"; return false; }
#ifdef BRWSR_HAS_OPENSSL
    // Share one verified SSL_CTX across all TLS sockets (avoids reloading system CA store per connection
    // and enables TLS certificate chain verification via SSL_VERIFY_PEER).
    static SSL_CTX* s_shared_ctx = nullptr;
    static std::once_flag s_ctx_once;
    std::call_once(s_ctx_once, []() {
        SSL_CTX* c = SSL_CTX_new(TLS_client_method());
        if (c) {
            SSL_CTX_set_default_verify_paths(c);
            SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
            SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
        }
        s_shared_ctx = c;
    });
    if (!s_shared_ctx) { error = "SSL_CTX_new failed"; return false; }
    _impl->ssl = SSL_new(s_shared_ctx);
    if (!_impl->ssl) { error = "SSL_new failed"; return false; }
    if (offer_h2) {
        static constexpr unsigned char kAlpn[] = { 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
        SSL_set_alpn_protos(_impl->ssl, kAlpn, sizeof(kAlpn));
    }
    SSL_set_fd(_impl->ssl, sock_fd);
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
    if (SSL_connect(_impl->ssl) != 1) {
        _impl->io_error = true;
        long vr = SSL_get_verify_result(_impl->ssl);
        error = (vr != X509_V_OK) ? ("TLS certificate verification failed: " + std::string(X509_verify_cert_error_string(vr)))
                                  : "TLS handshake failed";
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
    return _impl->native_handshake(host, error);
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
        if (rtype == 21) return 0; // close_notify / alert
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

void TlsStream::close() {
#ifdef BRWSR_HAS_OPENSSL
    if (_impl->ssl) {
        if (!_impl->io_error) SSL_shutdown(_impl->ssl);
        SSL_free(_impl->ssl);
        _impl->ssl = nullptr;
    }
    if (_impl->ctx) {
        SSL_CTX_free(_impl->ctx);
        _impl->ctx = nullptr;
    }
    _impl->io_error = false;
#endif
    _impl->native_ready = false;
    _impl->fd = -1;
}

} // namespace brwsr
