// HTML5 <audio>/<video> media playback controller built on krnl/lib/media
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/image.h"
#include "html/dom.h"
#include "media/audio_mix.h"
#include "media/audio_output.h"

#include <cstdint>
#include <algorithm>
#include <deque>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace media {
class MediaPipeline;
}

namespace brwsr {

class HttpClient;
struct RequestPolicy;
struct Url;

struct TimeRange {
    double start = 0.0;
    double end = 0.0;
};

// Decodes encoded audio bytes (WAV, FLAC, Opus, AAC, MP4, WebM, Ogg, MP3, ADTS AAC) into interleaved float32 PCM.
bool decode_audio_bytes(const uint8_t* data, size_t len,
                        uint32_t& out_rate, uint32_t& out_channels,
                        std::vector<float>& out_pcm);

// Native MediaSource Extensions (MSE) stream & SourceBuffer registry (per-document, no global state).
class MseRegistry {
public:
    struct SourceBufferEntry {
        uint32_t id = 0;
        std::string mime_type;
        double timestamp_offset = 0.0;
        double append_window_start = 0.0;
        double append_window_end = 1e300;
        std::vector<std::vector<uint8_t>> pending_chunks;
        std::vector<TimeRange> buffered;
        size_t total_appended_bytes = 0;
    };

    struct MediaSourceEntry {
        uint32_t id = 0;
        std::string ready_state = "closed"; // "closed" | "open" | "ended"
        double duration = -1.0;             // < 0 means NaN / unset
        bool has_duration = false;
        bool eos = false;
        Node* attached_node = nullptr;
        std::string blob_url;
        std::vector<SourceBufferEntry> source_buffers;
    };

    MseRegistry() = default;
    ~MseRegistry() = default;

    static bool is_type_supported(std::string_view mime);
    static void merge_range(std::vector<TimeRange>& ranges, double start, double end);
    static std::vector<TimeRange> common_ranges(const std::vector<TimeRange>& a, const std::vector<TimeRange>& b);
    static void erase_range(std::vector<TimeRange>& ranges, double start, double end);

    uint32_t create_media_source();
    void register_blob_url(const std::string& url, uint32_t ms_id);
    void revoke_blob_url(std::string_view url);
    uint32_t lookup_blob_url(std::string_view url) const;

    MediaSourceEntry* find_media_source(uint32_t ms_id);
    const MediaSourceEntry* find_media_source(uint32_t ms_id) const;
    SourceBufferEntry* find_source_buffer(uint32_t ms_id, uint32_t sb_id);
    const SourceBufferEntry* find_source_buffer(uint32_t ms_id, uint32_t sb_id) const;

    uint32_t add_source_buffer(uint32_t ms_id, std::string_view mime);
    bool remove_source_buffer(uint32_t ms_id, uint32_t sb_id);
    bool attach_node(uint32_t ms_id, Node* node);
    void detach_node(const Node* node);
    void clear();

private:
    uint32_t _next_ms_id = 1;
    uint32_t _next_sb_id = 1;
    std::vector<MediaSourceEntry> _sources;
    std::vector<std::pair<std::string, uint32_t>> _blob_urls;
};

class MediaElementPlayer {
public:
    MediaElementPlayer();
    ~MediaElementPlayer();

    bool load_bytes(const uint8_t* data, size_t len, Node* target_node);
    bool origin_clean = true; // of what it has loaded: scripts may read its pictures
    bool append_bytes(const uint8_t* data, size_t len, Node* target_node, std::string_view mime_hint = {});
    bool remove_buffered_range(double start_sec, double end_sec, std::string_view mime_hint = {});
    void set_mse_mode(bool on);
    void set_mse_duration(double dur_sec);
    void mse_end_of_stream();
    bool is_mse_mode() const { return _mse_mode; }
    bool is_mse_eos() const { return _mse_eos; }
    std::vector<TimeRange> buffered_ranges(std::string_view mime_hint = {}) const;
    void clear();

    // Starts a non-blocking incremental HTTP stream for live/unbounded audio (Icecast/Shoutcast MP3/AAC/Ogg).
    // Spawns a background reader (on host) using HttpClient::fetch_stream() that feeds decoded PCM frames
    // continuously into _audio_pcm while keeping raw & PCM buffers strictly bounded (never growing unboundedly!).
    // Also exposes a synchronous chunk-push API `push_live_chunk(const uint8_t* data, size_t len, std::string_view mime)`
    // so both live HTTP streaming and freestanding `krnl` / deterministic unit tests work cleanly!
    bool start_live_stream(const HttpClient& http_template, const Url& url, Node* target_node,
                           std::string_view mime_hint = {}, const RequestPolicy* policy = nullptr);
    void stop_live_stream();
    bool is_live_stream() const;
    bool push_live_chunk(const uint8_t* data, size_t len, std::string_view mime_hint = {});
    size_t live_input_buffered_bytes() const;

    bool play();
    void pause();
    void seek(double seconds, Node* target_node);

    // Keeps the output filled and takes the time from what is heard; without an output or sound the time is that of `dt_sec`
    bool tick(double dt_sec, AudioOutput* audio_out, Node* target_node,
              bool& out_timeupdate, bool& out_ended);

    void sync_node_ui(Node* target_node) const;

    bool   paused = true;
    bool   in_page = false; // when last looked at
    bool   error_sent = false; // for this source
    // What its page knows, see Page::note_media()
    struct Told {
        int      ready = 0;
        bool     metadata = false, data = false, idle = false;
        double   duration = std::numeric_limits<double>::quiet_NaN();
        uint32_t width = 0, height = 0;
        uint64_t frames = 0;
    } told;
    bool   selecting = false;  // the next task chooses what it plays
    bool   asked_to_load = false; // by load(): preload=none does not hold then
    bool   autoplays = true;   // until somebody calls play() or pause()
    bool   seeking = false, seek_waits = false; // it waits for data of that place
    double seek_to = 0.0;      // where it goes, or starts once there is data
    bool   wants_frames = false; // requestVideoFrameCallback()
    bool   watches_cues = false; // a text track is on
    double cues_at = -1.0;       // the place for which they were looked at
    float  default_rate = 1.0f;
    std::vector<TimeRange> played;
    std::shared_ptr<const BlobFile> blob; // what its address stood for when it was set
    void   add_played(double from, double to);
    int    ready_now() const;  // at the present place
    double data_end() const;   // how far it can play without more data; negative: not at all
    bool   mse_mode() const { return _mse_mode; }
    double shown_time() const { return std::max(0.0, _last_presented_pts); }
    bool   play_waiting = false; // play() was called before there was data
    bool   ended = false;
    bool   muted = false;
    bool   loop = false;
    float  volume = 1.0f;
    float  playback_rate = 1.0f;
    double current_time = 0.0;
    double duration = 0.0;
    int    ready_state = 0;   // HTMLMediaElement.HAVE_NOTHING(0)..HAVE_ENOUGH_DATA(4)
    int    network_state = 0; // NETWORK_EMPTY(0)..NETWORK_NO_SOURCE(3)
    uint32_t video_width = 0;
    uint32_t video_height = 0;
    uint64_t video_frames_shown = 0, video_frames_dropped = 0; // of this source; those are dropped whose time has passed
    std::string current_src;
    std::vector<std::string> failed_sources; // <source> addresses that gave nothing to play
    size_t sources_told = 0; // how many of them got their error event
    bool   note_failed_source(); // the current address; false if it is known to have failed

    size_t decoded_audio_frames() const;
    size_t buffered_audio_frames() const;
    size_t decoded_video_frames() const;

private:
    struct AudioPipe;
    struct AsyncAudioState;
    struct AsyncVideoState;
    struct LiveStreamState;
    struct MseRawAudioState;

    bool decode_loaded(Node* target_node);
    bool decode_video_initial(const std::vector<uint8_t>& buf, size_t max_video_frames, int64_t max_video_ms);
    bool probe_metadata(const std::vector<uint8_t>& buf, bool want_video);
    static bool add_buffered(std::vector<TimeRange>& ranges, const std::vector<uint8_t>& buf, size_t known, bool audio, bool video);
    const std::vector<uint8_t>& active_video_buf() const;
    size_t buffered_video_frames_ahead(double time_sec) const;
    void decode_more_video_if_needed(double target_time, size_t max_new_frames, int64_t max_ms);
    void kick_video_prefetch_if_needed(double target_time);
    void harvest_video_worker();
    void wait_video_worker();
    void reset_video_window();
    void evict_old_video_frames(double keep_time);
    bool present_video_frame(double time_sec, Node* target_node);

    // Incremental streaming audio decode helpers (bounded PCM deque + async prefetch)
    const std::vector<uint8_t>& active_audio_buf() const;
    bool refresh_audio_pipe(); // opens it on the present data, if that is more than it knows; false: no sound in there
    struct AudioStepResult;
    size_t take_decoded_audio(const AudioStepResult& res);
    bool feed_voice(AudioOutput* audio_out); // false: nothing there to be heard
    void stop_voice();
    double audio_time() const { return static_cast<double>(_audio_cursor_frame) / static_cast<double>(std::max<uint32_t>(1u, _audio_rate)); }
    size_t step_audio_sync(size_t target_ahead_frames, int64_t max_ms);
    void kick_audio_prefetch_if_needed();
    void harvest_audio_worker();
    void wait_audio_worker();
    void reset_audio_stream(double seek_sec);
    void discard_consumed_audio();
    void harvest_live_stream();
    void append_live_pcm_bounded(const float* samples, size_t sample_count);

    struct DecodedVideo {
        double pts_sec = 0.0;
        uint32_t w = 0, h = 0;
        size_t byte_size = 0;
        std::shared_ptr<Image> image;
    };

    std::vector<uint8_t>      _raw;
    std::vector<uint8_t>      _audio_raw; // separate MSE audio SourceBuffer stream
    std::vector<uint8_t>      _video_raw; // separate MSE video SourceBuffer stream

    // Bounded streaming PCM ring/deque (only keeps ~2-4s ahead of playback, discards behind)
    std::deque<float>         _audio_pcm; // resampled 48kHz stereo interleaved float32
    uint32_t                  _audio_rate = 48000;
    uint32_t                  _audio_ch = 2;
    size_t                    _audio_base_frame = 0;           // global frame index of _audio_pcm[0]
    size_t                    _audio_cursor_frame = 0;         // current playback cursor (global frames)
    size_t                    _audio_decoded_total_frames = 0; // highest decoded frame count
    int64_t                   _audio_decoded_end_us = 0;       // timestamp end of decoded audio
    std::unique_ptr<AudioPipe> _audio_pipe;
    const uint8_t*            _audio_pipe_data = nullptr;
    size_t                    _audio_pipe_size = 0;
    bool                      _audio_eof = false;
    bool                      _audio_buf_dirty = false;
    bool                      _audio_has_track = false;
    std::shared_ptr<AsyncAudioState> _audio_async;
    std::unique_ptr<AudioVoice> _voice;
    size_t                    _audio_pushed_frame = 0; // up to which the voice has it
    double                    _voice_speed = 1.0;
    media::TempoStretch       _stretch;
    std::vector<float>        _voice_scratch;

    // Bounded sliding video frame window governed by active_memory_profile()
    std::deque<DecodedVideo>  _video_frames;
    size_t                    _video_window_bytes = 0;
    double                    _last_presented_pts = -1.0;
    double                    _timeupdate_accum = 0.0;

    std::unique_ptr<media::MediaPipeline> _video_pipe;
    const uint8_t*            _video_pipe_data = nullptr;
    size_t                    _video_pipe_size = 0;
    bool                      _video_eof = false;
    bool                      _video_buf_dirty = false;
    std::shared_ptr<AsyncVideoState> _video_async;

    // Live incremental HTTP audio streaming state (strictly bounded input & PCM buffers)
    std::shared_ptr<LiveStreamState> _live;
    bool                      _live_mode = false;
    bool                      _live_eof = false;
    double                    _live_frame_frac = 0.0;

    // MediaSource Extensions (MSE) buffered ranges & EOS state
    bool                      _mse_mode = false;
    bool                      _mse_eos = false;
    std::vector<TimeRange>    _audio_buffered;
    std::vector<TimeRange>    _video_buffered;
    std::vector<TimeRange>    _muxed_buffered;
    std::unique_ptr<MseRawAudioState> _mse_raw_audio;
};

} // namespace brwsr
