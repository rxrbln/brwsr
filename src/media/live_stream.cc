// Live streaming bridge (RTMP/RTMPS broadcaster, W3C MediaDevices/MediaRecorder/WebRTC session)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/live_stream.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#ifndef BRWSR_KRNL
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace brwsr {

namespace {

std::string json_escape(std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() + 8u);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20u) {
                out += "\\u00";
                out.push_back(kHex[(c >> 4) & 0x0Fu]);
                out.push_back(kHex[c & 0x0Fu]);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

bool contains_icase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    auto lower = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (lower(haystack[i + j]) != lower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool is_webm_mime(std::string_view mime_type) {
    if (contains_icase(mime_type, "webm") || contains_icase(mime_type, "matroska")) {
        return true;
    }
    if (contains_icase(mime_type, "opus") && !contains_icase(mime_type, "mp4")) {
        return true;
    }
    return false;
}

// Convert interleaved float32 PCM between mono and stereo cleanly.
void convert_audio_channels(const float* src,
                            uint32_t frames,
                            uint32_t src_ch,
                            uint32_t dst_ch,
                            std::vector<float>& out) {
    out.resize(static_cast<size_t>(frames) * dst_ch);
    if (src_ch == dst_ch) {
        std::memcpy(out.data(), src, out.size() * sizeof(float));
        return;
    }
    if (src_ch == 1u && dst_ch == 2u) {
        for (uint32_t i = 0; i < frames; ++i) {
            const float s = src[i];
            out[static_cast<size_t>(i) * 2u + 0u] = s;
            out[static_cast<size_t>(i) * 2u + 1u] = s;
        }
        return;
    }
    if (src_ch >= 2u && dst_ch == 1u) {
        for (uint32_t i = 0; i < frames; ++i) {
            const float* p = src + static_cast<size_t>(i) * src_ch;
            out[i] = 0.5f * (p[0] + p[1]);
        }
        return;
    }
    for (uint32_t i = 0; i < frames; ++i) {
        for (uint32_t c = 0; c < dst_ch; ++c) {
            const uint32_t sc = (c < src_ch) ? c : (src_ch - 1u);
            out[static_cast<size_t>(i) * dst_ch + c] = src[static_cast<size_t>(i) * src_ch + sc];
        }
    }
}

void fill_fallback_screen_rgba(std::vector<uint8_t>& buf,
                               uint32_t w,
                               uint32_t h,
                               uint64_t frame_idx) {
    buf.resize(static_cast<size_t>(w) * h * 4u);
    const uint32_t bar_x = static_cast<uint32_t>((frame_idx * 8u) % w);
    const uint32_t bar_w = std::max<uint32_t>(8u, w / 32u);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = buf.data() + static_cast<size_t>(y) * w * 4u;
        const uint8_t base_b = static_cast<uint8_t>(48u + (y * 120u) / h);
        const uint8_t base_g = static_cast<uint8_t>(28u + (y * 64u) / h);
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t r = static_cast<uint8_t>(20u + (x * 40u) / w);
            uint8_t g = base_g;
            uint8_t b = base_b;
            const uint32_t dist = (x >= bar_x) ? (x - bar_x) : (w - bar_x + x);
            if (dist < bar_w && y >= h / 4u && y < (h * 3u) / 4u) {
                r = 240u;
                g = 240u;
                b = 240u;
            }
            uint8_t* p = row + static_cast<size_t>(x) * 4u;
            p[0] = r;
            p[1] = g;
            p[2] = b;
            p[3] = 255u;
        }
    }
}

} // namespace

// ============================================================================
// 1. TlsRtmpTransport
// ============================================================================

TlsRtmpTransport::~TlsRtmpTransport() {
    close();
}

bool TlsRtmpTransport::connect(const std::string& host,
                               uint16_t port,
                               bool use_tls,
                               int timeout_ms) {
    close();
    last_error_.clear();

    if (host.empty() || port == 0) {
        last_error_ = "invalid host or port";
        return false;
    }

#ifdef BRWSR_KRNL
    (void)use_tls;
    (void)timeout_ms;
    last_error_ = "POSIX TCP RTMP transport unavailable in freestanding krnl build";
    return false;
#else
    char port_buf[16];
    std::snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned>(port));

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    struct addrinfo* res = nullptr;
    const int gai = ::getaddrinfo(host.c_str(), port_buf, &hints, &res);
    if (gai != 0 || !res) {
        last_error_ = "DNS resolution failed for " + host;
        return false;
    }

    int sock = -1;
    for (struct addrinfo* it = res; it != nullptr; it = it->ai_next) {
        sock = ::socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (sock < 0) continue;

        int one = 1;
        ::setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        if (timeout_ms > 0) {
            struct timeval tv {};
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            ::setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        }

        int rc = ::connect(sock, it->ai_addr, it->ai_addrlen);
        if (rc < 0 && errno == EINTR) {
            // Interrupted connect continues asynchronously; wait via poll + SO_ERROR.
            struct pollfd pfd {};
            pfd.fd = sock;
            pfd.events = POLLOUT;
            int pr = -1;
            do {
                pr = ::poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : -1);
            } while (pr < 0 && errno == EINTR);
            if (pr > 0) {
                int so_err = 0;
                socklen_t so_len = sizeof(so_err);
                if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 && so_err == 0) {
                    rc = 0;
                }
            }
        }
        if (rc == 0) {
            break;
        }
        ::close(sock);
        sock = -1;
    }
    ::freeaddrinfo(res);

    if (sock < 0) {
        last_error_ = "TCP connect failed to " + host + ":" + std::string(port_buf);
        return false;
    }

    if (use_tls) {
        auto tls = std::make_unique<TlsStream>();
        std::string tls_err;
        // RTMP over TLS (rtmps://) must NOT negotiate HTTP/2 ALPN.
        if (!tls->connect(sock, host, tls_err, false)) {
            ::close(sock);
            last_error_ = tls_err.empty() ? "TLS handshake failed" : tls_err;
            return false;
        }
        tls_ = std::move(tls);
        use_tls_ = true;
    } else {
        use_tls_ = false;
    }

    fd_ = sock;
    return true;
#endif
}

bool TlsRtmpTransport::write_all(const uint8_t* data, size_t len) {
    if (len == 0) return true;
#ifdef BRWSR_KRNL
    (void)data;
    last_error_ = "transport not open";
    return false;
#else
    if (fd_ < 0 || !data) {
        last_error_ = "transport not open";
        return false;
    }

    size_t sent = 0;
    while (sent < len) {
        ssize_t n = -1;
        if (use_tls_) {
            if (!tls_) {
                last_error_ = "TLS stream not initialized";
                return false;
            }
            // Clamp single write to INT_MAX for OpenSSL SSL_write safety.
            const size_t chunk = std::min<size_t>(len - sent, static_cast<size_t>(INT_MAX));
            errno = 0;
            n = tls_->write(data + sent, chunk);
            if (n < 0) {
                if (errno == EINTR) continue;
                last_error_ = "TLS write failed";
                return false;
            }
            if (n == 0) {
                last_error_ = "TLS write closed";
                return false;
            }
        } else {
            n = ::send(fd_, data + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                last_error_ = "TCP write failed";
                return false;
            }
            if (n == 0) {
                last_error_ = "TCP write closed";
                return false;
            }
        }
        sent += static_cast<size_t>(n);
    }
    return true;
#endif
}

bool TlsRtmpTransport::read_exact(uint8_t* data, size_t len) {
    if (len == 0) return true;
#ifdef BRWSR_KRNL
    (void)data;
    last_error_ = "transport not open";
    return false;
#else
    if (fd_ < 0 || !data) {
        last_error_ = "transport not open";
        return false;
    }

    size_t got = 0;
    while (got < len) {
        ssize_t n = -1;
        if (use_tls_) {
            if (!tls_) {
                last_error_ = "TLS stream not initialized";
                return false;
            }
            const size_t chunk = std::min<size_t>(len - got, static_cast<size_t>(INT_MAX));
            errno = 0;
            n = tls_->read(data + got, chunk);
            if (n < 0) {
                if (errno == EINTR) continue;
                last_error_ = "TLS read failed";
                return false;
            }
            if (n == 0) {
                last_error_ = "TLS EOF";
                return false;
            }
        } else {
            n = ::recv(fd_, data + got, len - got, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                last_error_ = "TCP read failed";
                return false;
            }
            if (n == 0) {
                last_error_ = "TCP EOF";
                return false;
            }
        }
        got += static_cast<size_t>(n);
    }
    return true;
#endif
}

void TlsRtmpTransport::close() {
    if (tls_) {
        tls_->close();
        tls_.reset();
    }
    use_tls_ = false;
#ifndef BRWSR_KRNL
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#else
    fd_ = -1;
#endif
}

// ============================================================================
// 2. LiveBroadcaster
// ============================================================================

LiveBroadcaster::~LiveBroadcaster() {
    stop();
}

void LiveBroadcaster::set_screen_callback(media::ScreenCaptureSource::FrameCallback cb) {
    screen_cb_ = std::move(cb);
    if (screen_capture_) {
        screen_capture_->set_callback(screen_cb_);
    }
}

uint32_t LiveBroadcaster::to_rtmp_ts_ms(int64_t pts_us) {
    if (pts_us == media::kNoPts || pts_us <= 0) return 0u;
    // Rebase huge wall-clock / epoch timestamps (e.g. V4L2 tv_sec) so RTMP 32-bit ms never wraps immediately.
    if (epoch_base_us_ != media::kNoPts) {
        const int64_t rel = pts_us - epoch_base_us_;
        return rel > 0 ? static_cast<uint32_t>(static_cast<uint64_t>(rel) / 1000ULL) : 0u;
    }
    const uint64_t ms = static_cast<uint64_t>(pts_us) / 1000ULL;
    if (ms > 0x7FFFFFFFULL) {
        epoch_base_us_ = pts_us;
        return 0u;
    }
    return static_cast<uint32_t>(ms);
}

bool LiveBroadcaster::start(const LiveStreamConfig& cfg, media::RtmpTransport* custom_transport) {
    stop();
    last_error_.clear();
    video_frames_sent_ = 0;
    audio_frames_sent_ = 0;

    cfg_ = cfg;
    cfg_.width = cfg.width ? ((cfg.width + 1u) & ~1u) : 640u;
    cfg_.height = cfg.height ? ((cfg.height + 1u) & ~1u) : 360u;
    cfg_.fps = cfg.fps ? cfg.fps : 30u;
    cfg_.video_kbps = cfg.video_kbps ? cfg.video_kbps : 1500u;
    cfg_.audio_kbps = cfg.audio_kbps ? cfg.audio_kbps : 128u;
    cfg_.sample_rate = cfg.sample_rate ? cfg.sample_rate : 48000u;
    cfg_.channels = (cfg.channels >= 1u && cfg.channels <= 2u) ? cfg.channels : 2u;

    media::RtmpUrl parsed_url;
    if (!media::RtmpUrl::parse(cfg_.url, parsed_url)) {
        last_error_ = "invalid RTMP/RTMPS URL";
        return false;
    }

    media::RtmpTransport* transport = custom_transport;
    if (!transport) {
        auto tcp_tls = std::make_unique<TlsRtmpTransport>();
        if (!tcp_tls->connect(parsed_url.host, parsed_url.port, parsed_url.tls)) {
            last_error_ = tcp_tls->last_error();
            return false;
        }
        owned_transport_ = std::move(tcp_tls);
        transport = owned_transport_.get();
    }

    media::VideoEncoderConfig vcfg{};
    vcfg.width = cfg_.width;
    vcfg.height = cfg_.height;
    vcfg.fps = cfg_.fps;
    vcfg.bitrate_kbps = cfg_.video_kbps;
    vcfg.keyframe_interval = cfg_.fps * 2u;
    if (!video_enc_.open(vcfg)) {
        last_error_ = "failed to open H.264 video encoder";
        stop();
        return false;
    }
    cfg_.width = video_enc_.config().width;
    cfg_.height = video_enc_.config().height;

    media::AudioEncoderConfig acfg{};
    acfg.sample_rate = cfg_.sample_rate;
    acfg.channels = cfg_.channels;
    acfg.bitrate_kbps = cfg_.audio_kbps;
    if (!audio_enc_.open(acfg)) {
        last_error_ = "failed to open AAC audio encoder";
        stop();
        return false;
    }
    cfg_.sample_rate = audio_enc_.config().sample_rate;
    cfg_.channels = audio_enc_.config().channels;

    if (!publisher_.connect(*transport, parsed_url)) {
        last_error_ = publisher_.last_error().empty() ? "RTMP connect failed" : publisher_.last_error();
        stop();
        return false;
    }

    if (!publisher_.send_metadata(cfg_.width,
                                  cfg_.height,
                                  static_cast<double>(cfg_.fps),
                                  static_cast<double>(cfg_.video_kbps),
                                  static_cast<double>(cfg_.audio_kbps),
                                  cfg_.sample_rate,
                                  cfg_.channels)) {
        last_error_ = "failed to send RTMP metadata";
        stop();
        return false;
    }

    const auto& avcc = video_enc_.extradata();
    if (!publisher_.send_avc_config(avcc.data(), avcc.size())) {
        last_error_ = "failed to send H.264 avcC sequence header";
        stop();
        return false;
    }

    const auto& asc = audio_enc_.extradata();
    if (!publisher_.send_aac_config(asc.data(), asc.size())) {
        last_error_ = "failed to send AAC AudioSpecificConfig sequence header";
        stop();
        return false;
    }

    // Open live video capture (screen source or V4L2/synthetic camera).
    media::VideoCaptureConfig vcap_cfg{};
    vcap_cfg.width = cfg_.width;
    vcap_cfg.height = cfg_.height;
    vcap_cfg.fps = cfg_.fps;
    vcap_cfg.device_id = cfg_.video_device_id;

    if (cfg_.capture_screen) {
        auto scr = std::make_unique<media::ScreenCaptureSource>(screen_cb_);
        if (scr->open(vcap_cfg)) {
            screen_capture_ = scr.get();
            video_capture_ = std::move(scr);
        }
    } else {
        video_capture_ = media::create_video_capture(vcap_cfg);
    }

    // Open live audio capture matching AAC 1024-sample frame size.
    media::AudioCaptureConfig acap_cfg{};
    acap_cfg.sample_rate = cfg_.sample_rate;
    acap_cfg.channels = cfg_.channels;
    acap_cfg.frame_samples = media::AacAudioEncoder::kFrameSamples;
    acap_cfg.device_id = cfg_.audio_device_id;
    audio_capture_ = media::create_audio_capture(acap_cfg);

    audio_pcm_buf_.clear();
    has_audio_pts_ = false;
    audio_buf_pts_us_ = 0;
    epoch_base_us_ = media::kNoPts;
    audio_captured_samples_ = 0;
    live_ = true;
    return true;
}

bool LiveBroadcaster::push_video_rgba(const uint8_t* rgba, uint32_t w, uint32_t h, int64_t pts_us) {
    if (!live_ || !rgba || w == 0 || h == 0) {
        if (!live_) last_error_ = "broadcaster is not live";
        return false;
    }

    const uint8_t* enc_src = rgba;
    if (w != cfg_.width || h != cfg_.height) {
        scale_buf_.resize(static_cast<size_t>(cfg_.width) * cfg_.height * 4u);
        media::scale_rgba_bilinear(rgba, w, h, w * 4u,
                                   scale_buf_.data(), cfg_.width, cfg_.height, cfg_.width * 4u);
        enc_src = scale_buf_.data();
    }

    int64_t use_pts_us = pts_us;
    if (use_pts_us == media::kNoPts) {
        use_pts_us = static_cast<int64_t>((video_frames_sent_ * 1000000ULL) / cfg_.fps);
    }

    media::Packet pkt;
    const bool force_kf = (video_frames_sent_ == 0);
    if (!video_enc_.encode_rgba(enc_src, cfg_.width * 4u, use_pts_us, pkt, force_kf, media::H264Format::Avcc)) {
        last_error_ = "H.264 encode failed";
        return false;
    }

    const uint32_t pts_ms = to_rtmp_ts_ms(use_pts_us);
    if (!publisher_.send_video_frame(pkt.data.data(), pkt.data.size(), pts_ms, 0, pkt.keyframe)) {
        last_error_ = "RTMP send_video_frame failed";
        return false;
    }

    ++video_frames_sent_;
    return true;
}

bool LiveBroadcaster::push_audio_f32(const float* pcm, uint32_t frames, int64_t pts_us) {
    if (!live_ || !pcm || frames == 0) {
        if (!live_) last_error_ = "broadcaster is not live";
        return false;
    }

    const uint32_t ch = cfg_.channels;
    const size_t aac_samples_interleaved = static_cast<size_t>(media::AacAudioEncoder::kFrameSamples) * ch;

    if (audio_pcm_buf_.empty()) {
        if (pts_us != media::kNoPts) {
            audio_buf_pts_us_ = pts_us;
            has_audio_pts_ = true;
        } else if (!has_audio_pts_) {
            audio_buf_pts_us_ = static_cast<int64_t>(
                (audio_frames_sent_ * media::AacAudioEncoder::kFrameSamples * 1000000ULL) / cfg_.sample_rate);
            has_audio_pts_ = true;
        }
    }

    const size_t incoming = static_cast<size_t>(frames) * ch;
    audio_pcm_buf_.insert(audio_pcm_buf_.end(), pcm, pcm + incoming);

    const int64_t frame_dur_us = static_cast<int64_t>(
        (static_cast<uint64_t>(media::AacAudioEncoder::kFrameSamples) * 1000000ULL) / cfg_.sample_rate);

    size_t consumed = 0;
    while (audio_pcm_buf_.size() - consumed >= aac_samples_interleaved) {
        media::Packet pkt;
        if (!audio_enc_.encode(audio_pcm_buf_.data() + consumed,
                               media::AacAudioEncoder::kFrameSamples,
                               audio_buf_pts_us_,
                               pkt,
                               false)) {
            last_error_ = "AAC encode failed";
            if (consumed > 0) {
                audio_pcm_buf_.erase(audio_pcm_buf_.begin(),
                                     audio_pcm_buf_.begin() + static_cast<std::ptrdiff_t>(consumed));
            }
            return false;
        }

        const uint32_t pts_ms = to_rtmp_ts_ms(audio_buf_pts_us_);
        if (!publisher_.send_audio_frame(pkt.data.data(), pkt.data.size(), pts_ms)) {
            last_error_ = "RTMP send_audio_frame failed";
            if (consumed > 0) {
                audio_pcm_buf_.erase(audio_pcm_buf_.begin(),
                                     audio_pcm_buf_.begin() + static_cast<std::ptrdiff_t>(consumed));
            }
            return false;
        }

        ++audio_frames_sent_;
        audio_buf_pts_us_ += frame_dur_us;
        consumed += aac_samples_interleaved;
    }

    if (consumed > 0) {
        audio_pcm_buf_.erase(audio_pcm_buf_.begin(),
                             audio_pcm_buf_.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
    return true;
}

bool LiveBroadcaster::step_capture() {
    if (!live_) {
        last_error_ = "broadcaster is not live";
        return false;
    }

    bool pushed_any = false;

    if (video_capture_ && video_capture_->is_open()) {
        media::VideoFrame vf;
        if (video_capture_->capture_frame(vf) && vf.valid()) {
            if (!push_video_rgba(vf.rgba.data(), vf.width, vf.height, vf.pts_us)) {
                return false;
            }
            pushed_any = true;
        }
    }

    if (audio_capture_ && audio_capture_->is_open()) {
        // Pull enough audio frames to stay synchronized with video frame cadence.
        const uint64_t target_samples = (video_frames_sent_ > 0)
            ? ((video_frames_sent_ * cfg_.sample_rate + cfg_.fps - 1u) / cfg_.fps)
            : (audio_captured_samples_ + media::AacAudioEncoder::kFrameSamples);

        for (int iter = 0; iter < 8; ++iter) {
            if (iter > 0 && audio_captured_samples_ >= target_samples) break;
            if (iter == 0 && audio_captured_samples_ >= target_samples && pushed_any) break;

            media::AudioFrame af;
            if (!audio_capture_->capture_frame(af) || !af.valid()) break;

            const float* src_pcm = af.samples.data();
            if (af.channels != cfg_.channels) {
                convert_audio_channels(af.samples.data(), af.frames, af.channels, cfg_.channels, audio_conv_buf_);
                src_pcm = audio_conv_buf_.data();
            }

            if (!push_audio_f32(src_pcm, af.frames, af.pts_us)) {
                return false;
            }
            audio_captured_samples_ += af.frames;
            pushed_any = true;
        }
    }

    return pushed_any;
}

void LiveBroadcaster::stop() {
    // Flush any remaining buffered audio samples padded with silence to 1024 samples.
    if (live_ && !audio_pcm_buf_.empty() && cfg_.channels > 0) {
        const size_t aac_samples_interleaved =
            static_cast<size_t>(media::AacAudioEncoder::kFrameSamples) * cfg_.channels;
        if (audio_pcm_buf_.size() < aac_samples_interleaved) {
            audio_pcm_buf_.resize(aac_samples_interleaved, 0.0f);
        }
        media::Packet pkt;
        if (audio_enc_.encode(audio_pcm_buf_.data(),
                              media::AacAudioEncoder::kFrameSamples,
                              audio_buf_pts_us_,
                              pkt,
                              false)) {
            const uint32_t pts_ms = to_rtmp_ts_ms(audio_buf_pts_us_);
            if (publisher_.send_audio_frame(pkt.data.data(), pkt.data.size(), pts_ms)) {
                ++audio_frames_sent_;
            }
        }
    }

    publisher_.close();

    if (video_capture_) {
        video_capture_->close();
        video_capture_.reset();
    }
    screen_capture_ = nullptr;

    if (audio_capture_) {
        audio_capture_->close();
        audio_capture_.reset();
    }

    if (owned_transport_) {
        owned_transport_->close();
        owned_transport_.reset();
    }

    audio_pcm_buf_.clear();
    audio_conv_buf_.clear();
    scale_buf_.clear();
    has_audio_pts_ = false;
    audio_buf_pts_us_ = 0;
    epoch_base_us_ = media::kNoPts;
    audio_captured_samples_ = 0;
    live_ = false;
}

// ============================================================================
// 3. BrowserMediaSession
// ============================================================================

BrowserMediaSession::BrowserMediaSession()
    : dtls_identity_(media::rtc::DtlsIdentity::generate("brwsr-webrtc", 0x4252575352525443ULL)) {}

BrowserMediaSession::~BrowserMediaSession() {
    close_all();
}

std::string BrowserMediaSession::enumerate_devices_json() const {
    const auto devices = media::enumerate_capture_devices();
    std::string json;
    json.reserve(devices.size() * 128u + 128u);
    json.push_back('[');

    bool first = true;
    auto append_device = [&](std::string_view device_id,
                             std::string_view group_id,
                             std::string_view kind,
                             std::string_view label) {
        if (!first) json.push_back(',');
        first = false;
        json += "{\"deviceId\":\"";
        json += json_escape(device_id);
        json += "\",\"groupId\":\"";
        json += json_escape(group_id);
        json += "\",\"kind\":\"";
        json += json_escape(kind);
        json += "\",\"label\":\"";
        json += json_escape(label);
        json += "\"}";
    };

    for (const auto& d : devices) {
        std::string_view kind = "videoinput";
        if (d.kind == media::CaptureKind::AudioMic) {
            kind = "audioinput";
        } else {
            // W3C MediaDeviceKind values are strictly "videoinput", "audioinput", "audiooutput".
            kind = "videoinput";
        }
        append_device(d.id, d.group_id, kind, d.label);
    }

    // Include default W3C audiooutput device.
    append_device("default", "default-audio-output", "audiooutput", "Default Audio Output");

    json.push_back(']');
    return json;
}

bool BrowserMediaSession::open_stream(const std::string& stream_id,
                                      bool want_video,
                                      bool want_audio,
                                      bool is_screen,
                                      media::ScreenCaptureSource::FrameCallback screen_cb) {
    if (stream_id.empty() || (!want_video && !want_audio)) return false;

    close_stream(stream_id);

    auto entry = std::make_unique<StreamEntry>();
    entry->is_screen = is_screen;

    if (want_video) {
        media::VideoCaptureConfig vcfg{};
        vcfg.fps = 30u;
        if (is_screen) {
            if (screen_cb) {
                // Preserve caller framebuffer dimensions when a callback is provided.
                vcfg.width = 0u;
                vcfg.height = 0u;
                auto scr = std::make_unique<media::ScreenCaptureSource>(std::move(screen_cb));
                if (!scr->open(vcfg)) return false;
                entry->video = std::move(scr);
            } else {
                vcfg.width = 640u;
                vcfg.height = 360u;
                StreamEntry* raw_entry = entry.get();
                auto fallback_cb = [raw_entry](media::FramebufferView& fb) -> bool {
                    constexpr uint32_t kW = 640u;
                    constexpr uint32_t kH = 360u;
                    fill_fallback_screen_rgba(raw_entry->fallback_screen_rgba,
                                              kW, kH, raw_entry->fallback_screen_frame++);
                    fb.rgba = raw_entry->fallback_screen_rgba.data();
                    fb.width = kW;
                    fb.height = kH;
                    fb.stride = kW * 4u;
                    fb.pts_us = media::kNoPts;
                    return true;
                };
                auto scr = std::make_unique<media::ScreenCaptureSource>(std::move(fallback_cb));
                if (!scr->open(vcfg)) return false;
                entry->video = std::move(scr);
            }
        } else {
            vcfg.width = 640u;
            vcfg.height = 360u;
            entry->video = media::create_video_capture(vcfg);
            if (!entry->video || !entry->video->is_open()) return false;
        }
    }

    if (want_audio) {
        media::AudioCaptureConfig acfg{};
        acfg.sample_rate = 48000u;
        acfg.channels = 2u;
        acfg.frame_samples = media::AacAudioEncoder::kFrameSamples;
        entry->audio = media::create_audio_capture(acfg);
        if (!entry->audio || !entry->audio->is_open()) return false;
    }

    streams_[stream_id] = std::move(entry);
    return true;
}

void BrowserMediaSession::close_stream(const std::string& stream_id) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end()) return;
    if (it->second) {
        if (it->second->video) it->second->video->close();
        if (it->second->audio) it->second->audio->close();
    }
    streams_.erase(it);
}

bool BrowserMediaSession::has_stream(const std::string& stream_id) const {
    return streams_.find(stream_id) != streams_.end();
}

void BrowserMediaSession::close_all() {
    for (auto& kv : streams_) {
        if (kv.second) {
            if (kv.second->video) kv.second->video->close();
            if (kv.second->audio) kv.second->audio->close();
        }
    }
    streams_.clear();
}

bool BrowserMediaSession::capture_stream_video_frame(const std::string& stream_id,
                                                     media::VideoFrame& out) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end() || !it->second || !it->second->video || !it->second->video->is_open()) {
        return false;
    }
    if (!it->second->video->capture_frame(out)) {
        return false;
    }
    return out.valid();
}

bool BrowserMediaSession::record_chunk(const std::string& stream_id,
                                       const std::string& mime_type,
                                       std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();

    auto it = streams_.find(stream_id);
    if (it == streams_.end() || !it->second) return false;
    StreamEntry& entry = *it->second;

    const bool use_webm = is_webm_mime(mime_type);

    // 1. Capture live video frames (2 frames => 1 IDR + 1 P-frame when available).
    std::vector<media::VideoFrame> video_frames;
    uint32_t video_fps = 30u;
    if (entry.video && entry.video->is_open()) {
        const auto vcap_cfg = entry.video->config();
        if (vcap_cfg.fps > 0) video_fps = vcap_cfg.fps;
        for (int i = 0; i < 2; ++i) {
            media::VideoFrame vf;
            if (entry.video->capture_frame(vf) && vf.valid()) {
                video_frames.push_back(std::move(vf));
            } else {
                break;
            }
        }
    }

    // 2. Capture live audio PCM samples (2 AAC frames for MP4, or 2 Opus frames for WebM).
    const uint32_t audio_frame_samples = use_webm
        ? media::OpusAudioEncoder::kFrameSamples
        : media::AacAudioEncoder::kFrameSamples;
    const uint32_t target_audio_frames = audio_frame_samples * 2u;

    std::vector<float> audio_pcm;
    uint32_t audio_rate = 48000u;
    uint32_t audio_ch = 2u;
    uint32_t captured_audio_frames = 0u;
    if (entry.audio && entry.audio->is_open()) {
        const auto acap_cfg = entry.audio->config();
        audio_rate = acap_cfg.sample_rate ? acap_cfg.sample_rate : 48000u;
        audio_ch = (acap_cfg.channels >= 1u && acap_cfg.channels <= 2u) ? acap_cfg.channels : 2u;
        std::vector<float> tmp_conv;
        for (int iter = 0; iter < 8 && captured_audio_frames < target_audio_frames; ++iter) {
            media::AudioFrame af;
            if (!entry.audio->capture_frame(af) || !af.valid()) break;
            if (af.channels == audio_ch) {
                audio_pcm.insert(audio_pcm.end(), af.samples.begin(), af.samples.end());
            } else {
                convert_audio_channels(af.samples.data(), af.frames, af.channels, audio_ch, tmp_conv);
                audio_pcm.insert(audio_pcm.end(), tmp_conv.begin(), tmp_conv.end());
            }
            captured_audio_frames += af.frames;
        }
    }

    if (video_frames.empty() && captured_audio_frames == 0u) {
        return false;
    }

    // 3. Encode captured video frames with H264VideoEncoder (AVCC format).
    media::H264VideoEncoder video_enc;
    std::vector<media::Packet> video_pkts;
    uint32_t enc_w = 0;
    uint32_t enc_h = 0;
    if (!video_frames.empty()) {
        enc_w = std::clamp<uint32_t>((video_frames[0].width + 1u) & ~1u, 2u, 4096u);
        enc_h = std::clamp<uint32_t>((video_frames[0].height + 1u) & ~1u, 2u, 4096u);

        media::VideoEncoderConfig vcfg{};
        vcfg.width = enc_w;
        vcfg.height = enc_h;
        vcfg.fps = video_fps;
        vcfg.bitrate_kbps = 1500u;
        vcfg.keyframe_interval = video_fps * 2u;
        if (!video_enc.open(vcfg)) return false;

        enc_w = video_enc.config().width;
        enc_h = video_enc.config().height;

        std::vector<uint8_t> scaled;
        const int64_t frame_dur_us = static_cast<int64_t>(1000000ULL / video_fps);
        for (size_t i = 0; i < video_frames.size(); ++i) {
            const auto& vf = video_frames[i];
            const uint8_t* src = vf.rgba.data();
            if (vf.width != enc_w || vf.height != enc_h) {
                scaled.resize(static_cast<size_t>(enc_w) * enc_h * 4u);
                media::scale_rgba_bilinear(vf.rgba.data(), vf.width, vf.height, vf.width * 4u,
                                           scaled.data(), enc_w, enc_h, enc_w * 4u);
                src = scaled.data();
            }
            const int64_t pts_us = static_cast<int64_t>(i) * frame_dur_us;
            media::Packet pkt;
            if (!video_enc.encode_rgba(src, enc_w * 4u, pts_us, pkt, i == 0, media::H264Format::Avcc)) {
                return false;
            }
            pkt.duration_us = frame_dur_us;
            video_pkts.push_back(std::move(pkt));
        }
    }

    // 4. Encode captured audio frames (Opus for WebM, AAC-LC for MP4) and mux container.
    if (use_webm) {
        media::OpusAudioEncoder opus_enc;
        std::vector<media::Packet> audio_pkts;
        if (captured_audio_frames > 0u) {
            media::AudioEncoderConfig acfg{};
            acfg.sample_rate = 48000u;
            acfg.channels = audio_ch;
            acfg.bitrate_kbps = 96u;
            if (!opus_enc.open(acfg)) return false;

            const size_t block_samples = static_cast<size_t>(media::OpusAudioEncoder::kFrameSamples) * audio_ch;
            const size_t num_blocks = std::max<size_t>(
                1u, (captured_audio_frames + media::OpusAudioEncoder::kFrameSamples - 1u) /
                        media::OpusAudioEncoder::kFrameSamples);
            // Cap at 2 Opus frames to match chunk window cleanly.
            const size_t emit_blocks = std::min<size_t>(num_blocks, 2u);
            if (audio_pcm.size() < emit_blocks * block_samples) {
                audio_pcm.resize(emit_blocks * block_samples, 0.0f);
            }

            for (size_t b = 0; b < emit_blocks; ++b) {
                const int64_t pts_us = static_cast<int64_t>(b) * 20000LL;
                media::Packet pkt;
                if (!opus_enc.encode(audio_pcm.data() + b * block_samples,
                                     media::OpusAudioEncoder::kFrameSamples,
                                     pts_us,
                                     pkt)) {
                    return false;
                }
                audio_pkts.push_back(std::move(pkt));
            }
        }

        media::WebmMuxer mux;
        uint32_t vtrack = 0;
        uint32_t atrack = 0;
        if (!video_pkts.empty()) {
            vtrack = mux.add_video_track(media::CodecId::H264, enc_w, enc_h, video_enc.extradata());
        }
        if (!audio_pkts.empty()) {
            atrack = mux.add_audio_track(media::CodecId::Opus, 48000u, audio_ch, opus_enc.extradata());
        }
        if (!mux.write_header("webm")) return false;

        for (const auto& pkt : video_pkts) {
            if (!mux.write_packet(vtrack, pkt.data.data(), pkt.data.size(), pkt.pts_us, pkt.keyframe)) {
                return false;
            }
        }
        for (const auto& pkt : audio_pkts) {
            if (!mux.write_packet(atrack, pkt.data.data(), pkt.data.size(), pkt.pts_us, true)) {
                return false;
            }
        }
        mux.finalize();
        out_bytes = mux.buffer();
        return !out_bytes.empty();
    }

    // Fragmented MP4 (fMP4 init + moof/mdat fragment) with H.264 + AAC-LC.
    media::AacAudioEncoder aac_enc;
    std::vector<media::Packet> audio_pkts;
    if (captured_audio_frames > 0u) {
        media::AudioEncoderConfig acfg{};
        acfg.sample_rate = audio_rate;
        acfg.channels = audio_ch;
        acfg.bitrate_kbps = 128u;
        if (!aac_enc.open(acfg)) return false;

        const uint32_t enc_sr = aac_enc.config().sample_rate;
        const size_t block_samples = static_cast<size_t>(media::AacAudioEncoder::kFrameSamples) * audio_ch;
        const size_t num_blocks = std::max<size_t>(
            1u, (captured_audio_frames + media::AacAudioEncoder::kFrameSamples - 1u) /
                    media::AacAudioEncoder::kFrameSamples);
        const size_t emit_blocks = std::min<size_t>(num_blocks, 2u);
        if (audio_pcm.size() < emit_blocks * block_samples) {
            audio_pcm.resize(emit_blocks * block_samples, 0.0f);
        }

        const int64_t frame_dur_us = static_cast<int64_t>(
            (static_cast<uint64_t>(media::AacAudioEncoder::kFrameSamples) * 1000000ULL) / enc_sr);
        for (size_t b = 0; b < emit_blocks; ++b) {
            const int64_t pts_us = static_cast<int64_t>(b) * frame_dur_us;
            media::Packet pkt;
            if (!aac_enc.encode(audio_pcm.data() + b * block_samples,
                                media::AacAudioEncoder::kFrameSamples,
                                pts_us,
                                pkt,
                                false)) {
                return false;
            }
            pkt.duration_us = frame_dur_us;
            audio_pkts.push_back(std::move(pkt));
        }
    }

    media::Mp4Muxer mux;
    uint32_t vtrack = 0;
    uint32_t atrack = 0;
    if (!video_pkts.empty()) {
        vtrack = mux.add_video_track(media::CodecId::H264, enc_w, enc_h, video_fps, video_enc.extradata());
    }
    if (!audio_pkts.empty()) {
        atrack = mux.add_audio_track(media::CodecId::Aac,
                                     aac_enc.config().sample_rate,
                                     aac_enc.config().channels,
                                     aac_enc.extradata(),
                                     media::AacAudioEncoder::kFrameSamples);
    }

    mux.write_init_to(out_bytes);
    for (const auto& pkt : video_pkts) {
        if (!mux.add_sample(vtrack, pkt.data.data(), pkt.data.size(),
                            pkt.pts_us, pkt.dts_us, pkt.duration_us, pkt.keyframe)) {
            return false;
        }
    }
    for (const auto& pkt : audio_pkts) {
        if (!mux.add_sample(atrack, pkt.data.data(), pkt.data.size(),
                            pkt.pts_us, pkt.dts_us, pkt.duration_us, true)) {
            return false;
        }
    }
    if (!mux.flush_fragment_to(out_bytes)) return false;
    return !out_bytes.empty();
}

std::string BrowserMediaSession::rtc_create_offer(bool has_audio,
                                                  bool has_video,
                                                  bool has_datachannel) {
    const uint64_t seed = 0x5745425254434F46ULL ^ (rtc_seed_counter_++ * 0x9E3779B97F4A7C15ULL);
    const media::rtc::SdpSession offer = media::rtc::create_offer(
        has_audio, has_video, has_datachannel, dtls_identity_.fingerprint_sha256, {}, {}, seed);
    return media::rtc::format_sdp(offer);
}

std::string BrowserMediaSession::rtc_create_answer(const std::string& remote_sdp) {
    media::rtc::SdpSession remote;
    if (!media::rtc::parse_sdp(remote_sdp, remote)) {
        return {};
    }
    const uint64_t seed = 0x574542525443414EULL ^ (rtc_seed_counter_++ * 0x9E3779B97F4A7C15ULL);
    const media::rtc::SdpSession answer = media::rtc::create_answer(
        remote, dtls_identity_.fingerprint_sha256, {}, {}, seed);
    return media::rtc::format_sdp(answer);
}

} // namespace brwsr
