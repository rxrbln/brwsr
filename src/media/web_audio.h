// Real-time-safe Web Audio API DSP graph engine (128-sample render quantum)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "media/audio_output.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

constexpr uint32_t kWebAudioRenderQuantum = 128;
constexpr uint32_t kWebAudioMaxChannels   = 32;

struct WebAudioBuffer {
    uint32_t sample_rate = 48000;
    uint32_t channels = 1;
    uint32_t length = 0;
    std::vector<std::vector<float>> channel_data; // planar: channel_data[ch][frame]

    void allocate(uint32_t ch, uint32_t len, uint32_t sr);
    double duration() const;
    float* channel(uint32_t ch);
    const float* channel(uint32_t ch) const;
    void copy_from_channel(float* dst, size_t dst_len, uint32_t ch, size_t start_in_channel) const;
    void copy_to_channel(const float* src, size_t src_len, uint32_t ch, size_t start_in_channel);
};

// Decodes encoded audio bytes (WAV, MP3, AAC, Opus, FLAC, Ogg, MP4, WebM) into a planar WebAudioBuffer.
bool decode_web_audio_data(const uint8_t* data, size_t len, WebAudioBuffer& out);

enum class AudioParamEventType : uint8_t {
    SetValue = 0,
    LinearRamp,
    ExponentialRamp,
    SetTarget,
};

struct AudioParamEvent {
    AudioParamEventType type = AudioParamEventType::SetValue;
    double time = 0.0;
    float  value = 0.0f;
    double time_constant = 0.0;
};

class WebAudioParam {
public:
    WebAudioParam(float def_val = 0.0f,
                  float min_val = -3.402823466e38f,
                  float max_val =  3.402823466e38f);

    float default_value() const { return _default; }
    float min_value() const { return _min; }
    float max_value() const { return _max; }

    void  set_value(float v);
    float intrinsic_value() const { return _intrinsic; }
    float value_at(double t) const;
    void  evaluate_block(double block_start_time, double inv_sr, float out[kWebAudioRenderQuantum]) const;

    void set_value_at_time(float v, double start_time);
    void linear_ramp_to_value_at_time(float v, double end_time, double now_time);
    void exponential_ramp_to_value_at_time(float v, double end_time, double now_time);
    void set_target_at_time(float target, double start_time, double time_constant);
    void cancel_scheduled_values(double cancel_time);

    bool has_automation() const { return !_events.empty(); }

private:
    float clamp_val(float v) const;
    void  insert_event(const AudioParamEvent& ev);

    float _default = 0.0f;
    float _min = -3.402823466e38f;
    float _max =  3.402823466e38f;
    float _intrinsic = 0.0f;
    std::vector<AudioParamEvent> _events;
};

enum class AudioNodeType : uint8_t {
    Destination = 0,
    Gain,
    Oscillator,
    BufferSource,
    BiquadFilter,
    StereoPanner,
    Delay,
    Analyser,
    DynamicsCompressor,
    ChannelSplitter,
    ChannelMerger,
};

enum class OscWaveform : uint8_t {
    Sine = 0,
    Square,
    Sawtooth,
    Triangle,
};

enum class BiquadType : uint8_t {
    Lowpass = 0,
    Highpass,
    Bandpass,
    Lowshelf,
    Highshelf,
    Peaking,
    Notch,
    Allpass,
};

enum class AudioParamId : uint8_t {
    Gain = 0,
    Frequency,
    Detune,
    Q,
    PlaybackRate,
    Pan,
    DelayTime,
    Threshold,
    Knee,
    Ratio,
    Attack,
    Release,
};

enum class AudioContextState : uint8_t {
    Suspended = 0,
    Running,
    Closed,
};

class WebAudioContext {
public:
    std::unique_ptr<AudioVoice> voice; // of the output, once it sounds

    // Live AudioContext when offline_length == 0; OfflineAudioContext when offline_length > 0.
    WebAudioContext(uint32_t sample_rate = 48000, uint32_t channels = 2, uint32_t offline_length = 0);
    ~WebAudioContext();

    WebAudioContext(const WebAudioContext&) = delete;
    WebAudioContext& operator=(const WebAudioContext&) = delete;

    bool     is_offline() const { return _offline_length > 0; }
    uint32_t sample_rate() const { return _sample_rate; }
    uint32_t output_channels() const { return _output_channels; }
    uint32_t offline_length() const { return _offline_length; }
    uint64_t current_frame() const { return _current_frame; }
    double   current_time() const { return static_cast<double>(_current_frame) / static_cast<double>(_sample_rate); }
    AudioContextState state() const { return _state; }
    uint32_t destination_id() const { return _destination_id; }

    void resume();
    void suspend();
    void close();

    // Node creation (returns node_id >= 1)
    uint32_t create_gain();
    uint32_t create_oscillator();
    uint32_t create_buffer_source();
    uint32_t create_biquad_filter();
    uint32_t create_stereo_panner();
    uint32_t create_delay(double max_delay_time = 1.0);
    uint32_t create_analyser();
    uint32_t create_dynamics_compressor();
    uint32_t create_channel_splitter(uint32_t number_of_outputs = 6);
    uint32_t create_channel_merger(uint32_t number_of_inputs = 6);

    // Graph wiring
    bool connect(uint32_t src_id, uint32_t dst_id, uint32_t src_output = 0, uint32_t dst_input = 0);
    bool connect_param(uint32_t src_id, uint32_t dst_id, AudioParamId param_id, uint32_t src_output = 0);
    void disconnect(uint32_t src_id);
    void disconnect_target(uint32_t src_id, uint32_t dst_id);

    // AudioParam lookup
    WebAudioParam* get_param(uint32_t node_id, AudioParamId param_id);
    const WebAudioParam* get_param(uint32_t node_id, AudioParamId param_id) const;

    // Node configuration
    void set_osc_type(uint32_t node_id, OscWaveform type);
    void set_biquad_type(uint32_t node_id, BiquadType type);
    void get_biquad_frequency_response(uint32_t node_id, const float* freqs,
                                       float* mag_out, float* phase_out, size_t count) const;

    void set_buffer_source_buffer(uint32_t node_id, std::shared_ptr<WebAudioBuffer> buf);
    void set_buffer_source_loop(uint32_t node_id, bool loop, double loop_start, double loop_end);

    void start_source(uint32_t node_id, double when = 0.0, double offset = 0.0, double duration = -1.0);
    void stop_source(uint32_t node_id, double when = 0.0);

    // AnalyserNode API
    bool     set_analyser_fft_size(uint32_t node_id, uint32_t fft_size);
    uint32_t get_analyser_fft_size(uint32_t node_id) const;
    void     set_analyser_decibels(uint32_t node_id, double min_db, double max_db);
    void     set_analyser_smoothing(uint32_t node_id, double smoothing);
    void     get_float_time_domain_data(uint32_t node_id, float* dst, size_t len) const;
    void     get_byte_time_domain_data(uint32_t node_id, uint8_t* dst, size_t len) const;
    void     get_float_frequency_data(uint32_t node_id, float* dst, size_t len);
    void     get_byte_frequency_data(uint32_t node_id, uint8_t* dst, size_t len);

    // DynamicsCompressorNode reduction readout (dB <= 0)
    float    get_compressor_reduction(uint32_t node_id) const;

    // Rendering:
    // Renders 1 quantum (128 frames) into interleaved float32 output (`out_interleaved`, size = 128 * output_channels).
    bool render_quantum(float* out_interleaved);

    // Steps a live AudioContext forward by `dt_sec`, appending interleaved float32 PCM to `out_interleaved`.
    // Returns number of frames rendered.
    size_t render_live_step(double dt_sec, std::vector<float>& out_interleaved);

    // Deterministically renders an OfflineAudioContext into a planar WebAudioBuffer of exact `offline_length`.
    bool render_offline(WebAudioBuffer& out_buffer);

    // Drain node IDs whose OscillatorNode / AudioBufferSourceNode finished playback since last drain.
    void drain_ended_nodes(std::vector<uint32_t>& out_ids);

    // Returns true if live context is running and has at least one active (started, not ended) source node.
    bool has_active_sources() const;

    // In-place iterative radix-2 Cooley-Tukey FFT (n must be power of two).
    static void fft_radix2(float* re, float* im, size_t n);

private:
    struct NodeState;
    NodeState* find_node(uint32_t id);
    const NodeState* find_node(uint32_t id) const;
    uint32_t alloc_node(AudioNodeType type, uint32_t num_inputs, uint32_t num_outputs);

    static constexpr uint32_t kMaxGraphDepth = 256;

    void pull_node(NodeState& node, uint64_t quantum_id, double block_t0, uint32_t depth = 0);
    void gather_input(const NodeState& node, uint32_t input_port, uint64_t quantum_id, double block_t0,
                      uint32_t target_channels, bool discrete_input, std::vector<float>& dst,
                      uint32_t& out_channels, bool& out_silent, uint32_t depth);
    void eval_param_with_mod(const NodeState& node, AudioParamId pid, const WebAudioParam& param,
                             uint64_t quantum_id, double block_t0, float out[kWebAudioRenderQuantum],
                             uint32_t depth);
    void process_node(NodeState& node, uint64_t quantum_id, double block_t0, uint32_t depth);

    uint32_t _sample_rate = 48000;
    uint32_t _output_channels = 2;
    uint32_t _offline_length = 0;
    uint64_t _current_frame = 0;
    uint64_t _quantum_counter = 0;
    double   _live_sample_accum = 0.0;
    AudioContextState _state = AudioContextState::Running;
    uint32_t _destination_id = 0;
    uint32_t _next_node_id = 1;

    struct Conn {
        uint32_t src_id = 0;
        uint32_t src_output = 0;
        uint32_t dst_id = 0;
        uint32_t dst_input = 0;
    };
    struct ParamConn {
        uint32_t src_id = 0;
        uint32_t src_output = 0;
        uint32_t dst_id = 0;
        AudioParamId param_id = AudioParamId::Gain;
    };

    std::vector<std::unique_ptr<NodeState>> _nodes;
    std::vector<Conn> _conns;
    std::vector<ParamConn> _param_conns;
    std::vector<uint32_t> _ended_queue;
};

} // namespace brwsr
