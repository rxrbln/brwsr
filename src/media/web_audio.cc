// Real-time-safe Web Audio API DSP graph engine (128-sample render quantum)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/web_audio.h"
#include "media/player.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace brwsr {

namespace {

constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kHalfPi = 1.57079632679489661923;
constexpr size_t kAnalyserRingSize = 32768u; // power of two >= max fftSize (32768)

inline bool is_power_of_two(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

inline double compute_biquad_coeffs(BiquadType type, double sr, double freq_hz, double detune_cents,
                                    double q_val, double gain_db,
                                    double& b0, double& b1, double& b2, double& a1, double& a2) {
    const double nyquist = sr * 0.5;
    double f0 = freq_hz;
    if (detune_cents != 0.0) {
        f0 *= std::pow(2.0, detune_cents / 1200.0);
    }
    f0 = std::clamp(f0, 1.0e-3, std::max(1.0e-3, nyquist - 1.0e-3));
    const double w0 = kTwoPi * f0 / sr;
    const double cw = std::cos(w0);
    const double sw = std::sin(w0);
    const double q = std::max(1.0e-4, q_val);
    const double alpha = sw / (2.0 * q);
    const double A = std::pow(10.0, gain_db / 40.0);

    double nb0 = 1.0, nb1 = 0.0, nb2 = 0.0;
    double na0 = 1.0, na1 = 0.0, na2 = 0.0;

    switch (type) {
    case BiquadType::Lowpass:
        nb0 = (1.0 - cw) * 0.5;
        nb1 = 1.0 - cw;
        nb2 = (1.0 - cw) * 0.5;
        na0 = 1.0 + alpha;
        na1 = -2.0 * cw;
        na2 = 1.0 - alpha;
        break;
    case BiquadType::Highpass:
        nb0 = (1.0 + cw) * 0.5;
        nb1 = -(1.0 + cw);
        nb2 = (1.0 + cw) * 0.5;
        na0 = 1.0 + alpha;
        na1 = -2.0 * cw;
        na2 = 1.0 - alpha;
        break;
    case BiquadType::Bandpass:
        nb0 = alpha;
        nb1 = 0.0;
        nb2 = -alpha;
        na0 = 1.0 + alpha;
        na1 = -2.0 * cw;
        na2 = 1.0 - alpha;
        break;
    case BiquadType::Notch:
        nb0 = 1.0;
        nb1 = -2.0 * cw;
        nb2 = 1.0;
        na0 = 1.0 + alpha;
        na1 = -2.0 * cw;
        na2 = 1.0 - alpha;
        break;
    case BiquadType::Allpass:
        nb0 = 1.0 - alpha;
        nb1 = -2.0 * cw;
        nb2 = 1.0 + alpha;
        na0 = 1.0 + alpha;
        na1 = -2.0 * cw;
        na2 = 1.0 - alpha;
        break;
    case BiquadType::Peaking:
        nb0 = 1.0 + alpha * A;
        nb1 = -2.0 * cw;
        nb2 = 1.0 - alpha * A;
        na0 = 1.0 + alpha / A;
        na1 = -2.0 * cw;
        na2 = 1.0 - alpha / A;
        break;
    case BiquadType::Lowshelf: {
        const double two_sqrtA_alpha = sw * std::sqrt(2.0 * A);
        nb0 = A * ((A + 1.0) - (A - 1.0) * cw + two_sqrtA_alpha);
        nb1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cw);
        nb2 = A * ((A + 1.0) - (A - 1.0) * cw - two_sqrtA_alpha);
        na0 = (A + 1.0) + (A - 1.0) * cw + two_sqrtA_alpha;
        na1 = -2.0 * ((A - 1.0) + (A + 1.0) * cw);
        na2 = (A + 1.0) + (A - 1.0) * cw - two_sqrtA_alpha;
        break;
    }
    case BiquadType::Highshelf: {
        const double two_sqrtA_alpha = sw * std::sqrt(2.0 * A);
        nb0 = A * ((A + 1.0) + (A - 1.0) * cw + two_sqrtA_alpha);
        nb1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cw);
        nb2 = A * ((A + 1.0) + (A - 1.0) * cw - two_sqrtA_alpha);
        na0 = (A + 1.0) - (A - 1.0) * cw + two_sqrtA_alpha;
        na1 = 2.0 * ((A - 1.0) - (A + 1.0) * cw);
        na2 = (A + 1.0) - (A - 1.0) * cw - two_sqrtA_alpha;
        break;
    }
    }

    const double inv_a0 = (std::fabs(na0) > 1.0e-30) ? (1.0 / na0) : 1.0;
    b0 = nb0 * inv_a0;
    b1 = nb1 * inv_a0;
    b2 = nb2 * inv_a0;
    a1 = na1 * inv_a0;
    a2 = na2 * inv_a0;
    return inv_a0;
}

} // namespace

// ============================================================================
// WebAudioBuffer
// ============================================================================

void WebAudioBuffer::allocate(uint32_t ch, uint32_t len, uint32_t sr) {
    channels = std::clamp<uint32_t>(ch, 1u, kWebAudioMaxChannels);
    sample_rate = std::clamp<uint32_t>(sr ? sr : 48000u, 3000u, 768000u);
    constexpr uint32_t kMaxFrames = 1u << 25; // ~33M frames (~11 min @ 48kHz)
    length = std::min<uint32_t>(len, kMaxFrames);
    channel_data.assign(channels, std::vector<float>(length, 0.0f));
}

double WebAudioBuffer::duration() const {
    return sample_rate ? (static_cast<double>(length) / static_cast<double>(sample_rate)) : 0.0;
}

float* WebAudioBuffer::channel(uint32_t ch) {
    return (ch < channel_data.size()) ? channel_data[ch].data() : nullptr;
}

const float* WebAudioBuffer::channel(uint32_t ch) const {
    return (ch < channel_data.size()) ? channel_data[ch].data() : nullptr;
}

void WebAudioBuffer::copy_from_channel(float* dst, size_t dst_len, uint32_t ch, size_t start_in_channel) const {
    if (!dst || dst_len == 0 || ch >= channel_data.size()) return;
    const auto& src = channel_data[ch];
    if (start_in_channel >= src.size()) {
        std::memset(dst, 0, dst_len * sizeof(float));
        return;
    }
    const size_t avail = src.size() - start_in_channel;
    const size_t n = std::min(dst_len, avail);
    std::memcpy(dst, src.data() + start_in_channel, n * sizeof(float));
    if (n < dst_len) {
        std::memset(dst + n, 0, (dst_len - n) * sizeof(float));
    }
}

void WebAudioBuffer::copy_to_channel(const float* src, size_t src_len, uint32_t ch, size_t start_in_channel) {
    if (!src || src_len == 0 || ch >= channel_data.size()) return;
    auto& dst = channel_data[ch];
    if (start_in_channel >= dst.size()) return;
    const size_t n = std::min(src_len, dst.size() - start_in_channel);
    std::memcpy(dst.data() + start_in_channel, src, n * sizeof(float));
}

bool decode_web_audio_data(const uint8_t* data, size_t len, WebAudioBuffer& out) {
    if (!data || len == 0) return false;
    uint32_t rate = 0;
    uint32_t ch = 0;
    std::vector<float> pcm;
    if (!decode_audio_bytes(data, len, rate, ch, pcm) || pcm.empty() || rate == 0 || ch == 0) {
        return false;
    }
    const size_t raw_frames = pcm.size() / ch;
    if (raw_frames == 0) return false;
    const uint32_t frames = static_cast<uint32_t>(std::min<size_t>(raw_frames, std::numeric_limits<uint32_t>::max()));
    out.allocate(ch, frames, rate);
    const uint32_t copy_ch = std::min(out.channels, ch);
    const uint32_t copy_frames = std::min(out.length, frames);
    for (uint32_t c = 0; c < copy_ch; ++c) {
        float* dst = out.channel(c);
        if (!dst) continue;
        for (uint32_t i = 0; i < copy_frames; ++i) {
            dst[i] = pcm[static_cast<size_t>(i) * ch + c];
        }
    }
    return true;
}

// ============================================================================
// WebAudioParam
// ============================================================================

WebAudioParam::WebAudioParam(float def_val, float min_val, float max_val)
    : _default(def_val), _min(min_val), _max(max_val), _intrinsic(def_val) {}

float WebAudioParam::clamp_val(float v) const {
    if (!std::isfinite(v)) return _default;
    return std::clamp(v, _min, _max);
}

void WebAudioParam::set_value(float v) {
    if (!std::isfinite(v)) return;
    _intrinsic = clamp_val(v);
}

void WebAudioParam::insert_event(const AudioParamEvent& ev) {
    auto it = _events.begin();
    while (it != _events.end() && it->time <= ev.time) {
        ++it;
    }
    _events.insert(it, ev);
}

void WebAudioParam::set_value_at_time(float v, double start_time) {
    if (!std::isfinite(v) || !std::isfinite(start_time)) return;
    AudioParamEvent ev;
    ev.type = AudioParamEventType::SetValue;
    ev.time = std::max(0.0, start_time);
    ev.value = clamp_val(v);
    insert_event(ev);
}

void WebAudioParam::linear_ramp_to_value_at_time(float v, double end_time, double now_time) {
    if (!std::isfinite(v) || !std::isfinite(end_time)) return;
    const double t_end = std::max(0.0, end_time);
    if (_events.empty()) {
        const double t0 = std::max(0.0, std::min(now_time, t_end));
        set_value_at_time(_intrinsic, t0);
    }
    AudioParamEvent ev;
    ev.type = AudioParamEventType::LinearRamp;
    ev.time = t_end;
    ev.value = clamp_val(v);
    insert_event(ev);
}

void WebAudioParam::exponential_ramp_to_value_at_time(float v, double end_time, double now_time) {
    if (!std::isfinite(v) || !std::isfinite(end_time) || v == 0.0f) return;
    const double t_end = std::max(0.0, end_time);
    if (_events.empty()) {
        const double t0 = std::max(0.0, std::min(now_time, t_end));
        set_value_at_time(_intrinsic, t0);
    }
    AudioParamEvent ev;
    ev.type = AudioParamEventType::ExponentialRamp;
    ev.time = t_end;
    ev.value = clamp_val(v);
    insert_event(ev);
}

void WebAudioParam::set_target_at_time(float target, double start_time, double time_constant) {
    if (!std::isfinite(target) || !std::isfinite(start_time) || !std::isfinite(time_constant)) return;
    AudioParamEvent ev;
    ev.type = AudioParamEventType::SetTarget;
    ev.time = std::max(0.0, start_time);
    ev.value = clamp_val(target);
    ev.time_constant = std::max(0.0, time_constant);
    insert_event(ev);
}

void WebAudioParam::cancel_scheduled_values(double cancel_time) {
    if (!std::isfinite(cancel_time)) return;
    const double ct = std::max(0.0, cancel_time);
    _events.erase(
        std::remove_if(_events.begin(), _events.end(),
                       [ct](const AudioParamEvent& ev) { return ev.time >= ct; }),
        _events.end());
}

float WebAudioParam::value_at(double t) const {
    if (_events.empty()) return _intrinsic;
    double cur_t = 0.0;
    double cur_v = static_cast<double>(_intrinsic);
    bool in_target = false;
    double target_v = cur_v;
    double target_t0 = 0.0;
    double target_v0 = cur_v;
    double target_tau = 0.0;

    auto eval_cur = [&](double x) -> double {
        if (!in_target) return cur_v;
        if (target_tau <= 1.0e-12 || x <= target_t0) {
            return (x >= target_t0 && target_tau <= 1.0e-12) ? target_v : target_v0;
        }
        return target_v + (target_v0 - target_v) * std::exp(-(x - target_t0) / target_tau);
    };

    for (size_t i = 0; i < _events.size(); ++i) {
        const AudioParamEvent& ev = _events[i];
        switch (ev.type) {
        case AudioParamEventType::SetValue:
            if (t < ev.time) return clamp_val(static_cast<float>(eval_cur(t)));
            cur_t = ev.time;
            cur_v = static_cast<double>(ev.value);
            in_target = false;
            break;

        case AudioParamEventType::SetTarget:
            if (t < ev.time) return clamp_val(static_cast<float>(eval_cur(t)));
            target_v0 = eval_cur(ev.time);
            cur_t = ev.time;
            cur_v = target_v0;
            in_target = true;
            target_v = static_cast<double>(ev.value);
            target_t0 = ev.time;
            target_tau = ev.time_constant;
            break;

        case AudioParamEventType::LinearRamp:
            if (t < ev.time) {
                if (t <= cur_t || ev.time <= cur_t) return clamp_val(static_cast<float>(cur_v));
                const double frac = (t - cur_t) / (ev.time - cur_t);
                return clamp_val(static_cast<float>(cur_v + (static_cast<double>(ev.value) - cur_v) * frac));
            }
            cur_t = ev.time;
            cur_v = static_cast<double>(ev.value);
            in_target = false;
            break;

        case AudioParamEventType::ExponentialRamp:
            if (t < ev.time) {
                if (t <= cur_t || ev.time <= cur_t) return clamp_val(static_cast<float>(cur_v));
                const double frac = (t - cur_t) / (ev.time - cur_t);
                const double v1 = static_cast<double>(ev.value);
                if ((cur_v > 0.0 && v1 > 0.0) || (cur_v < 0.0 && v1 < 0.0)) {
                    return clamp_val(static_cast<float>(cur_v * std::pow(v1 / cur_v, frac)));
                }
                return clamp_val(static_cast<float>(cur_v + (v1 - cur_v) * frac));
            }
            cur_t = ev.time;
            cur_v = static_cast<double>(ev.value);
            in_target = false;
            break;
        }
    }
    return clamp_val(static_cast<float>(eval_cur(t)));
}

void WebAudioParam::evaluate_block(double block_start_time, double inv_sr,
                                   float out[kWebAudioRenderQuantum]) const {
    if (_events.empty()) {
        for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) out[i] = _intrinsic;
        return;
    }
    for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
        out[i] = value_at(block_start_time + static_cast<double>(i) * inv_sr);
    }
}

// ============================================================================
// WebAudioContext::NodeState
// ============================================================================

struct WebAudioContext::NodeState {
    uint32_t      id = 0;
    AudioNodeType type = AudioNodeType::Gain;
    uint32_t      num_inputs = 1;
    uint32_t      num_outputs = 1;

    // Graph traversal state per quantum
    uint64_t rendered_quantum = 0;
    bool     visiting = false;

    // Per-output-port planar blocks: port_out[p] has size port_channels[p] * 128
    std::vector<std::vector<float>> port_out;
    std::vector<uint32_t>           port_channels;
    std::vector<bool>               port_silent;

    // Reusable input mixing scratch buffer (avoids per-quantum allocations)
    std::vector<float>              in_scratch;

    // GainNode
    WebAudioParam gain{1.0f};

    // OscillatorNode
    OscWaveform   osc_type = OscWaveform::Sine;
    WebAudioParam frequency{440.0f};
    WebAudioParam detune{0.0f};
    double        osc_phase = 0.0;

    // Shared source lifecycle (OscillatorNode / AudioBufferSourceNode)
    bool   source_started = false;
    bool   source_ended = false;
    double source_start_time = 0.0;
    double source_stop_time = std::numeric_limits<double>::infinity();

    // AudioBufferSourceNode
    std::shared_ptr<WebAudioBuffer> buffer;
    WebAudioParam playback_rate{1.0f};
    bool   buf_loop = false;
    double buf_loop_start = 0.0;
    double buf_loop_end = 0.0;
    double buf_play_pos = 0.0;
    bool   buf_pos_initialized = false;
    double buf_offset_sec = 0.0;

    // BiquadFilterNode
    BiquadType    biquad_type = BiquadType::Lowpass;
    WebAudioParam biquad_q{1.0f};
    WebAudioParam biquad_gain{0.0f};
    std::vector<double> biquad_z1;
    std::vector<double> biquad_z2;

    // StereoPannerNode
    WebAudioParam pan{0.0f, -1.0f, 1.0f};

    // DelayNode
    double        max_delay_time = 1.0;
    WebAudioParam delay_time{0.0f, 0.0f, 1.0f};
    std::vector<std::vector<float>> delay_ring; // [ch][ring_len]
    size_t        delay_write_pos = 0;

    // AnalyserNode
    uint32_t fft_size = 2048;
    double   min_decibels = -100.0;
    double   max_decibels = -30.0;
    double   smoothing = 0.8;
    std::vector<float> analyser_ring; // size kAnalyserRingSize
    size_t   analyser_write = 0;
    std::vector<float> analyser_prev_mag;
    bool     analyser_has_prev = false;

    // DynamicsCompressorNode
    WebAudioParam comp_threshold{-24.0f, -100.0f, 0.0f};
    WebAudioParam comp_knee{30.0f, 0.0f, 40.0f};
    WebAudioParam comp_ratio{12.0f, 1.0f, 20.0f};
    WebAudioParam comp_attack{0.003f, 0.0f, 1.0f};
    WebAudioParam comp_release{0.25f, 0.0f, 1.0f};
    double        comp_env_db = 0.0;
    float         comp_reduction = 0.0f;

    void ensure_port(uint32_t p, uint32_t ch) {
        if (p >= port_out.size()) return;
        ch = std::clamp<uint32_t>(ch, 1u, kWebAudioMaxChannels);
        const size_t need = static_cast<size_t>(ch) * kWebAudioRenderQuantum;
        if (port_out[p].size() != need) port_out[p].assign(need, 0.0f);
        port_channels[p] = ch;
    }

    void zero_port(uint32_t p, uint32_t ch) {
        ensure_port(p, ch);
        if (p < port_out.size()) {
            std::memset(port_out[p].data(), 0, port_out[p].size() * sizeof(float));
            port_silent[p] = true;
        }
    }
};

// ============================================================================
// WebAudioContext
// ============================================================================

WebAudioContext::WebAudioContext(uint32_t sample_rate, uint32_t channels, uint32_t offline_length)
    : _sample_rate(std::clamp<uint32_t>(sample_rate ? sample_rate : 48000u, 3000u, 768000u)),
      _output_channels(std::clamp<uint32_t>(channels ? channels : 2u, 1u, kWebAudioMaxChannels)),
      _offline_length(offline_length),
      _state(offline_length > 0 ? AudioContextState::Suspended : AudioContextState::Running) {
    _destination_id = alloc_node(AudioNodeType::Destination, 1, 1);
    if (NodeState* dst = find_node(_destination_id)) {
        dst->zero_port(0, _output_channels);
    }
}

WebAudioContext::~WebAudioContext() = default;

void WebAudioContext::resume() {
    if (_state != AudioContextState::Closed) _state = AudioContextState::Running;
}

void WebAudioContext::suspend() {
    if (_state != AudioContextState::Closed) _state = AudioContextState::Suspended;
}

void WebAudioContext::close() {
    _state = AudioContextState::Closed;
}

WebAudioContext::NodeState* WebAudioContext::find_node(uint32_t id) {
    if (id == 0 || id > _nodes.size()) return nullptr;
    NodeState* n = _nodes[id - 1].get();
    return (n && n->id == id) ? n : nullptr;
}

const WebAudioContext::NodeState* WebAudioContext::find_node(uint32_t id) const {
    if (id == 0 || id > _nodes.size()) return nullptr;
    const NodeState* n = _nodes[id - 1].get();
    return (n && n->id == id) ? n : nullptr;
}

uint32_t WebAudioContext::alloc_node(AudioNodeType type, uint32_t num_inputs, uint32_t num_outputs) {
    auto n = std::make_unique<NodeState>();
    n->id = _next_node_id++;
    n->type = type;
    n->num_inputs = num_inputs;
    n->num_outputs = num_outputs;
    n->port_out.resize(num_outputs);
    n->port_channels.assign(num_outputs, 2u);
    n->port_silent.assign(num_outputs, true);
    for (uint32_t p = 0; p < num_outputs; ++p) {
        n->zero_port(p, (type == AudioNodeType::ChannelSplitter) ? 1u : 2u);
    }
    const uint32_t id = n->id;
    _nodes.push_back(std::move(n));
    return id;
}

uint32_t WebAudioContext::create_gain() {
    return alloc_node(AudioNodeType::Gain, 1, 1);
}

uint32_t WebAudioContext::create_oscillator() {
    const uint32_t id = alloc_node(AudioNodeType::Oscillator, 0, 1);
    if (NodeState* n = find_node(id)) {
        const float nyq = static_cast<float>(_sample_rate) * 0.5f;
        n->frequency = WebAudioParam(440.0f, -nyq, nyq);
        n->detune = WebAudioParam(0.0f, -153600.0f, 153600.0f);
        n->zero_port(0, 1u);
    }
    return id;
}

uint32_t WebAudioContext::create_buffer_source() {
    const uint32_t id = alloc_node(AudioNodeType::BufferSource, 0, 1);
    if (NodeState* n = find_node(id)) {
        n->playback_rate = WebAudioParam(1.0f, -1024.0f, 1024.0f);
        n->detune = WebAudioParam(0.0f, -153600.0f, 153600.0f);
    }
    return id;
}

uint32_t WebAudioContext::create_biquad_filter() {
    const uint32_t id = alloc_node(AudioNodeType::BiquadFilter, 1, 1);
    if (NodeState* n = find_node(id)) {
        const float nyq = static_cast<float>(_sample_rate) * 0.5f;
        n->frequency = WebAudioParam(350.0f, 0.0f, nyq);
        n->detune = WebAudioParam(0.0f, -153600.0f, 153600.0f);
        n->biquad_q = WebAudioParam(1.0f, -1000.0f, 1000.0f);
        n->biquad_gain = WebAudioParam(0.0f, -40.0f, 40.0f);
    }
    return id;
}

uint32_t WebAudioContext::create_stereo_panner() {
    return alloc_node(AudioNodeType::StereoPanner, 1, 1);
}

uint32_t WebAudioContext::create_delay(double max_delay_time) {
    const double mdt = std::clamp(std::isfinite(max_delay_time) ? max_delay_time : 1.0, 1.0e-4, 180.0);
    const uint32_t id = alloc_node(AudioNodeType::Delay, 1, 1);
    if (NodeState* n = find_node(id)) {
        n->max_delay_time = mdt;
        n->delay_time = WebAudioParam(0.0f, 0.0f, static_cast<float>(mdt));
        const size_t ring_len = static_cast<size_t>(std::ceil(mdt * static_cast<double>(_sample_rate))) +
                                kWebAudioRenderQuantum + 8u;
        n->delay_ring.assign(2u, std::vector<float>(ring_len, 0.0f));
    }
    return id;
}

uint32_t WebAudioContext::create_analyser() {
    const uint32_t id = alloc_node(AudioNodeType::Analyser, 1, 1);
    if (NodeState* n = find_node(id)) {
        n->analyser_ring.assign(kAnalyserRingSize, 0.0f);
    }
    return id;
}

uint32_t WebAudioContext::create_dynamics_compressor() {
    return alloc_node(AudioNodeType::DynamicsCompressor, 1, 1);
}

uint32_t WebAudioContext::create_channel_splitter(uint32_t number_of_outputs) {
    const uint32_t outs = std::clamp<uint32_t>(number_of_outputs ? number_of_outputs : 6u, 1u, kWebAudioMaxChannels);
    return alloc_node(AudioNodeType::ChannelSplitter, 1, outs);
}

uint32_t WebAudioContext::create_channel_merger(uint32_t number_of_inputs) {
    const uint32_t ins = std::clamp<uint32_t>(number_of_inputs ? number_of_inputs : 6u, 1u, kWebAudioMaxChannels);
    const uint32_t id = alloc_node(AudioNodeType::ChannelMerger, ins, 1);
    if (NodeState* n = find_node(id)) {
        n->zero_port(0, ins);
    }
    return id;
}

bool WebAudioContext::connect(uint32_t src_id, uint32_t dst_id, uint32_t src_output, uint32_t dst_input) {
    NodeState* src = find_node(src_id);
    NodeState* dst = find_node(dst_id);
    if (!src || !dst) return false;
    if (src_output >= src->num_outputs || dst_input >= dst->num_inputs) return false;
    for (const auto& c : _conns) {
        if (c.src_id == src_id && c.src_output == src_output &&
            c.dst_id == dst_id && c.dst_input == dst_input) {
            return true;
        }
    }
    _conns.push_back(Conn{src_id, src_output, dst_id, dst_input});
    return true;
}

bool WebAudioContext::connect_param(uint32_t src_id, uint32_t dst_id, AudioParamId param_id, uint32_t src_output) {
    NodeState* src = find_node(src_id);
    NodeState* dst = find_node(dst_id);
    if (!src || !dst || src_output >= src->num_outputs) return false;
    if (!get_param(dst_id, param_id)) return false;
    for (const auto& c : _param_conns) {
        if (c.src_id == src_id && c.src_output == src_output &&
            c.dst_id == dst_id && c.param_id == param_id) {
            return true;
        }
    }
    _param_conns.push_back(ParamConn{src_id, src_output, dst_id, param_id});
    return true;
}

void WebAudioContext::disconnect(uint32_t src_id) {
    _conns.erase(
        std::remove_if(_conns.begin(), _conns.end(),
                       [src_id](const Conn& c) { return c.src_id == src_id; }),
        _conns.end());
    _param_conns.erase(
        std::remove_if(_param_conns.begin(), _param_conns.end(),
                       [src_id](const ParamConn& c) { return c.src_id == src_id; }),
        _param_conns.end());
}

void WebAudioContext::disconnect_target(uint32_t src_id, uint32_t dst_id) {
    _conns.erase(
        std::remove_if(_conns.begin(), _conns.end(),
                       [src_id, dst_id](const Conn& c) { return c.src_id == src_id && c.dst_id == dst_id; }),
        _conns.end());
    _param_conns.erase(
        std::remove_if(_param_conns.begin(), _param_conns.end(),
                       [src_id, dst_id](const ParamConn& c) { return c.src_id == src_id && c.dst_id == dst_id; }),
        _param_conns.end());
}

WebAudioParam* WebAudioContext::get_param(uint32_t node_id, AudioParamId param_id) {
    NodeState* n = find_node(node_id);
    if (!n) return nullptr;
    switch (n->type) {
    case AudioNodeType::Gain:
        return (param_id == AudioParamId::Gain) ? &n->gain : nullptr;
    case AudioNodeType::Oscillator:
        if (param_id == AudioParamId::Frequency) return &n->frequency;
        if (param_id == AudioParamId::Detune) return &n->detune;
        return nullptr;
    case AudioNodeType::BufferSource:
        if (param_id == AudioParamId::PlaybackRate) return &n->playback_rate;
        if (param_id == AudioParamId::Detune) return &n->detune;
        return nullptr;
    case AudioNodeType::BiquadFilter:
        if (param_id == AudioParamId::Frequency) return &n->frequency;
        if (param_id == AudioParamId::Detune) return &n->detune;
        if (param_id == AudioParamId::Q) return &n->biquad_q;
        if (param_id == AudioParamId::Gain) return &n->biquad_gain;
        return nullptr;
    case AudioNodeType::StereoPanner:
        return (param_id == AudioParamId::Pan) ? &n->pan : nullptr;
    case AudioNodeType::Delay:
        return (param_id == AudioParamId::DelayTime) ? &n->delay_time : nullptr;
    case AudioNodeType::DynamicsCompressor:
        if (param_id == AudioParamId::Threshold) return &n->comp_threshold;
        if (param_id == AudioParamId::Knee) return &n->comp_knee;
        if (param_id == AudioParamId::Ratio) return &n->comp_ratio;
        if (param_id == AudioParamId::Attack) return &n->comp_attack;
        if (param_id == AudioParamId::Release) return &n->comp_release;
        return nullptr;
    default:
        return nullptr;
    }
}

const WebAudioParam* WebAudioContext::get_param(uint32_t node_id, AudioParamId param_id) const {
    return const_cast<WebAudioContext*>(this)->get_param(node_id, param_id);
}

void WebAudioContext::set_osc_type(uint32_t node_id, OscWaveform type) {
    if (NodeState* n = find_node(node_id); n && n->type == AudioNodeType::Oscillator) {
        n->osc_type = type;
    }
}

void WebAudioContext::set_biquad_type(uint32_t node_id, BiquadType type) {
    if (NodeState* n = find_node(node_id); n && n->type == AudioNodeType::BiquadFilter) {
        n->biquad_type = type;
    }
}

void WebAudioContext::get_biquad_frequency_response(uint32_t node_id, const float* freqs,
                                                    float* mag_out, float* phase_out, size_t count) const {
    const NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::BiquadFilter || !freqs || !mag_out || !phase_out) return;
    const double t = current_time();
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    compute_biquad_coeffs(n->biquad_type, static_cast<double>(_sample_rate),
                          n->frequency.value_at(t), n->detune.value_at(t),
                          n->biquad_q.value_at(t), n->biquad_gain.value_at(t),
                          b0, b1, b2, a1, a2);
    const double nyq = static_cast<double>(_sample_rate) * 0.5;
    for (size_t i = 0; i < count; ++i) {
        const double f = static_cast<double>(freqs[i]);
        if (f < 0.0 || f > nyq) {
            mag_out[i] = std::numeric_limits<float>::quiet_NaN();
            phase_out[i] = std::numeric_limits<float>::quiet_NaN();
            continue;
        }
        const double w = kTwoPi * f / static_cast<double>(_sample_rate);
        const double cw = std::cos(w);
        const double sw = std::sin(w);
        const double c2 = std::cos(2.0 * w);
        const double s2 = std::sin(2.0 * w);
        const double num_r = b0 + b1 * cw + b2 * c2;
        const double num_i = -(b1 * sw + b2 * s2);
        const double den_r = 1.0 + a1 * cw + a2 * c2;
        const double den_i = -(a1 * sw + a2 * s2);
        const double den_m2 = den_r * den_r + den_i * den_i;
        const double hr = (den_m2 > 1.0e-30) ? ((num_r * den_r + num_i * den_i) / den_m2) : 0.0;
        const double hi = (den_m2 > 1.0e-30) ? ((num_i * den_r - num_r * den_i) / den_m2) : 0.0;
        mag_out[i] = static_cast<float>(std::sqrt(hr * hr + hi * hi));
        phase_out[i] = static_cast<float>(std::atan2(hi, hr));
    }
}

void WebAudioContext::set_buffer_source_buffer(uint32_t node_id, std::shared_ptr<WebAudioBuffer> buf) {
    if (NodeState* n = find_node(node_id); n && n->type == AudioNodeType::BufferSource) {
        n->buffer = std::move(buf);
    }
}

void WebAudioContext::set_buffer_source_loop(uint32_t node_id, bool loop, double loop_start, double loop_end) {
    if (NodeState* n = find_node(node_id); n && n->type == AudioNodeType::BufferSource) {
        n->buf_loop = loop;
        n->buf_loop_start = std::max(0.0, std::isfinite(loop_start) ? loop_start : 0.0);
        n->buf_loop_end = std::max(0.0, std::isfinite(loop_end) ? loop_end : 0.0);
    }
}

void WebAudioContext::start_source(uint32_t node_id, double when, double offset, double duration) {
    NodeState* n = find_node(node_id);
    if (!n) return;
    if (n->type != AudioNodeType::Oscillator && n->type != AudioNodeType::BufferSource) return;
    if (n->source_started) return;
    n->source_started = true;
    n->source_ended = false;
    const double now = current_time();
    n->source_start_time = std::max(now, std::isfinite(when) ? when : 0.0);
    n->buf_offset_sec = std::max(0.0, std::isfinite(offset) ? offset : 0.0);
    n->buf_pos_initialized = false;
    if (duration >= 0.0 && std::isfinite(duration)) {
        n->source_stop_time = std::min(n->source_stop_time, n->source_start_time + duration);
    }
}

void WebAudioContext::stop_source(uint32_t node_id, double when) {
    NodeState* n = find_node(node_id);
    if (!n) return;
    if (n->type != AudioNodeType::Oscillator && n->type != AudioNodeType::BufferSource) return;
    const double now = current_time();
    const double t = std::isfinite(when) ? std::max(now, when) : now;
    n->source_stop_time = std::min(n->source_stop_time, t);
}

// ============================================================================
// AnalyserNode + Radix-2 Cooley-Tukey FFT
// ============================================================================

void WebAudioContext::fft_radix2(float* re, float* im, size_t n) {
    if (!re || !im || n < 2 || (n & (n - 1u)) != 0u) return;

    // Bit-reversal permutation
    size_t j = 0;
    for (size_t i = 1; i < n; ++i) {
        size_t bit = n >> 1;
        while ((j & bit) != 0u) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }

    // Iterative Cooley-Tukey butterflies
    for (size_t len = 2; len <= n; len <<= 1) {
        const size_t half = len >> 1;
        const double ang = -kTwoPi / static_cast<double>(len);
        const double wlen_r = std::cos(ang);
        const double wlen_i = std::sin(ang);
        for (size_t i = 0; i < n; i += len) {
            double wr = 1.0;
            double wi = 0.0;
            for (size_t k = 0; k < half; ++k) {
                const size_t u = i + k;
                const size_t v = u + half;
                const double vr = static_cast<double>(re[v]);
                const double vi = static_cast<double>(im[v]);
                const double tr = wr * vr - wi * vi;
                const double ti = wr * vi + wi * vr;
                const double ur = static_cast<double>(re[u]);
                const double ui = static_cast<double>(im[u]);
                re[u] = static_cast<float>(ur + tr);
                im[u] = static_cast<float>(ui + ti);
                re[v] = static_cast<float>(ur - tr);
                im[v] = static_cast<float>(ui - ti);
                const double nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
}

bool WebAudioContext::set_analyser_fft_size(uint32_t node_id, uint32_t fft_size) {
    NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::Analyser) return false;
    if (fft_size < 32u || fft_size > 32768u || !is_power_of_two(fft_size)) return false;
    if (n->fft_size != fft_size) {
        n->fft_size = fft_size;
        n->analyser_prev_mag.clear();
        n->analyser_has_prev = false;
    }
    return true;
}

uint32_t WebAudioContext::get_analyser_fft_size(uint32_t node_id) const {
    const NodeState* n = find_node(node_id);
    return (n && n->type == AudioNodeType::Analyser) ? n->fft_size : 2048u;
}

void WebAudioContext::set_analyser_decibels(uint32_t node_id, double min_db, double max_db) {
    NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::Analyser) return;
    if (std::isfinite(min_db) && std::isfinite(max_db) && min_db < max_db) {
        n->min_decibels = min_db;
        n->max_decibels = max_db;
    }
}

void WebAudioContext::set_analyser_smoothing(uint32_t node_id, double smoothing) {
    NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::Analyser) return;
    if (std::isfinite(smoothing)) n->smoothing = std::clamp(smoothing, 0.0, 1.0);
}

void WebAudioContext::get_float_time_domain_data(uint32_t node_id, float* dst, size_t len) const {
    const NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::Analyser || !dst || len == 0 || n->analyser_ring.empty()) return;
    const size_t N = std::min<size_t>(len, n->fft_size);
    const size_t mask = kAnalyserRingSize - 1u;
    const size_t start = (n->analyser_write + kAnalyserRingSize - n->fft_size) & mask;
    for (size_t i = 0; i < N; ++i) {
        dst[i] = n->analyser_ring[(start + i) & mask];
    }
}

void WebAudioContext::get_byte_time_domain_data(uint32_t node_id, uint8_t* dst, size_t len) const {
    const NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::Analyser || !dst || len == 0 || n->analyser_ring.empty()) return;
    const size_t N = std::min<size_t>(len, n->fft_size);
    const size_t mask = kAnalyserRingSize - 1u;
    const size_t start = (n->analyser_write + kAnalyserRingSize - n->fft_size) & mask;
    for (size_t i = 0; i < N; ++i) {
        const double v = 128.0 * (1.0 + static_cast<double>(n->analyser_ring[(start + i) & mask]));
        dst[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::floor(v)), 0, 255));
    }
}

void WebAudioContext::get_float_frequency_data(uint32_t node_id, float* dst, size_t len) {
    NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::Analyser || !dst || len == 0 || n->analyser_ring.empty()) return;
    const size_t N = n->fft_size;
    const size_t bins = N >> 1;
    std::vector<float> re(N, 0.0f);
    std::vector<float> im(N, 0.0f);

    const size_t mask = kAnalyserRingSize - 1u;
    const size_t start = (n->analyser_write + kAnalyserRingSize - N) & mask;
    // W3C Web Audio Blackman window (alpha = 0.16)
    const double inv_n = 1.0 / static_cast<double>(N);
    for (size_t i = 0; i < N; ++i) {
        const double frac = static_cast<double>(i) * inv_n;
        const double w = 0.42 - 0.5 * std::cos(kTwoPi * frac) + 0.08 * std::cos(2.0 * kTwoPi * frac);
        re[i] = static_cast<float>(static_cast<double>(n->analyser_ring[(start + i) & mask]) * w);
    }

    fft_radix2(re.data(), im.data(), N);

    if (n->analyser_prev_mag.size() != bins) {
        n->analyser_prev_mag.assign(bins, 0.0f);
        n->analyser_has_prev = false;
    }

    const double s = n->smoothing;
    const size_t out_n = std::min(len, bins);
    for (size_t k = 0; k < bins; ++k) {
        const double mag = std::sqrt(static_cast<double>(re[k]) * re[k] +
                                     static_cast<double>(im[k]) * im[k]) * inv_n;
        const double sm = n->analyser_has_prev
            ? (s * static_cast<double>(n->analyser_prev_mag[k]) + (1.0 - s) * mag)
            : mag;
        n->analyser_prev_mag[k] = static_cast<float>(sm);
        if (k < out_n) {
            if (sm <= 1.0e-20) {
                dst[k] = -std::numeric_limits<float>::infinity();
            } else {
                dst[k] = static_cast<float>(20.0 * std::log10(sm));
            }
        }
    }
    n->analyser_has_prev = true;
}

void WebAudioContext::get_byte_frequency_data(uint32_t node_id, uint8_t* dst, size_t len) {
    NodeState* n = find_node(node_id);
    if (!n || n->type != AudioNodeType::Analyser || !dst || len == 0) return;
    const size_t out_n = std::min<size_t>(len, n->fft_size >> 1);
    std::vector<float> db(out_n, -std::numeric_limits<float>::infinity());
    get_float_frequency_data(node_id, db.data(), out_n);
    const double range = std::max(1.0e-6, n->max_decibels - n->min_decibels);
    const double scale = 255.0 / range;
    for (size_t i = 0; i < out_n; ++i) {
        if (!std::isfinite(db[i])) {
            dst[i] = 0u;
        } else {
            const double scaled = (static_cast<double>(db[i]) - n->min_decibels) * scale;
            dst[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::floor(scaled)), 0, 255));
        }
    }
}

float WebAudioContext::get_compressor_reduction(uint32_t node_id) const {
    const NodeState* n = find_node(node_id);
    return (n && n->type == AudioNodeType::DynamicsCompressor) ? n->comp_reduction : 0.0f;
}

// ============================================================================
// Graph Pull & Node DSP Processing
// ============================================================================

void WebAudioContext::pull_node(NodeState& node, uint64_t quantum_id, double block_t0, uint32_t depth) {
    if (node.rendered_quantum == quantum_id) return;
    if (depth >= kMaxGraphDepth) {
        for (uint32_t p = 0; p < node.num_outputs; ++p) {
            node.zero_port(p, node.port_channels[p] ? node.port_channels[p] : 1u);
        }
        return;
    }
    if (node.visiting) {
        // Cycle detected: DelayNode naturally serves its previously written delayed output;
        // any other cycle breaks cleanly with its existing/silent output buffer.
        return;
    }
    node.visiting = true;
    process_node(node, quantum_id, block_t0, depth);
    node.visiting = false;
    node.rendered_quantum = quantum_id;
}

void WebAudioContext::gather_input(const NodeState& node, uint32_t input_port, uint64_t quantum_id,
                                   double block_t0, uint32_t target_channels, bool discrete_input,
                                   std::vector<float>& dst, uint32_t& out_channels, bool& out_silent,
                                   uint32_t depth) {
    if (depth >= kMaxGraphDepth) {
        out_channels = std::clamp<uint32_t>(target_channels ? target_channels : 1u, 1u, kWebAudioMaxChannels);
        dst.assign(static_cast<size_t>(out_channels) * kWebAudioRenderQuantum, 0.0f);
        out_silent = true;
        return;
    }
    // First pull all upstream sources connected to (node.id, input_port) and determine channel count
    uint32_t max_in_ch = target_channels;
    bool any_conn = false;
    bool any_non_silent = false;

    for (const auto& c : _conns) {
        if (c.dst_id != node.id || c.dst_input != input_port) continue;
        NodeState* src = find_node(c.src_id);
        if (!src || c.src_output >= src->num_outputs) continue;
        pull_node(*src, quantum_id, block_t0, depth + 1u);
        any_conn = true;
        if (!src->port_silent[c.src_output]) {
            any_non_silent = true;
            if (!discrete_input && target_channels == 0) {
                max_in_ch = std::max(max_in_ch, src->port_channels[c.src_output]);
            }
        }
    }

    if (target_channels > 0) {
        out_channels = target_channels;
    } else if (discrete_input) {
        out_channels = 1u;
    } else {
        out_channels = std::max<uint32_t>(1u, max_in_ch);
    }
    out_channels = std::clamp<uint32_t>(out_channels, 1u, kWebAudioMaxChannels);

    const size_t total = static_cast<size_t>(out_channels) * kWebAudioRenderQuantum;
    dst.assign(total, 0.0f);
    if (!any_conn || !any_non_silent) {
        out_silent = true;
        return;
    }

    out_silent = false;
    for (const auto& c : _conns) {
        if (c.dst_id != node.id || c.dst_input != input_port) continue;
        const NodeState* src = find_node(c.src_id);
        if (!src || c.src_output >= src->num_outputs || src->port_silent[c.src_output]) continue;
        const uint32_t sch = src->port_channels[c.src_output];
        const float* sdata = src->port_out[c.src_output].data();

        if (sch == out_channels) {
            for (size_t i = 0; i < total; ++i) dst[i] += sdata[i];
        } else if (sch == 1u && out_channels == 2u) {
            // Mono -> Stereo up-mix
            float* dl = dst.data();
            float* dr = dst.data() + kWebAudioRenderQuantum;
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                dl[i] += sdata[i];
                dr[i] += sdata[i];
            }
        } else if (sch == 2u && out_channels == 1u) {
            // Stereo -> Mono down-mix (speakers interpretation)
            const float* sl = sdata;
            const float* sr = sdata + kWebAudioRenderQuantum;
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                dst[i] += 0.5f * (sl[i] + sr[i]);
            }
        } else {
            const uint32_t copy_ch = std::min(sch, out_channels);
            for (uint32_t ch = 0; ch < copy_ch; ++ch) {
                float* dptr = dst.data() + static_cast<size_t>(ch) * kWebAudioRenderQuantum;
                const float* sptr = sdata + static_cast<size_t>(ch) * kWebAudioRenderQuantum;
                for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) dptr[i] += sptr[i];
            }
        }
    }
}

void WebAudioContext::eval_param_with_mod(const NodeState& node, AudioParamId pid, const WebAudioParam& param,
                                          uint64_t quantum_id, double block_t0,
                                          float out[kWebAudioRenderQuantum], uint32_t depth) {
    const double inv_sr = 1.0 / static_cast<double>(_sample_rate);
    param.evaluate_block(block_t0, inv_sr, out);
    if (depth >= kMaxGraphDepth) return;

    // Sum any audio-rate node outputs connected directly to this AudioParam
    for (const auto& pc : _param_conns) {
        if (pc.dst_id != node.id || pc.param_id != pid) continue;
        NodeState* src = find_node(pc.src_id);
        if (!src || pc.src_output >= src->num_outputs) continue;
        pull_node(*src, quantum_id, block_t0, depth + 1u);
        if (src->port_silent[pc.src_output]) continue;
        const uint32_t sch = src->port_channels[pc.src_output];
        const float* sdata = src->port_out[pc.src_output].data();
        if (sch == 1u) {
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) out[i] += sdata[i];
        } else {
            const float inv_ch = 1.0f / static_cast<float>(sch);
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                float sum = 0.0f;
                for (uint32_t ch = 0; ch < sch; ++ch) {
                    sum += sdata[static_cast<size_t>(ch) * kWebAudioRenderQuantum + i];
                }
                out[i] += sum * inv_ch;
            }
        }
    }
}

void WebAudioContext::process_node(NodeState& node, uint64_t quantum_id, double block_t0, uint32_t depth) {
    if (depth >= kMaxGraphDepth) {
        for (uint32_t p = 0; p < node.num_outputs; ++p) {
            node.zero_port(p, node.port_channels[p] ? node.port_channels[p] : 1u);
        }
        return;
    }
    const double sr = static_cast<double>(_sample_rate);
    const double inv_sr = 1.0 / sr;

    switch (node.type) {
    case AudioNodeType::Destination: {
        uint32_t ch = _output_channels;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, _output_channels, false, node.in_scratch, ch, silent, depth);
        node.ensure_port(0, _output_channels);
        if (silent) {
            node.zero_port(0, _output_channels);
        } else {
            std::memcpy(node.port_out[0].data(), node.in_scratch.data(), node.port_out[0].size() * sizeof(float));
            node.port_silent[0] = false;
        }
        break;
    }

    case AudioNodeType::Gain: {
        uint32_t ch = 0;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, 0, false, node.in_scratch, ch, silent, depth);
        if (silent) {
            node.zero_port(0, ch);
            break;
        }
        float g[kWebAudioRenderQuantum];
        eval_param_with_mod(node, AudioParamId::Gain, node.gain, quantum_id, block_t0, g, depth);
        node.ensure_port(0, ch);
        float* out = node.port_out[0].data();
        const float* in = node.in_scratch.data();
        for (uint32_t c = 0; c < ch; ++c) {
            const size_t off = static_cast<size_t>(c) * kWebAudioRenderQuantum;
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                out[off + i] = in[off + i] * g[i];
            }
        }
        node.port_silent[0] = false;
        break;
    }

    case AudioNodeType::Oscillator: {
        if (!node.source_started || node.source_ended) {
            node.zero_port(0, 1u);
            break;
        }
        const double block_end = block_t0 + static_cast<double>(kWebAudioRenderQuantum) * inv_sr;
        if (block_end <= node.source_start_time) {
            node.zero_port(0, 1u);
            break;
        }
        float freq[kWebAudioRenderQuantum];
        float detune[kWebAudioRenderQuantum];
        eval_param_with_mod(node, AudioParamId::Frequency, node.frequency, quantum_id, block_t0, freq, depth);
        eval_param_with_mod(node, AudioParamId::Detune, node.detune, quantum_id, block_t0, detune, depth);

        node.ensure_port(0, 1u);
        float* out = node.port_out[0].data();
        bool any_active = false;
        for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
            const double t = block_t0 + static_cast<double>(i) * inv_sr;
            if (t < node.source_start_time || t >= node.source_stop_time) {
                out[i] = 0.0f;
                continue;
            }
            any_active = true;
            double f = static_cast<double>(freq[i]);
            if (detune[i] != 0.0f) {
                f *= std::pow(2.0, static_cast<double>(detune[i]) / 1200.0);
            }
            const double ph = node.osc_phase;
            float s = 0.0f;
            switch (node.osc_type) {
            case OscWaveform::Sine:
                s = static_cast<float>(std::sin(kTwoPi * ph));
                break;
            case OscWaveform::Square:
                s = (ph < 0.5) ? 1.0f : -1.0f;
                break;
            case OscWaveform::Sawtooth:
                s = static_cast<float>(2.0 * ph - 1.0);
                break;
            case OscWaveform::Triangle:
                if (ph < 0.25) s = static_cast<float>(4.0 * ph);
                else if (ph < 0.75) s = static_cast<float>(2.0 - 4.0 * ph);
                else s = static_cast<float>(4.0 * ph - 4.0);
                break;
            }
            out[i] = s;
            node.osc_phase += f * inv_sr;
            node.osc_phase -= std::floor(node.osc_phase);
        }
        node.port_silent[0] = !any_active;
        if (block_end >= node.source_stop_time && !node.source_ended) {
            node.source_ended = true;
            _ended_queue.push_back(node.id);
        }
        break;
    }

    case AudioNodeType::BufferSource: {
        if (!node.source_started || node.source_ended || !node.buffer || node.buffer->length == 0) {
            node.zero_port(0, node.buffer ? node.buffer->channels : 1u);
            if (node.source_started && !node.source_ended && (!node.buffer || node.buffer->length == 0)) {
                node.source_ended = true;
                _ended_queue.push_back(node.id);
            }
            break;
        }
        const WebAudioBuffer& buf = *node.buffer;
        const uint32_t ch = buf.channels;
        const double buf_sr = static_cast<double>(buf.sample_rate);
        const double buf_len = static_cast<double>(buf.length);
        const double block_end = block_t0 + static_cast<double>(kWebAudioRenderQuantum) * inv_sr;
        if (block_end <= node.source_start_time) {
            node.zero_port(0, ch);
            break;
        }
        if (!node.buf_pos_initialized) {
            const double init_pos = node.buf_offset_sec * buf_sr;
            node.buf_play_pos = std::isfinite(init_pos) ? std::clamp(init_pos, 0.0, buf_len) : 0.0;
            node.buf_pos_initialized = true;
        }

        const double raw_loop_s = node.buf_loop_start * buf_sr;
        const double raw_loop_e = node.buf_loop_end * buf_sr;
        double loop_s = std::isfinite(raw_loop_s) ? std::clamp(raw_loop_s, 0.0, buf_len) : 0.0;
        double loop_e = (std::isfinite(raw_loop_e) && node.buf_loop_end > node.buf_loop_start && node.buf_loop_end > 0.0)
            ? std::clamp(raw_loop_e, loop_s, buf_len)
            : buf_len;
        const double loop_span = loop_e - loop_s;
        const bool can_loop = node.buf_loop && std::isfinite(loop_span) && (loop_span > 1.0e-6);

        float rate[kWebAudioRenderQuantum];
        float detune[kWebAudioRenderQuantum];
        eval_param_with_mod(node, AudioParamId::PlaybackRate, node.playback_rate, quantum_id, block_t0, rate, depth);
        eval_param_with_mod(node, AudioParamId::Detune, node.detune, quantum_id, block_t0, detune, depth);

        node.ensure_port(0, ch);
        float* out = node.port_out[0].data();
        std::memset(out, 0, node.port_out[0].size() * sizeof(float));
        bool any_active = false;
        const double sr_ratio = buf_sr * inv_sr;

        for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
            const double t = block_t0 + static_cast<double>(i) * inv_sr;
            if (t < node.source_start_time || t >= node.source_stop_time) continue;
            if (!std::isfinite(node.buf_play_pos)) {
                if (!node.source_ended) {
                    node.source_ended = true;
                    _ended_queue.push_back(node.id);
                }
                break;
            }
            if (can_loop) {
                if (node.buf_play_pos >= loop_e || node.buf_play_pos < loop_s) {
                    double rel = std::fmod(node.buf_play_pos - loop_s, loop_span);
                    if (rel < 0.0) rel += loop_span;
                    node.buf_play_pos = loop_s + rel;
                    if (!std::isfinite(node.buf_play_pos) || node.buf_play_pos < loop_s || node.buf_play_pos >= loop_e) {
                        node.buf_play_pos = loop_s;
                    }
                }
            } else if (node.buf_play_pos < 0.0 || node.buf_play_pos >= buf_len) {
                if (!node.source_ended) {
                    node.source_ended = true;
                    _ended_queue.push_back(node.id);
                }
                break;
            }
            any_active = true;
            const double pos_clamped = std::clamp(node.buf_play_pos, 0.0, buf_len - 1.0);
            const uint32_t i0 = std::min<uint32_t>(buf.length - 1u, static_cast<uint32_t>(pos_clamped));
            uint32_t i1 = i0 + 1u;
            if (can_loop && static_cast<double>(i1) >= loop_e) {
                i1 = std::min<uint32_t>(buf.length - 1u, static_cast<uint32_t>(loop_s));
            } else if (i1 >= buf.length) {
                i1 = buf.length - 1u;
            }
            const float frac = static_cast<float>(std::clamp(node.buf_play_pos - static_cast<double>(i0), 0.0, 1.0));
            for (uint32_t c = 0; c < ch; ++c) {
                const float* src = buf.channel_data[c].data();
                out[static_cast<size_t>(c) * kWebAudioRenderQuantum + i] = src[i0] + (src[i1] - src[i0]) * frac;
            }
            double step = static_cast<double>(rate[i]) * sr_ratio;
            if (detune[i] != 0.0f) step *= std::pow(2.0, static_cast<double>(detune[i]) / 1200.0);
            if (!std::isfinite(step)) {
                if (!node.source_ended) {
                    node.source_ended = true;
                    _ended_queue.push_back(node.id);
                }
                break;
            }
            node.buf_play_pos += step;
        }
        node.port_silent[0] = !any_active;
        if (block_end >= node.source_stop_time && !node.source_ended) {
            node.source_ended = true;
            _ended_queue.push_back(node.id);
        }
        break;
    }

    case AudioNodeType::BiquadFilter: {
        uint32_t ch = 0;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, 0, false, node.in_scratch, ch, silent, depth);
        if (node.biquad_z1.size() < ch) {
            node.biquad_z1.resize(ch, 0.0);
            node.biquad_z2.resize(ch, 0.0);
        }
        if (silent) {
            bool has_tail = false;
            for (uint32_t c = 0; c < ch; ++c) {
                if (std::fabs(node.biquad_z1[c]) > 1.0e-12 || std::fabs(node.biquad_z2[c]) > 1.0e-12) {
                    has_tail = true;
                    break;
                }
            }
            if (!has_tail) {
                node.zero_port(0, ch);
                break;
            }
        }
        float freq[kWebAudioRenderQuantum];
        float detune[kWebAudioRenderQuantum];
        float q[kWebAudioRenderQuantum];
        float gain[kWebAudioRenderQuantum];
        eval_param_with_mod(node, AudioParamId::Frequency, node.frequency, quantum_id, block_t0, freq, depth);
        eval_param_with_mod(node, AudioParamId::Detune, node.detune, quantum_id, block_t0, detune, depth);
        eval_param_with_mod(node, AudioParamId::Q, node.biquad_q, quantum_id, block_t0, q, depth);
        eval_param_with_mod(node, AudioParamId::Gain, node.biquad_gain, quantum_id, block_t0, gain, depth);

        const bool varying = node.frequency.has_automation() || node.detune.has_automation() ||
                             node.biquad_q.has_automation() || node.biquad_gain.has_automation();
        node.ensure_port(0, ch);
        float* out = node.port_out[0].data();
        const float* in = node.in_scratch.data();

        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
        if (!varying) {
            compute_biquad_coeffs(node.biquad_type, sr, freq[0], detune[0], q[0], gain[0], b0, b1, b2, a1, a2);
            for (uint32_t c = 0; c < ch; ++c) {
                double z1 = node.biquad_z1[c];
                double z2 = node.biquad_z2[c];
                const size_t off = static_cast<size_t>(c) * kWebAudioRenderQuantum;
                for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                    const double x = static_cast<double>(in[off + i]);
                    const double y = b0 * x + z1;
                    z1 = b1 * x - a1 * y + z2;
                    z2 = b2 * x - a2 * y;
                    out[off + i] = static_cast<float>(y);
                }
                if (std::fabs(z1) < 1.0e-30) z1 = 0.0;
                if (std::fabs(z2) < 1.0e-30) z2 = 0.0;
                node.biquad_z1[c] = z1;
                node.biquad_z2[c] = z2;
            }
        } else {
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                compute_biquad_coeffs(node.biquad_type, sr, freq[i], detune[i], q[i], gain[i], b0, b1, b2, a1, a2);
                for (uint32_t c = 0; c < ch; ++c) {
                    const size_t idx = static_cast<size_t>(c) * kWebAudioRenderQuantum + i;
                    const double x = static_cast<double>(in[idx]);
                    const double y = b0 * x + node.biquad_z1[c];
                    node.biquad_z1[c] = b1 * x - a1 * y + node.biquad_z2[c];
                    node.biquad_z2[c] = b2 * x - a2 * y;
                    out[idx] = static_cast<float>(y);
                }
            }
            for (uint32_t c = 0; c < ch; ++c) {
                if (std::fabs(node.biquad_z1[c]) < 1.0e-30) node.biquad_z1[c] = 0.0;
                if (std::fabs(node.biquad_z2[c]) < 1.0e-30) node.biquad_z2[c] = 0.0;
            }
        }
        node.port_silent[0] = false;
        break;
    }

    case AudioNodeType::StereoPanner: {
        uint32_t ch = 0;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, 0, false, node.in_scratch, ch, silent, depth);
        if (silent) {
            node.zero_port(0, 2u);
            break;
        }
        float pan[kWebAudioRenderQuantum];
        eval_param_with_mod(node, AudioParamId::Pan, node.pan, quantum_id, block_t0, pan, depth);
        node.ensure_port(0, 2u);
        float* outL = node.port_out[0].data();
        float* outR = node.port_out[0].data() + kWebAudioRenderQuantum;
        if (ch == 1u) {
            const float* in0 = node.in_scratch.data();
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                const double p = std::clamp(static_cast<double>(pan[i]), -1.0, 1.0);
                const double x = (p + 1.0) * 0.5;
                const double gl = std::cos(x * kHalfPi);
                const double gr = std::sin(x * kHalfPi);
                outL[i] = static_cast<float>(in0[i] * gl);
                outR[i] = static_cast<float>(in0[i] * gr);
            }
        } else {
            const float* inL = node.in_scratch.data();
            const float* inR = node.in_scratch.data() + kWebAudioRenderQuantum;
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                const double p = std::clamp(static_cast<double>(pan[i]), -1.0, 1.0);
                const double x = (p <= 0.0) ? (p + 1.0) : p;
                const double gl = std::cos(x * kHalfPi);
                const double gr = std::sin(x * kHalfPi);
                if (p <= 0.0) {
                    outL[i] = static_cast<float>(inL[i] + inR[i] * gl);
                    outR[i] = static_cast<float>(inR[i] * gr);
                } else {
                    outL[i] = static_cast<float>(inL[i] * gl);
                    outR[i] = static_cast<float>(inR[i] + inL[i] * gr);
                }
            }
        }
        node.port_silent[0] = false;
        break;
    }

    case AudioNodeType::Delay: {
        uint32_t ch = 0;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, 0, false, node.in_scratch, ch, silent, depth);
        const size_t ring_len = node.delay_ring.empty()
            ? (static_cast<size_t>(std::ceil(node.max_delay_time * sr)) + kWebAudioRenderQuantum + 8u)
            : node.delay_ring[0].size();
        if (node.delay_ring.size() < ch) {
            node.delay_ring.resize(ch, std::vector<float>(ring_len, 0.0f));
        }
        float dt[kWebAudioRenderQuantum];
        eval_param_with_mod(node, AudioParamId::DelayTime, node.delay_time, quantum_id, block_t0, dt, depth);

        node.ensure_port(0, ch);
        float* out = node.port_out[0].data();
        const float* in = node.in_scratch.data();
        const double max_samps = node.max_delay_time * sr;
        bool any_nonzero = false;

        for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
            const size_t wp = (node.delay_write_pos + i) % ring_len;
            const double d_samps = std::clamp(static_cast<double>(dt[i]) * sr, 0.0, max_samps);
            const double rp_f = static_cast<double>(wp) - d_samps;
            double rp_wrap = std::fmod(rp_f, static_cast<double>(ring_len));
            if (rp_wrap < 0.0) rp_wrap += static_cast<double>(ring_len);
            const size_t idx0 = static_cast<size_t>(rp_wrap) % ring_len;
            const size_t idx1 = (idx0 + 1u) % ring_len;
            const float frac = static_cast<float>(rp_wrap - std::floor(rp_wrap));

            for (uint32_t c = 0; c < ch; ++c) {
                auto& ring = node.delay_ring[c];
                ring[wp] = silent ? 0.0f : in[static_cast<size_t>(c) * kWebAudioRenderQuantum + i];
                const float y = ring[idx0] + (ring[idx1] - ring[idx0]) * frac;
                out[static_cast<size_t>(c) * kWebAudioRenderQuantum + i] = y;
                if (y != 0.0f) any_nonzero = true;
            }
        }
        node.delay_write_pos = (node.delay_write_pos + kWebAudioRenderQuantum) % ring_len;
        node.port_silent[0] = !any_nonzero;
        break;
    }

    case AudioNodeType::Analyser: {
        uint32_t ch = 0;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, 0, false, node.in_scratch, ch, silent, depth);
        if (node.analyser_ring.size() != kAnalyserRingSize) {
            node.analyser_ring.assign(kAnalyserRingSize, 0.0f);
        }
        const size_t mask = kAnalyserRingSize - 1u;
        if (silent) {
            node.zero_port(0, ch);
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                node.analyser_ring[(node.analyser_write + i) & mask] = 0.0f;
            }
        } else {
            node.ensure_port(0, ch);
            std::memcpy(node.port_out[0].data(), node.in_scratch.data(), node.port_out[0].size() * sizeof(float));
            node.port_silent[0] = false;
            const float inv_ch = 1.0f / static_cast<float>(ch);
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                float sum = 0.0f;
                for (uint32_t c = 0; c < ch; ++c) {
                    sum += node.in_scratch[static_cast<size_t>(c) * kWebAudioRenderQuantum + i];
                }
                node.analyser_ring[(node.analyser_write + i) & mask] = sum * inv_ch;
            }
        }
        node.analyser_write = (node.analyser_write + kWebAudioRenderQuantum) & mask;
        break;
    }

    case AudioNodeType::DynamicsCompressor: {
        uint32_t ch = 0;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, 0, false, node.in_scratch, ch, silent, depth);
        if (silent) {
            node.zero_port(0, ch);
            node.comp_env_db *= 0.9;
            node.comp_reduction = static_cast<float>(node.comp_env_db);
            break;
        }
        float thresh[kWebAudioRenderQuantum];
        float knee[kWebAudioRenderQuantum];
        float ratio[kWebAudioRenderQuantum];
        float attack[kWebAudioRenderQuantum];
        float release[kWebAudioRenderQuantum];
        eval_param_with_mod(node, AudioParamId::Threshold, node.comp_threshold, quantum_id, block_t0, thresh, depth);
        eval_param_with_mod(node, AudioParamId::Knee, node.comp_knee, quantum_id, block_t0, knee, depth);
        eval_param_with_mod(node, AudioParamId::Ratio, node.comp_ratio, quantum_id, block_t0, ratio, depth);
        eval_param_with_mod(node, AudioParamId::Attack, node.comp_attack, quantum_id, block_t0, attack, depth);
        eval_param_with_mod(node, AudioParamId::Release, node.comp_release, quantum_id, block_t0, release, depth);

        node.ensure_port(0, ch);
        float* out = node.port_out[0].data();
        const float* in = node.in_scratch.data();

        for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
            float peak = 0.0f;
            for (uint32_t c = 0; c < ch; ++c) {
                const float a = std::fabs(in[static_cast<size_t>(c) * kWebAudioRenderQuantum + i]);
                if (a > peak) peak = a;
            }
            const double in_db = (peak > 1.0e-12f) ? (20.0 * std::log10(static_cast<double>(peak))) : -240.0;
            const double T = static_cast<double>(thresh[i]);
            const double W = std::max(0.0, static_cast<double>(knee[i]));
            const double R = std::max(1.0, static_cast<double>(ratio[i]));

            double out_db = in_db;
            const double over = in_db - T;
            if (W > 1.0e-6 && 2.0 * std::fabs(over) <= W) {
                const double x = over + W * 0.5;
                out_db = in_db + ((1.0 / R) - 1.0) * (x * x) / (2.0 * W);
            } else if (2.0 * over > W) {
                out_db = T + over / R;
            }
            const double target_gr = std::min(0.0, out_db - in_db);
            const double atk = std::max(1.0e-4, static_cast<double>(attack[i]));
            const double rel = std::max(1.0e-4, static_cast<double>(release[i]));
            const double coeff = (target_gr < node.comp_env_db)
                ? std::exp(-1.0 / (atk * sr))
                : std::exp(-1.0 / (rel * sr));
            node.comp_env_db = coeff * node.comp_env_db + (1.0 - coeff) * target_gr;

            const float lin_gain = static_cast<float>(std::pow(10.0, node.comp_env_db / 20.0));
            for (uint32_t c = 0; c < ch; ++c) {
                const size_t idx = static_cast<size_t>(c) * kWebAudioRenderQuantum + i;
                out[idx] = in[idx] * lin_gain;
            }
        }
        node.comp_reduction = static_cast<float>(node.comp_env_db);
        node.port_silent[0] = false;
        break;
    }

    case AudioNodeType::ChannelSplitter: {
        uint32_t ch = 0;
        bool silent = true;
        gather_input(node, 0, quantum_id, block_t0, 0, false, node.in_scratch, ch, silent, depth);
        for (uint32_t p = 0; p < node.num_outputs; ++p) {
            if (silent || p >= ch) {
                node.zero_port(p, 1u);
            } else {
                node.ensure_port(p, 1u);
                std::memcpy(node.port_out[p].data(),
                            node.in_scratch.data() + static_cast<size_t>(p) * kWebAudioRenderQuantum,
                            kWebAudioRenderQuantum * sizeof(float));
                node.port_silent[p] = false;
            }
        }
        break;
    }

    case AudioNodeType::ChannelMerger: {
        const uint32_t out_ch = node.num_inputs;
        node.ensure_port(0, out_ch);
        float* out = node.port_out[0].data();
        bool all_silent = true;
        for (uint32_t p = 0; p < out_ch; ++p) {
            uint32_t ich = 1u;
            bool isilent = true;
            gather_input(node, p, quantum_id, block_t0, 1u, true, node.in_scratch, ich, isilent, depth);
            float* dst_ch = out + static_cast<size_t>(p) * kWebAudioRenderQuantum;
            if (isilent) {
                std::memset(dst_ch, 0, kWebAudioRenderQuantum * sizeof(float));
            } else {
                std::memcpy(dst_ch, node.in_scratch.data(), kWebAudioRenderQuantum * sizeof(float));
                all_silent = false;
            }
        }
        node.port_silent[0] = all_silent;
        break;
    }
    }
}

bool WebAudioContext::render_quantum(float* out_interleaved) {
    if (_state != AudioContextState::Running) return false;
    NodeState* dst = find_node(_destination_id);
    if (!dst) return false;

    const uint64_t qid = ++_quantum_counter;
    const double block_t0 = current_time();
    pull_node(*dst, qid, block_t0);

    // Also pull side-branch AnalyserNodes (tapped mid-graph without connecting to destination)
    for (auto& n : _nodes) {
        if (n && n->type == AudioNodeType::Analyser && n->rendered_quantum != qid) {
            pull_node(*n, qid, block_t0);
        }
    }

    if (out_interleaved) {
        const uint32_t ch = _output_channels;
        if (dst->port_silent[0]) {
            std::memset(out_interleaved, 0, static_cast<size_t>(kWebAudioRenderQuantum) * ch * sizeof(float));
        } else {
            const float* src = dst->port_out[0].data();
            for (uint32_t i = 0; i < kWebAudioRenderQuantum; ++i) {
                for (uint32_t c = 0; c < ch; ++c) {
                    out_interleaved[static_cast<size_t>(i) * ch + c] =
                        src[static_cast<size_t>(c) * kWebAudioRenderQuantum + i];
                }
            }
        }
    }

    _current_frame += kWebAudioRenderQuantum;
    return true;
}

size_t WebAudioContext::render_live_step(double dt_sec, std::vector<float>& out_interleaved) {
    if (is_offline() || _state != AudioContextState::Running || dt_sec <= 0.0) return 0;
    const double clamped_dt = std::min(dt_sec, 0.1);
    _live_sample_accum += clamped_dt * static_cast<double>(_sample_rate);
    const size_t quanta = static_cast<size_t>(std::floor(_live_sample_accum / static_cast<double>(kWebAudioRenderQuantum)));
    if (quanta == 0) return 0;
    _live_sample_accum -= static_cast<double>(quanta * kWebAudioRenderQuantum);

    const size_t frames = quanta * kWebAudioRenderQuantum;
    const size_t old_sz = out_interleaved.size();
    out_interleaved.resize(old_sz + frames * _output_channels);
    for (size_t q = 0; q < quanta; ++q) {
        float* ptr = out_interleaved.data() + old_sz + q * kWebAudioRenderQuantum * _output_channels;
        render_quantum(ptr);
    }
    return frames;
}

bool WebAudioContext::render_offline(WebAudioBuffer& out_buffer) {
    if (!is_offline() || _offline_length == 0) return false;
    _state = AudioContextState::Running;
    out_buffer.allocate(_output_channels, _offline_length, _sample_rate);

    std::vector<float> tmp(static_cast<size_t>(kWebAudioRenderQuantum) * _output_channels, 0.0f);
    uint32_t written = 0;
    while (written < _offline_length) {
        if (!render_quantum(tmp.data())) break;
        const uint32_t take = std::min<uint32_t>(kWebAudioRenderQuantum, _offline_length - written);
        for (uint32_t c = 0; c < _output_channels; ++c) {
            float* dst = out_buffer.channel(c) + written;
            for (uint32_t i = 0; i < take; ++i) {
                dst[i] = tmp[static_cast<size_t>(i) * _output_channels + c];
            }
        }
        written += take;
    }
    _state = AudioContextState::Closed;
    return true;
}

void WebAudioContext::drain_ended_nodes(std::vector<uint32_t>& out_ids) {
    out_ids.insert(out_ids.end(), _ended_queue.begin(), _ended_queue.end());
    _ended_queue.clear();
}

bool WebAudioContext::has_active_sources() const {
    if (is_offline() || _state != AudioContextState::Running) return false;
    for (const auto& n : _nodes) {
        if (!n) continue;
        if ((n->type == AudioNodeType::Oscillator || n->type == AudioNodeType::BufferSource) &&
            n->source_started && !n->source_ended) {
            return true;
        }
    }
    return false;
}

} // namespace brwsr
