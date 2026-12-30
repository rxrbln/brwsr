// HTML5 <audio>/<video> media playback controller built on krnl/lib/media
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/player.h"

#include "media/media.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <time.h>

namespace brwsr {

namespace {

int64_t mono_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

constexpr size_t  kMaxCachedVideoFrames   = 600;
constexpr size_t  kEagerLoadVideoFrames   = 16;
constexpr int64_t kEagerLoadVideoMs       = 80;
constexpr size_t  kEagerAppendVideoFrames = 8;
constexpr int64_t kEagerAppendVideoMs     = 50;
constexpr size_t  kTickDecodeVideoFrames  = 8;
constexpr int64_t kTickDecodeVideoMs      = 25;
constexpr size_t  kSeekDecodeVideoFrames  = 16;
constexpr int64_t kSeekDecodeVideoMs      = 60;
constexpr size_t  kLazyAudioRawThreshold  = 2u << 20;

} // namespace

MediaElementPlayer::MediaElementPlayer() = default;
MediaElementPlayer::~MediaElementPlayer() = default;

void MediaElementPlayer::clear() {
    _raw.clear();
    _audio_raw.clear();
    _video_raw.clear();
    _audio_pcm.clear();
    _audio_cursor_frame = 0;
    _video_frames.clear();
    _last_video_idx = -1;
    _timeupdate_accum = 0.0;
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = false;
    _audio_dirty = false;
    current_time = 0.0;
    duration = 0.0;
    ready_state = 0;
    network_state = 0;
    video_width = 0;
    video_height = 0;
    ended = false;
}

bool MediaElementPlayer::load_bytes(const uint8_t* data, size_t len, Node* target_node) {
    clear();
    if (!data || len == 0) return false;
    _raw.assign(data, data + len);
    return decode_loaded(target_node);
}

bool MediaElementPlayer::probe_metadata(const std::vector<uint8_t>& buf, bool want_video) {
    if (buf.empty()) return false;
    media::MediaPipeline pipe;
    if (!pipe.open(buf.data(), buf.size())) return false;
    double d = static_cast<double>(pipe.duration_us()) * 1e-6;
    if (d > duration) duration = d;
    if (want_video) {
        if (const auto* vs = pipe.video_stream()) {
            if (vs->width > 0) video_width = vs->width;
            if (vs->height > 0) video_height = vs->height;
        }
    }
    return true;
}

bool MediaElementPlayer::append_bytes(const uint8_t* data, size_t len, Node* target_node, std::string_view mime_hint) {
    if (!data || len == 0) return false;
    const bool is_audio_mime = (mime_hint.find("audio/") != std::string_view::npos);
    const bool is_video_mime = (mime_hint.find("video/") != std::string_view::npos);
    const double saved_t = current_time;
    bool ok = false;

    if (is_audio_mime && !is_video_mime) {
        _audio_raw.insert(_audio_raw.end(), data, data + len);
        // Never touch or re-decode _video_frames when only the audio MSE buffer grows.
        if (paused && !_audio_pcm.empty() && _audio_raw.size() > kLazyAudioRawThreshold) {
            _audio_dirty = true;
            ok = probe_metadata(_audio_raw, false) || (ready_state > 0);
        } else {
            _audio_pcm.clear();
            _audio_dirty = false;
            ok = decode_track_buffer(_audio_raw, true, false, 0, 0, false);
        }
    } else if (is_video_mime && !is_audio_mime) {
        _video_raw.insert(_video_raw.end(), data, data + len);
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_eof = false;
        if (_video_frames.empty()) {
            // Decode a small initial batch synchronously so the first video frame renders immediately.
            _video_buf_dirty = false;
            ok = decode_track_buffer(_video_raw, false, true, kEagerAppendVideoFrames, kEagerAppendVideoMs, true);
        } else {
            // Already have decoded video frames: avoid O(N^2) synchronous H.264 re-decoding on
            // every MSE segment append; update container metadata now and decode further frames lazily.
            _video_buf_dirty = true;
            ok = probe_metadata(_video_raw, true) || (ready_state > 0);
        }
    } else {
        _raw.insert(_raw.end(), data, data + len);
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_eof = false;
        if (_video_frames.empty()) {
            _audio_pcm.clear();
            _audio_dirty = false;
            _video_buf_dirty = false;
            ok = decode_track_buffer(_raw, true, true, kEagerAppendVideoFrames, kEagerAppendVideoMs, true);
        } else {
            _video_buf_dirty = true;
            if (paused && !_audio_pcm.empty() && _raw.size() > kLazyAudioRawThreshold) {
                _audio_dirty = true;
                ok = probe_metadata(_raw, true) || (ready_state > 0);
            } else {
                _audio_dirty = false;
                ok = decode_track_buffer(_raw, true, false, 0, 0, false) || (ready_state > 0);
            }
        }
    }

    if (!ok && ready_state == 0) {
        network_state = 3; // NETWORK_NO_SOURCE
        return false;
    }

    ready_state = 4;   // HAVE_ENOUGH_DATA
    network_state = 1; // NETWORK_IDLE
    if (duration > 0.0) current_time = std::min(saved_t, duration);
    _audio_cursor_frame = static_cast<size_t>(current_time * static_cast<double>(_audio_rate));
    present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
    return true;
}

bool MediaElementPlayer::decode_track_buffer(const std::vector<uint8_t>& buf, bool want_audio, bool want_video,
                                             size_t max_video_frames, int64_t max_video_ms, bool keep_video_pipe) {
    if (buf.empty()) return false;
    auto pipe = std::make_unique<media::MediaPipeline>();
    if (!pipe->open(buf.data(), buf.size())) return false;

    double d = static_cast<double>(pipe->duration_us()) * 1e-6;
    if (d > duration) duration = d;

    if (want_video) {
        if (const auto* vs = pipe->video_stream()) {
            if (vs->width > 0) video_width = vs->width;
            if (vs->height > 0) video_height = vs->height;
        }
    }

    bool decoded_any = false;
    if (want_audio && pipe->has_audio_decoder()) {
        media::AudioFrame af;
        if (pipe->decode_all_audio(af, 48000, 2, 1.0f) && af.valid()) {
            _audio_rate = af.sample_rate;
            _audio_ch = af.channels;
            _audio_pcm = std::move(af.samples);
            double adur = static_cast<double>(af.frames) / static_cast<double>(_audio_rate);
            if (adur > duration) duration = adur;
            decoded_any = true;
        }
    }

    if (want_video && pipe->has_video_decoder() && max_video_frames > 0) {
        pipe->seek_us(0);
        const int64_t t0 = mono_ms();
        size_t decoded_here = 0;
        bool hit_eof = false;
        media::VideoFrame vf;
        bool got_v = false;
        while (_video_frames.size() < kMaxCachedVideoFrames && decoded_here < max_video_frames) {
            if (decoded_here >= 1 && max_video_ms > 0 && (mono_ms() - t0) >= max_video_ms) break;
            if (!pipe->step(nullptr, nullptr, &vf, &got_v)) {
                hit_eof = true;
                break;
            }
            if (!got_v || !vf.valid()) continue;
            DecodedVideo dv;
            dv.pts_sec = (vf.pts_us != media::kNoPts) ? (static_cast<double>(vf.pts_us) * 1e-6)
                                                      : (static_cast<double>(_video_frames.size()) / 30.0);
            dv.w = vf.width;
            dv.h = vf.height;
            dv.rgba = std::move(vf.rgba);
            if (video_width == 0) { video_width = dv.w; video_height = dv.h; }
            double end_t = dv.pts_sec + std::max(0.033, static_cast<double>(vf.duration_us) * 1e-6);
            if (end_t > duration) duration = end_t;
            _video_frames.push_back(std::move(dv));
            ++decoded_here;
            decoded_any = true;
        }
        if (keep_video_pipe) {
            _video_eof = hit_eof;
            if (!hit_eof && _video_frames.size() < kMaxCachedVideoFrames) {
                _video_pipe = std::move(pipe);
                _video_pipe_data = buf.data();
                _video_pipe_size = buf.size();
            } else {
                _video_pipe.reset();
                _video_pipe_data = nullptr;
                _video_pipe_size = 0;
            }
        }
    }
    return decoded_any || (pipe ? pipe->is_open() : true);
}

void MediaElementPlayer::decode_pending_audio_if_needed() {
    if (!_audio_dirty) return;
    _audio_dirty = false;
    const std::vector<uint8_t>& abuf = !_audio_raw.empty() ? _audio_raw : _raw;
    if (abuf.empty()) return;
    _audio_pcm.clear();
    decode_track_buffer(abuf, true, false, 0, 0, false);
}

void MediaElementPlayer::decode_more_video_if_needed(double target_time, size_t max_new_frames, int64_t max_ms) {
    const std::vector<uint8_t>& vbuf = !_video_raw.empty() ? _video_raw : _raw;
    if (vbuf.empty() || max_new_frames == 0 || _video_frames.size() >= kMaxCachedVideoFrames) return;

    const bool need_more = _video_frames.empty() || (target_time + 0.25 > _video_frames.back().pts_sec);
    if (!need_more) return;
    if (_video_eof && !_video_buf_dirty) return;

    const bool pipe_fresh = _video_pipe && !_video_buf_dirty &&
                            _video_pipe_data == vbuf.data() && _video_pipe_size == vbuf.size();
    if (!pipe_fresh) {
        _video_pipe = std::make_unique<media::MediaPipeline>();
        if (!_video_pipe->open(vbuf.data(), vbuf.size()) || !_video_pipe->has_video_decoder()) {
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
            _video_eof = true;
            _video_buf_dirty = false;
            return;
        }
        _video_pipe_data = vbuf.data();
        _video_pipe_size = vbuf.size();
        _video_buf_dirty = false;
        _video_eof = false;
        double d = static_cast<double>(_video_pipe->duration_us()) * 1e-6;
        if (d > duration) duration = d;

        double seek_t = 0.0;
        if (!_video_frames.empty()) {
            seek_t = (target_time > _video_frames.back().pts_sec + 1.0)
                ? target_time
                : _video_frames.back().pts_sec;
        } else {
            seek_t = target_time;
        }
        _video_pipe->seek_us(static_cast<int64_t>(std::max(0.0, seek_t) * 1e6));
    }

    const int64_t t0 = mono_ms();
    const double last_pts = _video_frames.empty() ? -1.0 : _video_frames.back().pts_sec;
    size_t decoded_new = 0;
    size_t steps = 0;
    const size_t max_steps = max_new_frames * 6;
    media::VideoFrame vf;
    bool got_v = false;
    while (_video_frames.size() < kMaxCachedVideoFrames && decoded_new < max_new_frames && steps < max_steps) {
        if (decoded_new >= 1 && max_ms > 0 && (mono_ms() - t0) >= max_ms) break;
        if (!_video_pipe->step(nullptr, nullptr, &vf, &got_v)) {
            _video_eof = true;
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
            break;
        }
        ++steps;
        if (!got_v || !vf.valid()) continue;
        double pts = (vf.pts_us != media::kNoPts) ? (static_cast<double>(vf.pts_us) * 1e-6)
                                                  : (static_cast<double>(_video_frames.size()) / 30.0);
        if (last_pts >= 0.0 && pts <= last_pts + 1e-4) continue;
        DecodedVideo dv;
        dv.pts_sec = pts;
        dv.w = vf.width;
        dv.h = vf.height;
        dv.rgba = std::move(vf.rgba);
        if (video_width == 0) { video_width = dv.w; video_height = dv.h; }
        double end_t = dv.pts_sec + std::max(0.033, static_cast<double>(vf.duration_us) * 1e-6);
        if (end_t > duration) duration = end_t;
        _video_frames.push_back(std::move(dv));
        ++decoded_new;
    }
}

bool MediaElementPlayer::decode_loaded(Node* target_node) {
    _audio_pcm.clear();
    _audio_cursor_frame = 0;
    current_time = 0.0;
    ended = false;
    _video_frames.clear();
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = false;
    _audio_dirty = false;
    _last_video_idx = -1;
    duration = 0.0;

    bool ok = false;
    if (!_raw.empty()) ok |= decode_track_buffer(_raw, true, true, kEagerLoadVideoFrames, kEagerLoadVideoMs, true);
    if (!_audio_raw.empty()) ok |= decode_track_buffer(_audio_raw, true, false, 0, 0, false);
    if (!_video_raw.empty()) ok |= decode_track_buffer(_video_raw, false, true, kEagerLoadVideoFrames, kEagerLoadVideoMs, true);

    if (!ok) {
        network_state = 3; // NETWORK_NO_SOURCE
        return false;
    }

    ready_state = 4;   // HAVE_ENOUGH_DATA
    network_state = 1; // NETWORK_IDLE
    present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
    return true;
}

bool MediaElementPlayer::play() {
    if (ready_state == 0) return false;
    decode_pending_audio_if_needed();
    if (ended) {
        current_time = 0.0;
        _audio_cursor_frame = 0;
        ended = false;
    }
    paused = false;
    return true;
}

void MediaElementPlayer::pause() {
    paused = true;
}

void MediaElementPlayer::seek(double seconds, Node* target_node) {
    if (!std::isfinite(seconds)) return;
    current_time = std::clamp(seconds, 0.0, std::max(0.0, duration));
    _audio_cursor_frame = static_cast<size_t>(current_time * static_cast<double>(_audio_rate));
    ended = (duration > 0.0 && current_time >= duration);
    decode_more_video_if_needed(current_time, kSeekDecodeVideoFrames, kSeekDecodeVideoMs);
    present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
}

void MediaElementPlayer::present_video_frame(double time_sec, Node* target_node) {
    if (!target_node || _video_frames.empty()) return;
    int best = 0;
    for (int i = 0; i < static_cast<int>(_video_frames.size()); ++i) {
        if (_video_frames[static_cast<size_t>(i)].pts_sec <= time_sec + 1e-4) best = i;
        else break;
    }
    if (best == _last_video_idx && target_node->media_image && target_node->media_image->valid()) return;
    _last_video_idx = best;
    const auto& vf = _video_frames[static_cast<size_t>(best)];
    // Publish a fresh immutable Image snapshot so Main Thread compositing never races with frame updates
    auto img = std::make_shared<Image>();
    img->width = static_cast<int>(vf.w);
    img->height = static_cast<int>(vf.h);
    img->rgba = vf.rgba;
    img->gl_tex_id = 0;
    target_node->media_image = std::move(img);
}

void MediaElementPlayer::sync_node_ui(Node* target_node) const {
    if (!target_node) return;
    target_node->media_ui.has_controls = target_node->has_attr("controls");
    target_node->media_ui.playing = !paused && !ended;
    target_node->media_ui.muted = muted;
    target_node->media_ui.current_sec = static_cast<float>(current_time);
    target_node->media_ui.duration_sec = static_cast<float>(duration);
    target_node->media_ui.progress = (duration > 1e-4) ? std::clamp(static_cast<float>(current_time / duration), 0.0f, 1.0f) : 0.0f;
}

bool MediaElementPlayer::tick(double dt_sec, PlatformAudio* audio_out, Node* target_node,
                              bool& out_timeupdate, bool& out_ended) {
    out_timeupdate = false;
    out_ended = false;
    if (paused || ready_state == 0) return false;

    decode_pending_audio_if_needed();

    const double step = std::max(0.0, dt_sec) * std::clamp(static_cast<double>(playback_rate), 0.25, 4.0);
    current_time += step;
    _timeupdate_accum += step;

    // Push newly elapsed audio slice to PlatformAudio
    if (!_audio_pcm.empty() && audio_out && audio_out->is_open()) {
        size_t total_frames = _audio_pcm.size() / std::max<uint32_t>(1u, _audio_ch);
        size_t target_frame = std::min(total_frames, static_cast<size_t>(current_time * static_cast<double>(_audio_rate)));
        if (target_frame > _audio_cursor_frame) {
            size_t count = target_frame - _audio_cursor_frame;
            float gain = muted ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
            std::vector<float> slice(count * _audio_ch);
            const float* src = _audio_pcm.data() + _audio_cursor_frame * _audio_ch;
            for (size_t i = 0; i < slice.size(); ++i) slice[i] = src[i] * gain;
            audio_out->queue_f32(slice.data(), slice.size());
            _audio_cursor_frame = target_frame;
        }
    }

    if (duration > 0.0 && current_time >= duration) {
        if (loop) {
            current_time = std::fmod(current_time, duration);
            _audio_cursor_frame = static_cast<size_t>(current_time * static_cast<double>(_audio_rate));
        } else {
            current_time = duration;
            paused = true;
            ended = true;
            out_ended = true;
            out_timeupdate = true;
        }
    } else if (_timeupdate_accum >= 0.25) {
        _timeupdate_accum = 0.0;
        out_timeupdate = true;
    }

    decode_more_video_if_needed(current_time, kTickDecodeVideoFrames, kTickDecodeVideoMs);
    int prev_vid = _last_video_idx;
    present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
    return (prev_vid != _last_video_idx) || out_timeupdate || out_ended || (target_node && target_node->has_attr("controls"));
}

size_t MediaElementPlayer::decoded_audio_frames() const {
    return _audio_ch ? (_audio_pcm.size() / _audio_ch) : 0;
}

size_t MediaElementPlayer::decoded_video_frames() const {
    return _video_frames.size();
}

} // namespace brwsr
