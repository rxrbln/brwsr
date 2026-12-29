// HTML5 <audio>/<video> media playback controller built on krnl/lib/media
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/player.h"

#include "media/media.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace brwsr {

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

bool MediaElementPlayer::append_bytes(const uint8_t* data, size_t len, Node* target_node, std::string_view mime_hint) {
    if (!data || len == 0) return false;
    bool is_audio_mime = (mime_hint.find("audio/") != std::string_view::npos);
    bool is_video_mime = (mime_hint.find("video/") != std::string_view::npos);
    if (is_audio_mime && !is_video_mime) {
        _audio_raw.insert(_audio_raw.end(), data, data + len);
    } else if (is_video_mime && !is_audio_mime) {
        _video_raw.insert(_video_raw.end(), data, data + len);
    } else {
        _raw.insert(_raw.end(), data, data + len);
    }
    double saved_t = current_time;
    bool ok = decode_loaded(target_node);
    if (ok) {
        current_time = std::min(saved_t, duration);
        _audio_cursor_frame = static_cast<size_t>(current_time * _audio_rate);
    }
    return ok;
}

bool MediaElementPlayer::decode_track_buffer(const std::vector<uint8_t>& buf, bool want_audio, bool want_video) {
    if (buf.empty()) return false;
    media::MediaPipeline pipe;
    if (!pipe.open(buf.data(), buf.size())) return false;

    double d = static_cast<double>(pipe.duration_us()) * 1e-6;
    if (d > duration) duration = d;

    if (want_video) {
        if (const auto* vs = pipe.video_stream()) {
            video_width = vs->width;
            video_height = vs->height;
        }
    }

    bool decoded_any = false;
    if (want_audio && pipe.has_audio_decoder()) {
        media::AudioFrame af;
        if (pipe.decode_all_audio(af, 48000, 2, 1.0f) && af.valid()) {
            _audio_rate = af.sample_rate;
            _audio_ch = af.channels;
            _audio_pcm = std::move(af.samples);
            double adur = static_cast<double>(af.frames) / static_cast<double>(_audio_rate);
            if (adur > duration) duration = adur;
            decoded_any = true;
        }
    }

    if (want_video && pipe.has_video_decoder()) {
        pipe.seek_us(0);
        media::VideoFrame vf;
        bool got_v = false;
        while (_video_frames.size() < 600 && pipe.step(nullptr, nullptr, &vf, &got_v)) {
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
            decoded_any = true;
        }
    }
    return decoded_any || pipe.is_open();
}

bool MediaElementPlayer::decode_loaded(Node* target_node) {
    _audio_pcm.clear();
    _video_frames.clear();
    _last_video_idx = -1;
    duration = 0.0;

    bool ok = false;
    if (!_raw.empty()) ok |= decode_track_buffer(_raw, true, true);
    if (!_audio_raw.empty()) ok |= decode_track_buffer(_audio_raw, true, false);
    if (!_video_raw.empty()) ok |= decode_track_buffer(_video_raw, false, true);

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
    if (!target_node->media_image) target_node->media_image = std::make_shared<Image>();
    target_node->media_image->width = static_cast<int>(vf.w);
    target_node->media_image->height = static_cast<int>(vf.h);
    target_node->media_image->rgba = vf.rgba;
    target_node->media_image->gl_tex_id = 0;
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
