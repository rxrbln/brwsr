// Live streaming bridge (RTMP/RTMPS broadcaster, W3C MediaDevices/MediaRecorder/WebRTC session)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "media/capture.h"
#include "media/encode.h"
#include "media/mux.h"
#include "media/rtmp.h"
#include "media/webrtc.h"
#include "net/tls.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace brwsr {

// ============================================================================
// 1. POSIX TCP / TLS RTMP Transport (rtmp:// and rtmps://)
// ============================================================================
class TlsRtmpTransport final : public media::RtmpTransport {
public:
    TlsRtmpTransport() = default;
    ~TlsRtmpTransport() override;

    TlsRtmpTransport(const TlsRtmpTransport&) = delete;
    TlsRtmpTransport& operator=(const TlsRtmpTransport&) = delete;

    // Connects TCP to (host, port) and upgrades to TLS (ALPN not h2) when use_tls is true.
    bool connect(const std::string& host, uint16_t port, bool use_tls, int timeout_ms = 10000);

    bool write_all(const uint8_t* data, size_t len) override;
    bool read_exact(uint8_t* data, size_t len) override;
    void close() override;

    bool is_open() const { return fd_ >= 0; }
    bool is_tls() const { return use_tls_; }
    int fd() const { return fd_; }
    const std::string& last_error() const { return last_error_; }

private:
    int                        fd_ = -1;
    bool                       use_tls_ = false;
    std::unique_ptr<TlsStream> tls_;
    std::string                last_error_;
};

// ============================================================================
// 2. Live RTMP/RTMPS Broadcaster (Capture -> H.264/AAC -> RTMP Publisher)
// ============================================================================
struct LiveStreamConfig {
    std::string url;
    uint32_t    width = 640;
    uint32_t    height = 360;
    uint32_t    fps = 30;
    uint32_t    video_kbps = 1500;
    uint32_t    audio_kbps = 128;
    uint32_t    sample_rate = 48000;
    uint32_t    channels = 2;
    bool        capture_screen = false;
    std::string video_device_id;
    std::string audio_device_id;
};

class LiveBroadcaster {
public:
    LiveBroadcaster() = default;
    ~LiveBroadcaster();

    LiveBroadcaster(const LiveBroadcaster&) = delete;
    LiveBroadcaster& operator=(const LiveBroadcaster&) = delete;

    void set_screen_callback(media::ScreenCaptureSource::FrameCallback cb);

    bool start(const LiveStreamConfig& cfg, media::RtmpTransport* custom_transport = nullptr);
    bool push_video_rgba(const uint8_t* rgba, uint32_t w, uint32_t h, int64_t pts_us);
    bool push_audio_f32(const float* pcm, uint32_t frames, int64_t pts_us);
    bool step_capture();
    void stop();

    uint64_t video_frames_sent() const { return video_frames_sent_; }
    uint64_t audio_frames_sent() const { return audio_frames_sent_; }
    bool is_live() const { return live_; }
    const std::string& last_error() const { return last_error_; }
    const LiveStreamConfig& config() const { return cfg_; }

private:
    uint32_t to_rtmp_ts_ms(int64_t pts_us);

    LiveStreamConfig                          cfg_{};
    std::unique_ptr<TlsRtmpTransport>         owned_transport_;
    media::RtmpPublisher                      publisher_;
    media::H264VideoEncoder                   video_enc_;
    media::AacAudioEncoder                    audio_enc_;
    std::unique_ptr<media::VideoCapture>      video_capture_;
    media::ScreenCaptureSource*               screen_capture_ = nullptr; // non-owning alias
    std::unique_ptr<media::AudioCapture>      audio_capture_;
    media::ScreenCaptureSource::FrameCallback screen_cb_;

    std::vector<uint8_t>                      scale_buf_;
    std::vector<float>                        audio_pcm_buf_;
    std::vector<float>                        audio_conv_buf_;
    int64_t                                   audio_buf_pts_us_ = 0;
    bool                                      has_audio_pts_ = false;
    int64_t                                   epoch_base_us_ = media::kNoPts;
    uint64_t                                  audio_captured_samples_ = 0;

    uint64_t                                  video_frames_sent_ = 0;
    uint64_t                                  audio_frames_sent_ = 0;
    bool                                      live_ = false;
    std::string                               last_error_;
};

// ============================================================================
// 3. Browser Media Session (W3C Capture, MediaRecorder, RTCPeerConnection)
// ============================================================================
class BrowserMediaSession {
public:
    BrowserMediaSession();
    ~BrowserMediaSession();

    BrowserMediaSession(const BrowserMediaSession&) = delete;
    BrowserMediaSession& operator=(const BrowserMediaSession&) = delete;

    // W3C MediaDevices.enumerateDevices() JSON array string.
    std::string enumerate_devices_json() const;

    // W3C getUserMedia / getDisplayMedia stream lifecycle.
    bool open_stream(const std::string& stream_id,
                     bool want_video,
                     bool want_audio,
                     bool is_screen,
                     media::ScreenCaptureSource::FrameCallback screen_cb = nullptr);
    void close_stream(const std::string& stream_id);
    bool has_stream(const std::string& stream_id) const;
    void close_all();

    // Captures the latest live byte-order RGBA8 frame for <video>.srcObject rendering.
    bool capture_stream_video_frame(const std::string& stream_id, media::VideoFrame& out);

    // W3C MediaRecorder dataavailable chunk encoder/muxer (fMP4 H.264+AAC or WebM H.264+Opus).
    bool record_chunk(const std::string& stream_id,
                      const std::string& mime_type,
                      std::vector<uint8_t>& out_bytes);

    // W3C RTCPeerConnection SDP offer/answer generation with DTLS SHA-256 fingerprint.
    std::string rtc_create_offer(bool has_audio, bool has_video, bool has_datachannel);
    std::string rtc_create_answer(const std::string& remote_sdp);

    const media::rtc::DtlsIdentity& dtls_identity() const { return dtls_identity_; }

private:
    struct StreamEntry {
        std::unique_ptr<media::VideoCapture> video;
        std::unique_ptr<media::AudioCapture> audio;
        bool                                 is_screen = false;
        std::vector<uint8_t>                 fallback_screen_rgba;
        uint64_t                             fallback_screen_frame = 0;
    };

    std::unordered_map<std::string, std::unique_ptr<StreamEntry>> streams_;
    media::rtc::DtlsIdentity                                      dtls_identity_;
    uint64_t                                                      rtc_seed_counter_ = 1;
};

} // namespace brwsr
