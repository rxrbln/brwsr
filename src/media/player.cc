// HTML5 <audio>/<video> media playback controller built on krnl/lib/media
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/player.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <time.h>

#ifdef BRWSR_KRNL
namespace std {
using ::cbrt;
} // namespace std
#endif

#include "core/memory_profile.h"
#include "core/thread_pool.h"
#include "media/media.h"

#ifndef BRWSR_KRNL
#include <condition_variable>
#include <mutex>
#endif

namespace brwsr {

namespace {

int64_t mono_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

constexpr int64_t kEagerLoadVideoMs       = 80;
constexpr int64_t kEagerAppendVideoMs     = 50;
constexpr int64_t kTickDecodeVideoMs      = 25;
constexpr int64_t kAsyncVideoChunkMs      = 40;
constexpr int64_t kSeekDecodeVideoMs      = 60;
constexpr int64_t kEagerAudioDecodeMs     = 30;
constexpr int64_t kAsyncAudioChunkMs      = 16;
constexpr int64_t kSyncAudioRescueMs      = 6;

struct AudioWindowPolicy {
    size_t target_ahead_frames;
    size_t low_water_frames;
    size_t critical_frames;
    size_t eager_frames;
    size_t bg_chunk_frames;
};

AudioWindowPolicy audio_window_policy(uint32_t rate) {
    const auto prof = active_memory_profile();
    const uint32_t r = rate ? rate : 48000u;
    if (prof.tier == DeviceTier::WatchULV) {
        return {
            static_cast<size_t>(r) * 2u,       // 2.0s max ahead (~768 KB)
            static_cast<size_t>(r),            // 1.0s low-water trigger
            static_cast<size_t>(r) / 6u,       // 0.16s sync rescue
            static_cast<size_t>(r) / 2u,       // 0.5s initial eager decode
            static_cast<size_t>(r) / 2u,       // 0.5s per background batch
        };
    }
    return {
        static_cast<size_t>(r) * 3u,           // 3.0s max ahead (~1.15 MB)
        static_cast<size_t>(r) * 3u / 2u,      // 1.5s low-water trigger
        static_cast<size_t>(r) / 5u,           // 0.2s sync rescue
        static_cast<size_t>(r) * 3u / 4u,      // 0.75s initial eager decode
        static_cast<size_t>(r) * 3u / 4u,      // 0.75s per background batch
    };
}

// Helper: step an open MediaPipeline's audio decoder for up to max_frames or max_ms,
// resampling chunks to (dst_rate, dst_ch) and splicing cleanly past skip_before_us / skip_packets.
struct AudioStepResult {
    std::vector<float> pcm;
    size_t frames = 0;
    int64_t end_us = 0;
    int64_t last_pkt_pts_us = -1;
    size_t packets = 0;
    double max_duration = 0.0;
    bool eof = false;
};

void step_audio_pipeline(media::MediaPipeline& pipe,
                         uint32_t dst_rate, uint32_t dst_ch,
                         size_t max_frames, int64_t max_ms,
                         int64_t resume_from_us,
                         int64_t skip_up_to_pkt_pts_us,
                         bool trim_overlap,
                         size_t skip_nop_packets,
                         AudioStepResult& res) {
    res = AudioStepResult{};
    res.end_us = resume_from_us;
    res.last_pkt_pts_us = skip_up_to_pkt_pts_us;
    if (!pipe.is_open() || !pipe.has_audio_decoder() || max_frames == 0) {
        res.eof = true;
        return;
    }

    const int64_t t0 = mono_ms();
    media::AudioFrame chunk;
    media::AudioFrame conv;
    bool got_a = false;
    size_t skipped_nop = 0;
    int64_t cur_us = resume_from_us;

    while (res.frames < max_frames) {
        if (res.frames > 0 && max_ms > 0 && (mono_ms() - t0) >= max_ms) break;
        if (!pipe.step(&chunk, &got_a, nullptr, nullptr)) {
            res.eof = true;
            break;
        }
        if (!got_a || !chunk.valid()) continue;

        const bool has_pts = (chunk.pts_us != media::kNoPts);
        if (!has_pts && skipped_nop < skip_nop_packets) {
            ++skipped_nop;
            continue;
        }
        if (trim_overlap && has_pts && skip_up_to_pkt_pts_us >= 0 && chunk.pts_us <= skip_up_to_pkt_pts_us) {
            continue; // Already decoded packet before MSE append/resume
        }
        ++res.packets;

        const media::AudioFrame* src_af = &chunk;
        if (chunk.sample_rate != dst_rate || chunk.channels != dst_ch) {
            media::AudioResampler::convert(chunk, dst_rate, dst_ch, 1.0f, conv);
            if (!conv.valid()) continue;
            src_af = &conv;
        }

        const int64_t chunk_dur_us = (dst_rate > 0)
            ? static_cast<int64_t>((static_cast<uint64_t>(src_af->frames) * 1000000ULL) / dst_rate)
            : 0;
        const int64_t chunk_pts_us = has_pts ? chunk.pts_us : cur_us;
        const int64_t chunk_end_us = chunk_pts_us + chunk_dur_us;

        size_t start_frame = 0;
        if (trim_overlap && has_pts && resume_from_us > 0) {
            if (chunk_pts_us < resume_from_us && chunk_end_us > resume_from_us) {
                int64_t ov_us = resume_from_us - chunk_pts_us;
                size_t ov_frames = static_cast<size_t>((static_cast<uint64_t>(ov_us) * dst_rate) / 1000000ULL);
                if (ov_frames < src_af->frames) start_frame = ov_frames;
            }
            trim_overlap = false;
        }

        const size_t take_frames = static_cast<size_t>(src_af->frames) - start_frame;
        if (take_frames == 0) continue;
        const size_t sample_off = start_frame * dst_ch;
        const size_t sample_cnt = take_frames * dst_ch;
        if (sample_off + sample_cnt > src_af->samples.size()) continue;

        res.pcm.insert(res.pcm.end(),
                       src_af->samples.data() + sample_off,
                       src_af->samples.data() + sample_off + sample_cnt);
        res.frames += take_frames;
        cur_us = std::max(cur_us, chunk_end_us);
        res.end_us = cur_us;
        if (has_pts) res.last_pkt_pts_us = chunk.pts_us;
        double end_sec = static_cast<double>(cur_us) * 1e-6;
        if (end_sec > res.max_duration) res.max_duration = end_sec;
    }
}

} // namespace

struct MediaElementPlayer::AsyncAudioState {
#ifndef BRWSR_KRNL
    std::mutex mu;
    std::condition_variable cv;
#endif
    bool in_flight = false;
    uint64_t generation = 0;
    uint64_t result_gen = 0;
    bool has_result = false;
    AudioStepResult result;
    std::unique_ptr<media::MediaPipeline> pipe;
};

struct MediaElementPlayer::AsyncVideoState {
    struct StepResult {
        std::deque<DecodedVideo> frames;
        size_t total_bytes = 0;
        uint32_t video_width = 0;
        uint32_t video_height = 0;
        double max_duration = 0.0;
        bool eof = false;
    };

    static void step_pipeline(media::MediaPipeline& pipe,
                              double last_pts_in,
                              size_t max_new_frames,
                              size_t max_new_bytes,
                              bool allow_first_over_budget,
                              int64_t max_ms,
                              StepResult& res) {
        res = StepResult{};
        if (!pipe.is_open() || !pipe.has_video_decoder() || max_new_frames == 0) {
            res.eof = !pipe.is_open() || !pipe.has_video_decoder();
            return;
        }

        const int64_t t0 = mono_ms();
        double last_pts = last_pts_in;
        size_t decoded_new = 0;
        size_t steps = 0;
        const size_t max_steps = std::max<size_t>(max_new_frames * 16u, 128u);
        media::VideoFrame vf;
        bool got_v = false;
        while (decoded_new < max_new_frames && steps < max_steps) {
            if ((!allow_first_over_budget || decoded_new > 0) && res.total_bytes >= max_new_bytes) break;
            if (decoded_new >= 1 && max_ms > 0 && (mono_ms() - t0) >= max_ms) break;
            if (!pipe.step(nullptr, nullptr, &vf, &got_v)) {
                res.eof = true;
                break;
            }
            ++steps;
            if (!got_v || !vf.valid()) continue;
            double pts = (vf.pts_us != media::kNoPts)
                             ? (static_cast<double>(vf.pts_us) * 1e-6)
                             : ((last_pts >= 0.0) ? (last_pts + 1.0 / 30.0) : 0.0);
            if (last_pts >= 0.0 && pts <= last_pts + 1e-4) continue;

            const size_t fbytes = vf.rgba.size();
            auto img = std::make_shared<Image>();
            img->width = static_cast<int>(vf.width);
            img->height = static_cast<int>(vf.height);
            img->rgba = std::move(vf.rgba);

            DecodedVideo dv;
            dv.pts_sec = pts;
            dv.w = vf.width;
            dv.h = vf.height;
            dv.byte_size = fbytes;
            dv.image = std::move(img);

            if (res.video_width == 0) {
                res.video_width = dv.w;
                res.video_height = dv.h;
            }
            double end_t = dv.pts_sec + std::max(0.033, static_cast<double>(vf.duration_us) * 1e-6);
            if (end_t > res.max_duration) res.max_duration = end_t;
            last_pts = dv.pts_sec;
            res.total_bytes += dv.byte_size;
            res.frames.push_back(std::move(dv));
            ++decoded_new;
        }
    }

#ifndef BRWSR_KRNL
    std::mutex mu;
    std::condition_variable cv;
#endif
    bool in_flight = false;
    uint64_t generation = 0;
    uint64_t result_gen = 0;
    bool has_result = false;
    StepResult result;
    std::unique_ptr<media::MediaPipeline> pipe;
};

MediaElementPlayer::MediaElementPlayer()
    : _audio_async(std::make_shared<AsyncAudioState>()),
      _video_async(std::make_shared<AsyncVideoState>()) {}

MediaElementPlayer::~MediaElementPlayer() {
    wait_audio_worker();
    wait_video_worker();
}

void MediaElementPlayer::wait_audio_worker() {
    if (!_audio_async) return;
#ifndef BRWSR_KRNL
    std::unique_lock<std::mutex> lk(_audio_async->mu);
    ++_audio_async->generation;
    _audio_async->cv.wait(lk, [&]() { return !_audio_async->in_flight; });
    if (_audio_async->pipe && !_audio_pipe) {
        _audio_pipe = std::move(_audio_async->pipe);
    } else {
        _audio_async->pipe.reset();
    }
    _audio_async->has_result = false;
    _audio_async->result = AudioStepResult{};
#else
    ++_audio_async->generation;
    _audio_async->has_result = false;
    _audio_async->pipe.reset();
#endif
}

void MediaElementPlayer::harvest_audio_worker() {
    if (!_audio_async) return;
    AudioStepResult harvested;
    bool got = false;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_audio_async->mu);
        if (_audio_async->in_flight || !_audio_async->has_result) return;
        if (_audio_async->result_gen == _audio_async->generation) {
            harvested = std::move(_audio_async->result);
            if (_audio_async->pipe) _audio_pipe = std::move(_audio_async->pipe);
            got = true;
        } else {
            _audio_async->pipe.reset();
        }
        _audio_async->has_result = false;
        _audio_async->result = AudioStepResult{};
    }
#else
    if (!_audio_async->has_result) return;
    if (_audio_async->result_gen == _audio_async->generation) {
        harvested = std::move(_audio_async->result);
        if (_audio_async->pipe) _audio_pipe = std::move(_audio_async->pipe);
        got = true;
    }
    _audio_async->has_result = false;
    _audio_async->result = AudioStepResult{};
#endif
    if (!got) return;
    if (!harvested.pcm.empty()) {
        for (float s : harvested.pcm) _audio_pcm.push_back(s);
        _audio_decoded_end_us = std::max(_audio_decoded_end_us, harvested.end_us);
        if (harvested.last_pkt_pts_us >= 0) _audio_last_pkt_pts_us = harvested.last_pkt_pts_us;
        _audio_packets_decoded += harvested.packets;
        const size_t end_frame = _audio_base_frame + buffered_audio_frames();
        if (end_frame > _audio_decoded_total_frames) _audio_decoded_total_frames = end_frame;
        if (harvested.max_duration > duration) duration = harvested.max_duration;
    }
    if (harvested.eof) {
        _audio_eof = true;
        double adur = static_cast<double>(_audio_base_frame + buffered_audio_frames()) /
                      static_cast<double>(std::max<uint32_t>(1u, _audio_rate));
        if (adur > duration) duration = adur;
    }
}

const std::vector<uint8_t>& MediaElementPlayer::active_audio_buf() const {
    return !_audio_raw.empty() ? _audio_raw : _raw;
}

bool MediaElementPlayer::open_audio_pipe_locked(std::unique_ptr<media::MediaPipeline>& pipe,
                                                const std::vector<uint8_t>& buf, int64_t seek_us_pos) {
    if (buf.empty()) return false;
    pipe = std::make_unique<media::MediaPipeline>();
    if (!pipe->open(buf.data(), buf.size())) {
        pipe.reset();
        return false;
    }
    double d = static_cast<double>(pipe->duration_us()) * 1e-6;
    if (d > duration) duration = d;
    if (!pipe->has_audio_decoder()) {
        pipe.reset();
        return false;
    }
    pipe->seek_us(std::max<int64_t>(0, seek_us_pos));
    return true;
}

void MediaElementPlayer::discard_consumed_audio() {
    if (_audio_ch == 0 || _audio_pcm.empty()) return;
    if (_audio_cursor_frame <= _audio_base_frame) return;
    const size_t buffered = _audio_pcm.size() / _audio_ch;
    const size_t consumed = std::min(buffered, _audio_cursor_frame - _audio_base_frame);
    if (consumed == 0) return;
    const size_t drop_samples = consumed * _audio_ch;
    for (size_t i = 0; i < drop_samples && !_audio_pcm.empty(); ++i) _audio_pcm.pop_front();
    _audio_base_frame += consumed;
}

void MediaElementPlayer::reset_audio_stream(double seek_sec) {
    wait_audio_worker();
    _audio_pcm.clear();
    _audio_pipe.reset();
    _audio_pipe_data = nullptr;
    _audio_pipe_size = 0;
    _audio_eof = false;
    _audio_buf_dirty = true;
    const double clamped = std::max(0.0, seek_sec);
    _audio_base_frame = static_cast<size_t>(clamped * static_cast<double>(_audio_rate));
    _audio_cursor_frame = _audio_base_frame;
    _audio_decoded_end_us = static_cast<int64_t>(clamped * 1e6);
    _audio_last_pkt_pts_us = -1;
    _audio_packets_decoded = 0;
}

size_t MediaElementPlayer::step_audio_sync(size_t target_ahead_frames, int64_t max_ms) {
    harvest_audio_worker();
    const std::vector<uint8_t>& abuf = active_audio_buf();
    if (abuf.empty()) return 0;

    // If a background worker currently owns _audio_pipe, don't duplicate decode synchronously unless needed.
#ifndef BRWSR_KRNL
    if (_audio_async) {
        std::lock_guard<std::mutex> lk(_audio_async->mu);
        if (_audio_async->in_flight) return 0;
    }
#endif

    const size_t end_frame = _audio_base_frame + buffered_audio_frames();
    const size_t buffered_ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
    if (buffered_ahead >= target_ahead_frames) return 0;
    if (_audio_eof && !_audio_buf_dirty) return 0;

    bool reopened = false;
    const bool pipe_fresh = _audio_pipe && !_audio_buf_dirty &&
                            _audio_pipe_data == abuf.data() && _audio_pipe_size == abuf.size();
    if (!pipe_fresh) {
        const int64_t resume_us = _audio_decoded_end_us;
        if (!open_audio_pipe_locked(_audio_pipe, abuf, resume_us)) {
            _audio_pipe.reset();
            _audio_pipe_data = nullptr;
            _audio_pipe_size = 0;
            _audio_buf_dirty = false;
            _audio_eof = true;
            return 0;
        }
        _audio_pipe_data = abuf.data();
        _audio_pipe_size = abuf.size();
        _audio_buf_dirty = false;
        _audio_eof = false;
        _audio_has_track = true;
        reopened = true;
    }

    const size_t need_frames = target_ahead_frames - buffered_ahead;
    AudioStepResult res;
    step_audio_pipeline(*_audio_pipe, _audio_rate, _audio_ch, need_frames, max_ms,
                        _audio_decoded_end_us,
                        reopened ? _audio_last_pkt_pts_us : -1,
                        reopened && (_audio_decoded_end_us > 0 || _audio_last_pkt_pts_us >= 0),
                        reopened ? _audio_packets_decoded : 0u,
                        res);

    if (!res.pcm.empty()) {
        for (float s : res.pcm) _audio_pcm.push_back(s);
        _audio_decoded_end_us = std::max(_audio_decoded_end_us, res.end_us);
        if (res.last_pkt_pts_us >= 0) _audio_last_pkt_pts_us = res.last_pkt_pts_us;
        _audio_packets_decoded += res.packets;
        const size_t new_end = _audio_base_frame + buffered_audio_frames();
        if (new_end > _audio_decoded_total_frames) _audio_decoded_total_frames = new_end;
        if (res.max_duration > duration) duration = res.max_duration;
    }
    if (res.eof) {
        _audio_eof = true;
        double adur = static_cast<double>(_audio_base_frame + buffered_audio_frames()) /
                      static_cast<double>(std::max<uint32_t>(1u, _audio_rate));
        if (adur > duration) duration = adur;
    }
    return res.frames;
}

void MediaElementPlayer::kick_audio_prefetch_if_needed() {
    harvest_audio_worker();
    const std::vector<uint8_t>& abuf = active_audio_buf();
    if (abuf.empty() || !_audio_async) return;
    if (_audio_eof && !_audio_buf_dirty) return;

    const auto pol = audio_window_policy(_audio_rate);
    const size_t end_frame = _audio_base_frame + buffered_audio_frames();
    const size_t ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
    if (ahead >= pol.low_water_frames) return;

    uint64_t gen = 0;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_audio_async->mu);
        if (_audio_async->in_flight) return;
        gen = _audio_async->generation;
    }
#else
    gen = _audio_async->generation;
#endif

    // Ensure _audio_pipe is open on the current buffer before handing ownership to the worker.
    bool reopened = false;
    const bool pipe_fresh = _audio_pipe && !_audio_buf_dirty &&
                            _audio_pipe_data == abuf.data() && _audio_pipe_size == abuf.size();
    if (!pipe_fresh) {
        if (!open_audio_pipe_locked(_audio_pipe, abuf, _audio_decoded_end_us)) {
            _audio_pipe.reset();
            _audio_pipe_data = nullptr;
            _audio_pipe_size = 0;
            _audio_buf_dirty = false;
            _audio_eof = true;
            return;
        }
        _audio_pipe_data = abuf.data();
        _audio_pipe_size = abuf.size();
        _audio_buf_dirty = false;
        _audio_eof = false;
        _audio_has_track = true;
        reopened = true;
    }

    const size_t want_frames = std::min(pol.bg_chunk_frames,
                                        (pol.target_ahead_frames > ahead) ? (pol.target_ahead_frames - ahead) : pol.bg_chunk_frames);
    const uint32_t rate = _audio_rate;
    const uint32_t ch = _audio_ch;
    const int64_t resume_us = _audio_decoded_end_us;
    const int64_t last_pts = reopened ? _audio_last_pkt_pts_us : -1;
    const bool trim_ov = reopened && (resume_us > 0 || last_pts >= 0);
    const size_t skip_nop = reopened ? _audio_packets_decoded : 0u;
    std::shared_ptr<AsyncAudioState> state = _audio_async;

#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(state->mu);
        state->in_flight = true;
        state->pipe = std::move(_audio_pipe);
    }
#else
    state->in_flight = true;
    state->pipe = std::move(_audio_pipe);
#endif

    global_thread_pool().submit([state, gen, rate, ch, want_frames, resume_us, last_pts, trim_ov, skip_nop]() {
        AudioStepResult res;
        if (state->pipe) {
            step_audio_pipeline(*state->pipe, rate, ch, want_frames, kAsyncAudioChunkMs,
                                resume_us, last_pts, trim_ov, skip_nop, res);
        } else {
            res.eof = true;
        }
#ifndef BRWSR_KRNL
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->result = std::move(res);
            state->result_gen = gen;
            state->has_result = true;
            state->in_flight = false;
        }
        state->cv.notify_all();
#else
        state->result = std::move(res);
        state->result_gen = gen;
        state->has_result = true;
        state->in_flight = false;
#endif
    });

#ifdef BRWSR_KRNL
    harvest_audio_worker();
#endif
}

void MediaElementPlayer::wait_video_worker() {
    if (!_video_async) return;
#ifndef BRWSR_KRNL
    std::unique_lock<std::mutex> lk(_video_async->mu);
    ++_video_async->generation;
    _video_async->cv.wait(lk, [&]() { return !_video_async->in_flight; });
    if (_video_async->pipe) {
        // Discard worker pipe since any in-flight frames from the old generation are dropped.
        _video_async->pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_buf_dirty = true;
    }
    _video_async->has_result = false;
    _video_async->result = AsyncVideoState::StepResult{};
#else
    ++_video_async->generation;
    if (_video_async->pipe) {
        _video_async->pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_buf_dirty = true;
    }
    _video_async->has_result = false;
    _video_async->result = AsyncVideoState::StepResult{};
#endif
}

void MediaElementPlayer::harvest_video_worker() {
    if (!_video_async) return;
    AsyncVideoState::StepResult harvested;
    bool got = false;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_video_async->mu);
        if (_video_async->in_flight || !_video_async->has_result) return;
        if (_video_async->result_gen == _video_async->generation) {
            harvested = std::move(_video_async->result);
            if (!harvested.eof && _video_async->pipe) {
                _video_pipe = std::move(_video_async->pipe);
            } else {
                _video_async->pipe.reset();
            }
            got = true;
        } else {
            _video_async->pipe.reset();
        }
        _video_async->has_result = false;
        _video_async->result = AsyncVideoState::StepResult{};
    }
#else
    if (!_video_async->has_result) return;
    if (_video_async->result_gen == _video_async->generation) {
        harvested = std::move(_video_async->result);
        if (!harvested.eof && _video_async->pipe) {
            _video_pipe = std::move(_video_async->pipe);
        } else {
            _video_async->pipe.reset();
        }
        got = true;
    } else {
        _video_async->pipe.reset();
    }
    _video_async->has_result = false;
    _video_async->result = AsyncVideoState::StepResult{};
#endif
    if (!got) return;
    if (!harvested.frames.empty()) {
        if (_video_frames.empty()) {
            _video_frames = std::move(harvested.frames);
            _video_window_bytes = harvested.total_bytes;
        } else {
            for (auto& dv : harvested.frames) {
                if (dv.pts_sec <= _video_frames.back().pts_sec + 1e-4) continue;
                _video_window_bytes += dv.byte_size;
                _video_frames.push_back(std::move(dv));
            }
        }
        if (video_width == 0 && harvested.video_width > 0) {
            video_width = harvested.video_width;
            video_height = harvested.video_height;
        }
        if (harvested.max_duration > duration) duration = harvested.max_duration;
    }
    if (harvested.eof) {
        _video_eof = true;
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
    }
}

const std::vector<uint8_t>& MediaElementPlayer::active_video_buf() const {
    return !_video_raw.empty() ? _video_raw : _raw;
}

size_t MediaElementPlayer::buffered_video_frames_ahead(double time_sec) const {
    size_t ahead = 0;
    for (const auto& dv : _video_frames) {
        if (dv.pts_sec > time_sec + 1e-4) ++ahead;
    }
    return ahead;
}

void MediaElementPlayer::reset_video_window() {
    wait_video_worker();
    _video_frames.clear();
    _video_window_bytes = 0;
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = true;
    _last_presented_pts = -1.0;
}

void MediaElementPlayer::clear() {
    wait_audio_worker();
    wait_video_worker();
    _raw.clear();
    _audio_raw.clear();
    _video_raw.clear();
    _audio_pcm.clear();
    _audio_gain_scratch.clear();
    _audio_base_frame = 0;
    _audio_cursor_frame = 0;
    _audio_decoded_total_frames = 0;
    _audio_decoded_end_us = 0;
    _audio_last_pkt_pts_us = -1;
    _audio_packets_decoded = 0;
    _audio_pipe.reset();
    _audio_pipe_data = nullptr;
    _audio_pipe_size = 0;
    _audio_eof = false;
    _audio_buf_dirty = false;
    _audio_has_track = false;
    _video_frames.clear();
    _video_window_bytes = 0;
    _last_presented_pts = -1.0;
    _timeupdate_accum = 0.0;
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = false;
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
    if (pipe.has_audio_decoder()) _audio_has_track = true;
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
    const auto apol = audio_window_policy(_audio_rate);
    const auto vprof = active_memory_profile();
    const size_t init_vframes = std::max<size_t>(2u, vprof.video_window_frames);
    bool ok = false;

    if (is_audio_mime && !is_video_mime) {
        // Synchronize with any in-flight background audio worker before mutating _audio_raw,
        // WITHOUT clearing _audio_pcm or re-decoding from byte 0!
        wait_audio_worker();
        harvest_audio_worker();
        _audio_raw.insert(_audio_raw.end(), data, data + len);
        _audio_pipe.reset();
        _audio_pipe_data = nullptr;
        _audio_pipe_size = 0;
        _audio_buf_dirty = true;
        _audio_eof = false;

        const size_t end_frame = _audio_base_frame + buffered_audio_frames();
        const size_t ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
        if (ahead < apol.eager_frames) {
            size_t got = step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs);
            ok = (got > 0) || probe_metadata(_audio_raw, false) || (ready_state > 0);
        } else {
            ok = probe_metadata(_audio_raw, false) || (ready_state > 0);
        }
    } else if (is_video_mime && !is_audio_mime) {
        wait_video_worker();
        harvest_video_worker();
        _video_raw.insert(_video_raw.end(), data, data + len);
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_eof = false;
        if (_video_frames.empty()) {
            _video_buf_dirty = false;
            ok = decode_video_initial(_video_raw, init_vframes, kEagerAppendVideoMs);
        } else {
            _video_buf_dirty = true;
            ok = probe_metadata(_video_raw, true) || (ready_state > 0);
        }
    } else {
        wait_audio_worker();
        harvest_audio_worker();
        wait_video_worker();
        harvest_video_worker();
        _raw.insert(_raw.end(), data, data + len);
        _audio_pipe.reset();
        _audio_pipe_data = nullptr;
        _audio_pipe_size = 0;
        _audio_buf_dirty = true;
        _audio_eof = false;
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
        _video_eof = false;

        if (_video_frames.empty()) {
            _video_buf_dirty = false;
            ok |= decode_video_initial(_raw, init_vframes, kEagerAppendVideoMs);
        } else {
            _video_buf_dirty = true;
            ok |= probe_metadata(_raw, true);
        }
        const size_t end_frame = _audio_base_frame + buffered_audio_frames();
        const size_t ahead = (end_frame > _audio_cursor_frame) ? (end_frame - _audio_cursor_frame) : 0;
        if (ahead < apol.eager_frames) {
            if (step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs) > 0) ok = true;
        }
        ok = ok || (ready_state > 0);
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

void MediaElementPlayer::evict_old_video_frames(double keep_time) {
    if (_video_frames.size() <= 1u) return;
    size_t best = 0;
    for (size_t i = 0; i < _video_frames.size(); ++i) {
        if (_video_frames[i].pts_sec <= keep_time + 1e-4) best = i;
        else break;
    }
    while (best > 0 && _video_frames.size() > 1u) {
        const size_t sz = _video_frames.front().byte_size;
        _video_window_bytes = (_video_window_bytes >= sz) ? (_video_window_bytes - sz) : 0u;
        _video_frames.pop_front();
        --best;
    }
}

bool MediaElementPlayer::decode_video_initial(const std::vector<uint8_t>& buf,
                                              size_t max_video_frames, int64_t max_video_ms) {
    if (buf.empty()) return false;
    auto pipe = std::make_unique<media::MediaPipeline>();
    if (!pipe->open(buf.data(), buf.size())) return false;

    double d = static_cast<double>(pipe->duration_us()) * 1e-6;
    if (d > duration) duration = d;
    if (pipe->has_audio_decoder()) _audio_has_track = true;

    if (const auto* vs = pipe->video_stream()) {
        if (vs->width > 0) video_width = vs->width;
        if (vs->height > 0) video_height = vs->height;
    }

    bool decoded_any = false;
    const auto prof = active_memory_profile();
    const size_t win_frames = std::max<size_t>(2u, prof.video_window_frames);
    const size_t win_bytes  = std::max<size_t>(2u * 1024u * 1024u, prof.video_window_bytes);
    const size_t cap_frames = std::min(max_video_frames, win_frames);

    if (pipe->has_video_decoder() && cap_frames > 0) {
        pipe->seek_us(0);
        const int64_t t0 = mono_ms();
        size_t decoded_here = 0;
        bool hit_eof = false;
        media::VideoFrame vf;
        bool got_v = false;
        while (_video_frames.size() < win_frames && decoded_here < cap_frames) {
            if (!_video_frames.empty() && _video_window_bytes >= win_bytes) break;
            if (decoded_here >= 1 && max_video_ms > 0 && (mono_ms() - t0) >= max_video_ms) break;
            if (!pipe->step(nullptr, nullptr, &vf, &got_v)) {
                hit_eof = true;
                break;
            }
            if (!got_v || !vf.valid()) continue;

            const size_t fbytes = vf.rgba.size();
            auto img = std::make_shared<Image>();
            img->width = static_cast<int>(vf.width);
            img->height = static_cast<int>(vf.height);
            img->rgba = std::move(vf.rgba);

            DecodedVideo dv;
            dv.pts_sec = (vf.pts_us != media::kNoPts) ? (static_cast<double>(vf.pts_us) * 1e-6)
                                                      : (static_cast<double>(_video_frames.size()) / 30.0);
            dv.w = vf.width;
            dv.h = vf.height;
            dv.byte_size = fbytes;
            dv.image = std::move(img);

            if (video_width == 0) { video_width = dv.w; video_height = dv.h; }
            double end_t = dv.pts_sec + std::max(0.033, static_cast<double>(vf.duration_us) * 1e-6);
            if (end_t > duration) duration = end_t;
            _video_window_bytes += dv.byte_size;
            _video_frames.push_back(std::move(dv));
            ++decoded_here;
            decoded_any = true;
        }
        _video_eof = hit_eof;
        if (!hit_eof) {
            _video_pipe = std::move(pipe);
            _video_pipe_data = buf.data();
            _video_pipe_size = buf.size();
        } else {
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
        }
    }
    return decoded_any || (pipe ? pipe->is_open() : true);
}

void MediaElementPlayer::decode_more_video_if_needed(double target_time, size_t max_new_frames, int64_t max_ms) {
    harvest_video_worker();
    const std::vector<uint8_t>& vbuf = active_video_buf();
    if (vbuf.empty() || max_new_frames == 0) return;

#ifndef BRWSR_KRNL
    if (_video_async) {
        std::lock_guard<std::mutex> lk(_video_async->mu);
        if (_video_async->in_flight) return;
    }
#endif

    evict_old_video_frames(target_time);

    const auto prof = active_memory_profile();
    const size_t win_frames = std::max<size_t>(2u, prof.video_window_frames);
    const size_t win_bytes  = std::max<size_t>(2u * 1024u * 1024u, prof.video_window_bytes);

    if (_video_frames.size() >= win_frames) return;
    if (!_video_frames.empty() && _video_window_bytes >= win_bytes) return;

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

    const size_t want_frames = std::min(max_new_frames, win_frames - _video_frames.size());
    const size_t rem_bytes = (win_bytes > _video_window_bytes) ? (win_bytes - _video_window_bytes) : 0u;
    const double last_pts = _video_frames.empty() ? -1.0 : _video_frames.back().pts_sec;

    AsyncVideoState::StepResult res;
    AsyncVideoState::step_pipeline(*_video_pipe, last_pts, want_frames, rem_bytes,
                                   _video_frames.empty(), max_ms, res);
    if (!res.frames.empty()) {
        if (_video_frames.empty()) {
            _video_frames = std::move(res.frames);
            _video_window_bytes = res.total_bytes;
        } else {
            for (auto& dv : res.frames) {
                if (dv.pts_sec <= _video_frames.back().pts_sec + 1e-4) continue;
                _video_window_bytes += dv.byte_size;
                _video_frames.push_back(std::move(dv));
            }
        }
        if (video_width == 0 && res.video_width > 0) {
            video_width = res.video_width;
            video_height = res.video_height;
        }
        if (res.max_duration > duration) duration = res.max_duration;
    }
    if (res.eof) {
        _video_eof = true;
        _video_pipe.reset();
        _video_pipe_data = nullptr;
        _video_pipe_size = 0;
    }
}

void MediaElementPlayer::kick_video_prefetch_if_needed(double target_time) {
    harvest_video_worker();
    const std::vector<uint8_t>& vbuf = active_video_buf();
    if (vbuf.empty() || !_video_async) return;

    evict_old_video_frames(target_time);

    const auto prof = active_memory_profile();
    const size_t win_frames = std::max<size_t>(2u, prof.video_window_frames);
    const size_t win_bytes  = std::max<size_t>(2u * 1024u * 1024u, prof.video_window_bytes);
    const size_t low_water  = std::max<size_t>(1u, win_frames / 2u);

    if (_video_frames.size() >= win_frames) return;
    if (!_video_frames.empty() && _video_window_bytes >= win_bytes) return;
    if (_video_eof && !_video_buf_dirty) return;

    const size_t ahead = buffered_video_frames_ahead(target_time);
    const bool need_more = _video_frames.empty() ||
                           (ahead < low_water) ||
                           (target_time + 0.25 > _video_frames.back().pts_sec);
    if (!need_more) return;

    uint64_t gen = 0;
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_video_async->mu);
        if (_video_async->in_flight) return;
        gen = _video_async->generation;
    }
#else
    gen = _video_async->generation;
#endif

    // Ensure _video_pipe is open on the current buffer before handing ownership to the worker.
    const bool pipe_fresh = _video_pipe && !_video_buf_dirty &&
                            _video_pipe_data == vbuf.data() && _video_pipe_size == vbuf.size();
    if (!pipe_fresh) {
        auto pipe = std::make_unique<media::MediaPipeline>();
        if (!pipe->open(vbuf.data(), vbuf.size()) || !pipe->has_video_decoder()) {
            _video_pipe.reset();
            _video_pipe_data = nullptr;
            _video_pipe_size = 0;
            _video_eof = true;
            _video_buf_dirty = false;
            return;
        }
        _video_pipe = std::move(pipe);
        _video_pipe_data = vbuf.data();
        _video_pipe_size = vbuf.size();
        _video_buf_dirty = false;
        _video_eof = false;
        double d = static_cast<double>(_video_pipe->duration_us()) * 1e-6;
        if (d > duration) duration = d;
        if (const auto* vs = _video_pipe->video_stream()) {
            if (vs->width > 0 && video_width == 0) video_width = vs->width;
            if (vs->height > 0 && video_height == 0) video_height = vs->height;
        }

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

    const size_t want_frames = win_frames - _video_frames.size();
    const size_t rem_bytes = (win_bytes > _video_window_bytes) ? (win_bytes - _video_window_bytes) : 0u;
    const bool allow_first_over_budget = _video_frames.empty();
    const double last_pts = _video_frames.empty() ? -1.0 : _video_frames.back().pts_sec;
    std::shared_ptr<AsyncVideoState> state = _video_async;

#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(state->mu);
        state->in_flight = true;
        state->pipe = std::move(_video_pipe);
    }
#else
    state->in_flight = true;
    state->pipe = std::move(_video_pipe);
#endif

    global_thread_pool().submit([state, gen, last_pts, want_frames, rem_bytes, allow_first_over_budget]() {
        AsyncVideoState::StepResult res;
        if (state->pipe) {
            AsyncVideoState::step_pipeline(*state->pipe, last_pts, want_frames, rem_bytes,
                                           allow_first_over_budget, kAsyncVideoChunkMs, res);
        } else {
            res.eof = true;
        }
#ifndef BRWSR_KRNL
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->result = std::move(res);
            state->result_gen = gen;
            state->has_result = true;
            state->in_flight = false;
        }
        state->cv.notify_all();
#else
        state->result = std::move(res);
        state->result_gen = gen;
        state->has_result = true;
        state->in_flight = false;
#endif
    });

#ifdef BRWSR_KRNL
    harvest_video_worker();
#endif
}

bool MediaElementPlayer::decode_loaded(Node* target_node) {
    wait_audio_worker();
    wait_video_worker();
    _audio_pcm.clear();
    _audio_base_frame = 0;
    _audio_cursor_frame = 0;
    _audio_decoded_total_frames = 0;
    _audio_decoded_end_us = 0;
    _audio_last_pkt_pts_us = -1;
    _audio_packets_decoded = 0;
    _audio_pipe.reset();
    _audio_pipe_data = nullptr;
    _audio_pipe_size = 0;
    _audio_eof = false;
    _audio_buf_dirty = true;
    _audio_has_track = false;

    current_time = 0.0;
    ended = false;
    _video_frames.clear();
    _video_window_bytes = 0;
    _video_pipe.reset();
    _video_pipe_data = nullptr;
    _video_pipe_size = 0;
    _video_eof = false;
    _video_buf_dirty = false;
    _last_presented_pts = -1.0;
    duration = 0.0;

    const auto prof = active_memory_profile();
    const size_t init_vframes = std::max<size_t>(2u, prof.video_window_frames);
    const auto apol = audio_window_policy(_audio_rate);

    bool ok = false;
    if (!_raw.empty()) {
        ok |= decode_video_initial(_raw, init_vframes, kEagerLoadVideoMs);
    }
    if (!_video_raw.empty()) {
        ok |= decode_video_initial(_video_raw, init_vframes, kEagerLoadVideoMs);
    }
    if (!active_audio_buf().empty()) {
        if (step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs) > 0) ok = true;
        else if (probe_metadata(active_audio_buf(), false)) ok = true;
    }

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
        ended = false;
        reset_audio_stream(0.0);
        reset_video_window();
    }
    paused = false;
    kick_audio_prefetch_if_needed();
    kick_video_prefetch_if_needed(current_time);
    return true;
}

void MediaElementPlayer::pause() {
    paused = true;
}

void MediaElementPlayer::seek(double seconds, Node* target_node) {
    if (!std::isfinite(seconds)) return;
    wait_video_worker();
    current_time = std::clamp(seconds, 0.0, std::max(0.0, duration));
    ended = (duration > 0.0 && current_time >= duration);

    const size_t target_frame = static_cast<size_t>(current_time * static_cast<double>(_audio_rate));
    const size_t buf_end = _audio_base_frame + buffered_audio_frames();
    if (target_frame < _audio_base_frame || target_frame > buf_end) {
        reset_audio_stream(current_time);
        const auto apol = audio_window_policy(_audio_rate);
        step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs);
    } else {
        _audio_cursor_frame = target_frame;
        discard_consumed_audio();
    }

    // If seeking outside the currently cached video window, reset the sliding window to target_time.
    if (!_video_frames.empty() &&
        (current_time + 1e-4 < _video_frames.front().pts_sec ||
         current_time > _video_frames.back().pts_sec + 1.0)) {
        reset_video_window();
    }

    const size_t win_frames = std::max<size_t>(2u, active_memory_profile().video_window_frames);
    decode_more_video_if_needed(current_time, win_frames, kSeekDecodeVideoMs);
    present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
}

bool MediaElementPlayer::present_video_frame(double time_sec, Node* target_node) {
    if (!target_node || _video_frames.empty()) return false;
    evict_old_video_frames(time_sec);
    if (_video_frames.empty()) return false;

    size_t best = 0;
    for (size_t i = 0; i < _video_frames.size(); ++i) {
        if (_video_frames[i].pts_sec <= time_sec + 1e-4) best = i;
        else break;
    }
    const auto& vf = _video_frames[best];
    if (!vf.image || !vf.image->valid()) return false;
    if (target_node->media_image == vf.image && std::fabs(_last_presented_pts - vf.pts_sec) < 1e-6) {
        return false;
    }

    // Zero-copy immutable Image pointer swap: when the old media_image refcount hits 0,
    // ~Image() automatically retires its GL texture handle via retire_gl_texture().
    target_node->media_image = vf.image;
    _last_presented_pts = vf.pts_sec;
    return true;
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

    harvest_audio_worker();
    harvest_video_worker();

    const double step = std::max(0.0, dt_sec) * std::clamp(static_cast<double>(playback_rate), 0.25, 4.0);
    current_time += step;
    _timeupdate_accum += step;

    // Ensure streaming audio buffer stays topped up without blocking the Engine Thread
    if (!active_audio_buf().empty()) {
        const auto apol = audio_window_policy(_audio_rate);
        const size_t buf_end = _audio_base_frame + buffered_audio_frames();
        const size_t ahead = (buf_end > _audio_cursor_frame) ? (buf_end - _audio_cursor_frame) : 0;
        if (ahead < apol.critical_frames && (!_audio_eof || _audio_buf_dirty)) {
            step_audio_sync(apol.critical_frames * 2u, kSyncAudioRescueMs);
        }
        kick_audio_prefetch_if_needed();
    }

    // Push newly elapsed audio slice to PlatformAudio and discard consumed PCM behind playback
    if (!_audio_pcm.empty() && audio_out && audio_out->is_open()) {
        const size_t buffered = buffered_audio_frames();
        const size_t total_end = _audio_base_frame + buffered;
        const size_t target_frame = std::min(total_end,
                                             static_cast<size_t>(current_time * static_cast<double>(_audio_rate)));
        if (target_frame > _audio_cursor_frame) {
            if (_audio_cursor_frame < _audio_base_frame) _audio_cursor_frame = _audio_base_frame;
            if (target_frame > _audio_cursor_frame) {
                const size_t rel_start = _audio_cursor_frame - _audio_base_frame;
                const size_t count = target_frame - _audio_cursor_frame;
                const float gain = muted ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
                const size_t sample_off = rel_start * _audio_ch;
                const size_t sample_cnt = count * _audio_ch;
                _audio_gain_scratch.resize(sample_cnt);
                for (size_t i = 0; i < sample_cnt; ++i) {
                    _audio_gain_scratch[i] = _audio_pcm[sample_off + i] * gain;
                }
                audio_out->queue_f32(_audio_gain_scratch.data(), _audio_gain_scratch.size());
                _audio_cursor_frame = target_frame;
                discard_consumed_audio();
            }
        }
    } else if (!_audio_pcm.empty()) {
        const size_t total_end = _audio_base_frame + buffered_audio_frames();
        const size_t target_frame = std::min(total_end,
                                             static_cast<size_t>(current_time * static_cast<double>(_audio_rate)));
        if (target_frame > _audio_cursor_frame) {
            _audio_cursor_frame = target_frame;
            discard_consumed_audio();
        }
    }

    if (duration > 0.0 && current_time >= duration) {
        if (loop) {
            current_time = std::fmod(current_time, duration);
            reset_audio_stream(current_time);
            const auto apol = audio_window_policy(_audio_rate);
            step_audio_sync(apol.eager_frames, kEagerAudioDecodeMs);
            reset_video_window();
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

    if (!active_video_buf().empty()) {
#ifdef BRWSR_KRNL
        const size_t win_frames = std::max<size_t>(2u, active_memory_profile().video_window_frames);
        decode_more_video_if_needed(current_time, win_frames, kTickDecodeVideoMs);
#else
        evict_old_video_frames(current_time);
        // Fast synchronous fallback only when no frame is buffered yet (initial poster / post-loop wrap)
        // or in deterministic headless mode (audio_out == nullptr) when playback outruns the window.
        if ((_video_frames.empty() ||
             (audio_out == nullptr && current_time > _video_frames.back().pts_sec + 0.5)) &&
            (!_video_eof || _video_buf_dirty)) {
            decode_more_video_if_needed(current_time, 1u, kTickDecodeVideoMs);
        }
        kick_video_prefetch_if_needed(current_time);
#endif
    }
    const bool video_changed = present_video_frame(current_time, target_node);
    sync_node_ui(target_node);
    return video_changed || out_timeupdate || out_ended || (target_node && target_node->has_attr("controls"));
}

size_t MediaElementPlayer::decoded_audio_frames() const {
    return _audio_decoded_total_frames;
}

size_t MediaElementPlayer::buffered_audio_frames() const {
    return _audio_ch ? (_audio_pcm.size() / _audio_ch) : 0;
}

size_t MediaElementPlayer::decoded_video_frames() const {
    return _video_frames.size();
}

} // namespace brwsr
