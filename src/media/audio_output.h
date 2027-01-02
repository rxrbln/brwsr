// The sound of all players and Web Audio contexts, mixed for the one output of the system
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace brwsr {

class AudioVoice;

class AudioOutput : public std::enable_shared_from_this<AudioOutput> {
public:
    static constexpr uint32_t kRate = 48000;

    static std::shared_ptr<AudioOutput> open();                    // of the system; null without a sound device
    static std::shared_ptr<AudioOutput> virtual_one(double& now_ms); // plays nothing: mix() and the time are the caller's
    ~AudioOutput();

    std::unique_ptr<AudioVoice> new_voice();
    void mix(float* stereo, size_t frames); // the next frames for the device

private:
    struct Impl;
    friend class AudioVoice;
    AudioOutput();
    std::unique_ptr<Impl> _impl;
};

// One source: its owner fills it ahead, the thread of the sound device plays it
class AudioVoice {
public:
    ~AudioVoice();
    AudioVoice(const AudioVoice&) = delete;
    AudioVoice& operator=(const AudioVoice&) = delete;

    void push(const float* stereo, size_t frames); // at the rate of the output
    void push(const float* samples, size_t frames, uint32_t channels, uint32_t rate);
    void set_gain(float gain); // also of what waits
    void clear();              // what waits is not played
    double waiting() const;    // frames that were pushed and can not be heard yet

private:
    friend class AudioOutput;
    struct State;
    AudioVoice(std::shared_ptr<AudioOutput> out, std::shared_ptr<State> state);
    std::shared_ptr<AudioOutput> _out;
    std::shared_ptr<State> _state;
};

} // namespace brwsr
