// HTML5 <audio>/<video> media playback controller built on krnl/lib/media
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/image.h"
#include "html/dom.h"
#include "platform/platform.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace media {
class MediaPipeline;
}

namespace brwsr {

class MediaElementPlayer {
public:
    MediaElementPlayer();
    ~MediaElementPlayer();

    bool load_bytes(const uint8_t* data, size_t len, Node* target_node);
    bool append_bytes(const uint8_t* data, size_t len, Node* target_node, std::string_view mime_hint = {});
    void clear();

    bool play();
    void pause();
    void seek(double seconds, Node* target_node);

    // Advances playback clock, feeds PlatformAudio, and updates target_node->media_image / media_ui.
    bool tick(double dt_sec, PlatformAudio* audio_out, Node* target_node,
              bool& out_timeupdate, bool& out_ended);

    void sync_node_ui(Node* target_node) const;

    bool   paused = true;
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
    std::string current_src;

    size_t decoded_audio_frames() const;
    size_t decoded_video_frames() const;

private:
    bool decode_loaded(Node* target_node);
    bool decode_track_buffer(const std::vector<uint8_t>& buf, bool want_audio, bool want_video,
                             size_t max_video_frames, int64_t max_video_ms, bool keep_video_pipe);
    bool probe_metadata(const std::vector<uint8_t>& buf, bool want_video);
    void decode_more_video_if_needed(double target_time, size_t max_new_frames, int64_t max_ms);
    void decode_pending_audio_if_needed();
    void present_video_frame(double time_sec, Node* target_node);

    struct DecodedVideo {
        double pts_sec = 0.0;
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> rgba;
    };

    std::vector<uint8_t>      _raw;
    std::vector<uint8_t>      _audio_raw; // separate MSE audio SourceBuffer stream
    std::vector<uint8_t>      _video_raw; // separate MSE video SourceBuffer stream
    std::vector<float>        _audio_pcm; // resampled 48kHz stereo interleaved float32
    uint32_t                  _audio_rate = 48000;
    uint32_t                  _audio_ch = 2;
    size_t                    _audio_cursor_frame = 0;
    std::vector<DecodedVideo> _video_frames;
    int                       _last_video_idx = -1;
    double                    _timeupdate_accum = 0.0;

    std::unique_ptr<media::MediaPipeline> _video_pipe;
    const uint8_t*            _video_pipe_data = nullptr;
    size_t                    _video_pipe_size = 0;
    bool                      _video_eof = false;
    bool                      _video_buf_dirty = false;
    bool                      _audio_dirty = false;
};

} // namespace brwsr
