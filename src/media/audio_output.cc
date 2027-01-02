// The sound of all players and Web Audio contexts, mixed for the one output of the system
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/audio_output.h"

#include "media/audio.h"
#include "media/audio_mix.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#ifndef BRWSR_KRNL
#include <mutex>
#endif
#include <vector>

namespace brwsr {

struct AudioVoice::State {
    media::AudioTrack track;
    size_t given = 0; // frames of the last block of the device
    media::AudioResampler resampler;
    std::vector<float> resampled;
};

struct AudioOutput::Impl {
#ifndef BRWSR_KRNL
    std::mutex mu;
#endif
    std::vector<std::shared_ptr<AudioVoice::State>> voices;
    double block_ms = 0; // when the device took its last block
    const double* virtual_ms = nullptr;
    PlatformAudio device; // the last member: its thread ends first

    double now_ms() const {
        if (virtual_ms) return *virtual_ms;
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
};

#ifndef BRWSR_KRNL
#define LOCK_OUTPUT(impl) const std::lock_guard<std::mutex> lock((impl).mu)
#else
#define LOCK_OUTPUT(impl) (void)0
#endif

AudioOutput::AudioOutput() : _impl(std::make_unique<Impl>()) {}
AudioOutput::~AudioOutput() { _impl->device.close(); }

std::shared_ptr<AudioOutput> AudioOutput::open() {
    std::shared_ptr<AudioOutput> out(new AudioOutput);
    AudioOutput* const self = out.get();
    if (!self->_impl->device.open(kRate, [self](float* stereo, size_t frames) { self->mix(stereo, frames); })) return nullptr;
    return out;
}

std::shared_ptr<AudioOutput> AudioOutput::virtual_one(double& now_ms) {
    std::shared_ptr<AudioOutput> out(new AudioOutput);
    out->_impl->virtual_ms = &now_ms;
    return out;
}

std::unique_ptr<AudioVoice> AudioOutput::new_voice() {
    auto state = std::make_shared<AudioVoice::State>();
    LOCK_OUTPUT(*_impl);
    _impl->voices.push_back(state);
    return std::unique_ptr<AudioVoice>(new AudioVoice(shared_from_this(), std::move(state)));
}

void AudioOutput::mix(float* stereo, size_t frames) {
    std::fill(stereo, stereo + frames * 2, 0.0f);
    LOCK_OUTPUT(*_impl);
    _impl->block_ms = _impl->now_ms();
    for (const auto& voice : _impl->voices) voice->given = voice->track.mix(stereo, frames);
    for (size_t i = 0; i < frames * 2; ++i) stereo[i] = std::clamp(stereo[i], -1.0f, 1.0f);
}

AudioVoice::AudioVoice(std::shared_ptr<AudioOutput> out, std::shared_ptr<State> state) : _out(std::move(out)), _state(std::move(state)) {}

AudioVoice::~AudioVoice() {
    LOCK_OUTPUT(*_out->_impl);
    auto& voices = _out->_impl->voices;
    voices.erase(std::remove(voices.begin(), voices.end(), _state), voices.end());
}

void AudioVoice::push(const float* stereo, size_t frames) {
    LOCK_OUTPUT(*_out->_impl);
    _state->track.push(stereo, frames);
}

void AudioVoice::push(const float* samples, size_t frames, uint32_t channels, uint32_t rate) {
    if (channels == 2 && rate == AudioOutput::kRate) return push(samples, frames);
    media::AudioFrame in;
    in.sample_rate = rate, in.channels = channels, in.frames = static_cast<uint32_t>(frames);
    in.samples.assign(samples, samples + frames * channels);
    if (!_state->resampler.is_for(rate, AudioOutput::kRate, 2)) _state->resampler.start(rate, AudioOutput::kRate, 2);
    _state->resampled.clear();
    _state->resampler.push(in, 1.0f, _state->resampled);
    push(_state->resampled.data(), _state->resampled.size() / 2);
}

void AudioVoice::set_gain(float gain) {
    LOCK_OUTPUT(*_out->_impl);
    _state->track.set_gain(gain);
}

void AudioVoice::clear() {
    LOCK_OUTPUT(*_out->_impl);
    _state->track.clear();
    _state->given = 0;
}

double AudioVoice::waiting() const {
    LOCK_OUTPUT(*_out->_impl);
    const double heard = (_out->_impl->now_ms() - _out->_impl->block_ms) * AudioOutput::kRate / 1000.0;
    return static_cast<double>(_state->track.waiting()) + std::max(0.0, static_cast<double>(_state->given) - heard);
}

} // namespace brwsr
