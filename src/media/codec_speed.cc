// How fast the video decoders and the encoder are on this machine, for navigator.mediaCapabilities
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/codec_speed.h"

#include "core/url.h"
#include "media/encode.h"
#include "media/media.h"
#include "media/media_types.h"
#include "media/speed_clips.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {
namespace {

struct Clips { media::CodecId codec; std::string_view low, high; };
constexpr Clips kClips[] = {
    {media::CodecId::H264, clips::kH264Low, clips::kH264High},
    {media::CodecId::Vp9, clips::kVp9Low, clips::kVp9High},
    {media::CodecId::Mjpeg, clips::kMjpegLow, clips::kMjpegHigh},
};

struct Sample { double pixels = 0, bits = 0, ns = 0; };

// run() gives the pixels and bits of one run and the time it took. The fastest counts: other programs and the first use
// of the code only make it slower
template <typename Run>
Sample fastest(Run run) {
    Sample best = run();
    for (int i = 1; i < 5 && best.pixels > 0; ++i)
        if (const Sample s = run(); s.ns < best.ns) best = s;
    return best;
}

double ns_since(std::chrono::steady_clock::time_point start) {
    return std::max(1.0, static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
}

std::vector<uint8_t> bytes_of(std::string_view clip) {
    std::string type;
    std::vector<uint8_t> bytes;
    if (!decode_data_url("video/x;base64," + std::string(clip), type, bytes)) bytes.clear();
    return bytes;
}

Sample measure_decoder(std::string_view clip) {
    const std::vector<uint8_t> bytes = bytes_of(clip);
    return fastest([&] {
        Sample s;
        media::MediaPipeline pipe;
        if (!pipe.open(bytes.data(), bytes.size()) || !pipe.has_video_decoder()) return s;
        media::VideoFrame frame;
        bool got = false;
        const auto start = std::chrono::steady_clock::now();
        while (pipe.step(nullptr, nullptr, &frame, &got))
            if (got) s.pixels += static_cast<double>(frame.width) * frame.height;
        s.ns = ns_since(start);
        s.bits = static_cast<double>(bytes.size()) * 8;
        return s;
    });
}

Sample measure_encoder(std::string_view clip, uint8_t qp) {
    const std::vector<uint8_t> bytes = bytes_of(clip);
    media::MediaPipeline pipe;
    std::vector<media::VideoFrame> frames;
    if (!pipe.open(bytes.data(), bytes.size())) return {};
    bool got = false;
    for (media::VideoFrame frame; pipe.step(nullptr, nullptr, &frame, &got);)
        if (got && frame.valid()) frames.push_back(frame);
    if (frames.empty()) return {};
    return fastest([&] {
        Sample s;
        media::H264VideoEncoder encoder;
        if (!encoder.open({.width = frames[0].width, .height = frames[0].height, .fps = 30, .bitrate_kbps = 1500, .keyframe_interval = 60, .qp = qp})) return s;
        media::Packet packet;
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = 0; i < frames.size(); ++i) {
            if (!encoder.encode_rgba(frames[i].rgba.data(), 0, static_cast<int64_t>(i) * 33333, packet)) continue;
            s.pixels += static_cast<double>(frames[i].width) * frames[i].height;
            s.bits += static_cast<double>(packet.data.size()) * 8;
        }
        s.ns = ns_since(start);
        return s;
    });
}

// time = pixels * cost.pixel + bits * cost.bit, from two clips of which one has many bits for each pixel
CodecCost solve(const Sample& low, const Sample& high) {
    if (low.pixels <= 0 || high.pixels <= 0) return {};
    const double det = low.pixels * high.bits - high.pixels * low.bits;
    const double pixel = (low.ns * high.bits - high.ns * low.bits) / det, bit = (low.pixels * high.ns - high.pixels * low.ns) / det;
    if (pixel > 0 && bit >= 0) return {pixel, bit};
    return bit < 0 ? CodecCost{std::max(low.ns / low.pixels, high.ns / high.pixels), 0} : CodecCost{0, std::max(low.ns / low.bits, high.ns / high.bits)};
}

// One for each codec that is decoded, the last one is the encoder
struct Measured {
    std::atomic<bool> known{false};
    CodecCost cost;
#ifndef BRWSR_KRNL
    std::mutex mu;
#endif
};
Measured g_measured[std::size(kClips) + 1];

size_t place_of(const VideoWork& work) {
    size_t i = 0;
    while (i < std::size(kClips) && (work.recorded || kClips[i].codec != work.codec)) ++i;
    return work.recorded || i < std::size(kClips) ? i : std::size(g_measured);
}

} // namespace

VideoWork video_work(std::string_view mime, bool recorded) {
    VideoWork work{.codec = media::CodecId::H264, .recorded = recorded, .valid = recorded};
    if (!recorded) work.valid = video_codec_of(mime, work.codec);
    return work;
}

const CodecCost* known_cost(const VideoWork& work) {
    static constexpr CodecCost kNone;
    const size_t i = place_of(work);
    if (i == std::size(g_measured)) return &kNone;
    return g_measured[i].known.load(std::memory_order_acquire) ? &g_measured[i].cost : nullptr;
}

CodecCost measure_cost(const VideoWork& work) {
    if (const CodecCost* cost = known_cost(work)) return *cost;
    const size_t i = place_of(work);
    Measured& m = g_measured[i];
#ifndef BRWSR_KRNL
    const std::lock_guard<std::mutex> lock(m.mu);
#endif
    if (!m.known.load(std::memory_order_acquire)) {
        m.cost = work.recorded ? solve(measure_encoder(clips::kH264Low, 30), measure_encoder(clips::kH264High, 14))
                               : solve(measure_decoder(kClips[i].low), measure_decoder(kClips[i].high));
        m.known.store(true, std::memory_order_release);
    }
    return m.cost;
}

bool runs_smoothly(const CodecCost& cost, double pixels_per_second, double bits_per_second) {
    return (cost.pixel > 0 || cost.bit > 0) && pixels_per_second * cost.pixel + bits_per_second * cost.bit <= 1e9;
}

} // namespace brwsr
