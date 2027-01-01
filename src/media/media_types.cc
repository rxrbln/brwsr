// Media types and codecs that brwsr plays and records: one table for every question about them
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/media_types.h"

#include "core/str.h"

#include <string>
#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {
namespace {

using media::CodecId;

// A codec stays off until its decoder gives the frames of the reference decoder
struct Decoder { CodecId id; bool video; bool good; };
constexpr Decoder kDecoders[] = {
    {CodecId::H264, true, true},   {CodecId::Mjpeg, true, true}, {CodecId::Jpeg, true, true},
    {CodecId::Vp8, true, false},   // key frames only
    {CodecId::Vp9, true, true},
    {CodecId::Av1, true, false},   // no inter frames
    {CodecId::Aac, false, true},   {CodecId::Opus, false, true}, {CodecId::Flac, false, true},
    {CodecId::Mp3, false, true},   {CodecId::PcmS16LE, false, true},
};

// Estimate software decode cost separately for each decoder. The async
// decoder and the page thread can update and query this concurrently.
struct DecodeCost {
    double seconds_per_pixel = 0;
    unsigned samples = 0;
    uint32_t width = 0, height = 0;
    double interval = 0, drop_rate = 0;
    unsigned outcomes = 0;
};
DecodeCost costs[sizeof(kDecoders) / sizeof(kDecoders[0])];
#ifndef BRWSR_KRNL
std::mutex costs_mutex;
#endif

struct CodecName { std::string_view name; bool prefix; CodecId id; };
constexpr CodecName kNames[] = {
    {"avc1", false, CodecId::H264},   {"avc3", false, CodecId::H264},  {"h264", false, CodecId::H264},
    {"vp8", false, CodecId::Vp8},     {"vp08.", true, CodecId::Vp8},   {"vp9", false, CodecId::Vp9},
    {"vp09.", true, CodecId::Vp9},    {"av01.", true, CodecId::Av1},   {"mjpeg", false, CodecId::Mjpeg},
    {"mp4a", false, CodecId::Aac},    {"mp4a.40.", true, CodecId::Aac}, {"mp4a.67", false, CodecId::Aac},
    {"aac", false, CodecId::Aac},     {"mp4a.69", false, CodecId::Mp3}, {"mp4a.6b", false, CodecId::Mp3},
    {"mp3", false, CodecId::Mp3},     {"opus", false, CodecId::Opus},  {"flac", false, CodecId::Flac},
    {"pcm", false, CodecId::PcmS16LE}, {"1", false, CodecId::PcmS16LE},
};

enum : unsigned { Play = 1, Mse = 2, Record = 4 };

// `usual`: what is inside when the type names no codecs. The type alone is enough if `sure`.
struct Container { std::string_view type; unsigned uses; bool sure; CodecId usual[3]; };
constexpr Container kContainers[] = {
    {"video/mp4", Play | Mse | Record, false, {CodecId::H264}},
    {"audio/mp4", Play | Mse | Record, false, {CodecId::Aac}},
    {"audio/x-m4a", Play, false, {CodecId::Aac}},
    {"video/webm", Play | Mse | Record, false, {CodecId::Vp8, CodecId::Vp9, CodecId::Av1}},
    {"audio/webm", Play | Mse | Record, false, {CodecId::Opus}},
    {"video/ogg", Play | Mse, false, {CodecId::Theora}},
    {"audio/ogg", Play | Mse, false, {CodecId::Opus}},
    {"audio/mpeg", Play | Mse, false, {CodecId::Mp3}},
    {"audio/mp3", Play | Mse, false, {CodecId::Mp3}},
    {"audio/aac", Play | Mse, false, {CodecId::Aac}},
    {"audio/aacp", Play | Mse, false, {CodecId::Aac}},
    {"audio/wav", Play | Mse, true, {CodecId::PcmS16LE}},
    {"audio/wave", Play | Mse, true, {CodecId::PcmS16LE}},
    {"audio/x-wav", Play | Mse, true, {CodecId::PcmS16LE}},
    {"audio/flac", Play | Mse, true, {CodecId::Flac}},
    {"audio/x-flac", Play | Mse, true, {CodecId::Flac}},
    {"video/x-mjpeg", Play | Mse, false, {CodecId::Mjpeg}},
    {"multipart/x-mixed-replace", Play, false, {CodecId::Mjpeg}},
};

bool decodes(CodecId id) {
    for (const Decoder& d : kDecoders)
        if (d.id == id) return d.good;
    return false;
}

// RFC 6381: avc1.PPCCLL, of which Baseline, Main, Extended and High have 8 bits and 4:2:0
bool codec_of(std::string_view name, CodecId& id) {
    if (name.starts_with("avc1.") || name.starts_with("avc3.")) {
        const std::string_view profile = name.substr(5, 2);
        id = CodecId::H264;
        return profile == "42" || profile == "4d" || profile == "58" || profile == "64";
    }
    for (const CodecName& c : kNames) {
        if (c.prefix ? name.starts_with(c.name) : name == c.name) {
            id = c.id;
            return true;
        }
    }
    return false;
}

struct MediaType { const Container* container = nullptr; bool has_codecs = false; std::string codecs; };

MediaType parse_media_type(std::string_view mime) {
    MediaType out;
    const std::string low = ascii_lower(trim_view(mime));
    const size_t semi = low.find(';');
    const std::string_view essence = trim_view(std::string_view(low).substr(0, semi));
    for (const Container& c : kContainers)
        if (c.type == essence) out.container = &c;
    if (!out.container || semi == std::string::npos) return out;
    std::string_view params = std::string_view(low).substr(semi + 1);
    const size_t at = params.find("codecs=");
    if (at == std::string_view::npos) return out;
    std::string_view v = trim_view(params.substr(at + 7));
    if (!v.empty() && (v.front() == '"' || v.front() == '\'')) {
        const char q = v.front();
        v.remove_prefix(1);
        v = v.substr(0, v.find(q));
    } else {
        v = v.substr(0, v.find(';'));
    }
    out.has_codecs = true;
    out.codecs = v;
    return out;
}

template <typename Ok>
bool all_codecs(std::string_view list, Ok ok) {
    while (true) {
        const size_t comma = list.find(',');
        CodecId id{};
        if (!codec_of(trim_view(list.substr(0, comma)), id) || !ok(id)) return false;
        if (comma == std::string_view::npos) return true;
        list.remove_prefix(comma + 1);
    }
}

MediaSupport decode_support(std::string_view mime, unsigned use) {
    const MediaType t = parse_media_type(mime);
    if (!t.container || !(t.container->uses & use)) return MediaSupport::No;
    if (t.has_codecs) return all_codecs(t.codecs, decodes) ? MediaSupport::Probably : MediaSupport::No;
    for (const CodecId id : t.container->usual)
        if (decodes(id)) return t.container->sure ? MediaSupport::Probably : MediaSupport::Maybe;
    return MediaSupport::No;
}

} // namespace

MediaSupport play_support(std::string_view mime) { return decode_support(mime, Play); }

bool mse_type_supported(std::string_view mime) { return decode_support(mime, Mse) != MediaSupport::No; }

// The encoders of BrowserMediaSession::record_chunk(): H.264 with Opus in WebM and with AAC in MP4
bool recorder_type_supported(std::string_view mime) {
    if (trim_view(mime).empty()) return true;
    const MediaType t = parse_media_type(mime);
    if (!t.container || !(t.container->uses & Record)) return false;
    const CodecId audio = t.container->type.ends_with("webm") ? CodecId::Opus : CodecId::Aac;
    const bool video = t.container->type.starts_with("video/");
    return !t.has_codecs ||
           all_codecs(t.codecs, [&](CodecId id) { return id == audio || (video && id == CodecId::H264); });
}

void note_video_decode(CodecId codec, uint32_t width, uint32_t height, double seconds) {
    if (!width || !height || !(seconds > 0)) return;
    for (const auto& d : kDecoders) {
        if (d.id != codec || !d.video) continue;
#ifndef BRWSR_KRNL
        std::lock_guard lock(costs_mutex);
#endif
        auto& cost = costs[&d - kDecoders];
        if (cost.samples < 32) ++cost.samples;
        cost.seconds_per_pixel += (seconds / width / height - cost.seconds_per_pixel) / cost.samples;
        return;
    }
}

void note_video_presentation(CodecId codec, uint32_t width, uint32_t height, double interval, bool dropped) {
    if (!(interval > 0 && interval < 1)) return;
    for (const auto& d : kDecoders) {
        if (d.id != codec || !d.video) continue;
#ifndef BRWSR_KRNL
        std::lock_guard lock(costs_mutex);
#endif
        auto& cost = costs[&d - kDecoders];
        if (width != cost.width || height != cost.height) {
            cost.width = width;
            cost.height = height;
            cost.outcomes = 0;
        }
        if (cost.outcomes < 120) ++cost.outcomes;
        cost.interval += (interval - cost.interval) / cost.outcomes;
        cost.drop_rate += (double(dropped) - cost.drop_rate) / cost.outcomes;
        return;
    }
}

bool smooth_video_decode(std::string_view mime, double width, double height, double fps) {
    const auto t = parse_media_type(mime);
    if (!t.container || !(width > 0 && height > 0 && fps > 0)) return false;
    CodecId codec{};
    if (t.has_codecs) {
        if (!codec_of(trim_view(t.codecs), codec)) return false;
    } else {
        for (auto id : t.container->usual)
            if (decodes_video(id)) { codec = id; break; }
    }
    for (const auto& d : kDecoders) {
        if (d.id != codec || !d.video || !d.good) continue;
#ifndef BRWSR_KRNL
        std::lock_guard lock(costs_mutex);
#endif
        const auto& cost = costs[&d - kDecoders];
        // Decode time misses compositing and scheduling delays. For a matching
        // resolution and cadence, also require at least 95% of frames to make it.
        if (width == cost.width && height == cost.height && cost.outcomes >= 60 &&
            fps * cost.interval >= 0.95 && fps * cost.interval <= 1.05 && cost.drop_rate > 0.05)
            return false;
        // Wait for a few frames and reserve 20% of the budget for presentation.
        return cost.samples >= 8 && cost.seconds_per_pixel * width * height * fps <= 0.8;
    }
    return false;
}

bool decodes_video(CodecId codec) {
    for (const Decoder& d : kDecoders)
        if (d.id == codec) return d.video && d.good;
    return codec >= CodecId::RawRgba8 && codec <= CodecId::RawYuy2;
}

} // namespace brwsr
