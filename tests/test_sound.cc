// What is heard of players: without gaps and seams, mixed, in time
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/audio_output.h"
#include "media/encode.h"
#include "media/mux.h"
#include "media/player.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_sound_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;
constexpr double kTau = 6.283185307179586;

// A sound device that takes 1024 frames at a time, in a time of its own
struct Speaker {
    double now_ms = 1000, next_ms = 1000;
    std::shared_ptr<AudioOutput> out = AudioOutput::virtual_one(now_ms);
    std::vector<float> heard;

    void pass(double ms) {
        const double end = now_ms + ms;
        for (; next_ms <= end; next_ms += 1024 * 1000.0 / AudioOutput::kRate) {
            now_ms = next_ms;
            const size_t at = heard.size();
            heard.resize(at + 2048);
            out->mix(&heard[at], 1024);
        }
        now_ms = end;
    }
    size_t begin() const { // the first frame that sounds
        size_t i = 0;
        while (i < heard.size() && std::fabs(heard[i]) < 1e-6f) ++i;
        return i / 2;
    }
};

// The thread of the page: most rounds are short, some last for up to 400 ms
void play(MediaElementPlayer& p, Speaker& s, double seconds, AudioOutput* out) {
    static constexpr int kRounds[] = {16, 17, 5, 40, 16, 120, 16, 33, 400, 16, 16, 250, 8};
    bool update = false, ended = false;
    double left = seconds * 1000;
    for (size_t i = 0; left > 0; ++i) {
        const double ms = std::min(left, static_cast<double>(kRounds[i % std::size(kRounds)]));
        s.pass(ms);
        p.tick(ms / 1000, out, nullptr, update, ended);
        left -= ms;
    }
}

std::vector<float> tones(double seconds, uint32_t rate, double left_hz, double right_hz, float level) {
    std::vector<float> pcm(static_cast<size_t>(seconds * rate) * 2);
    for (size_t i = 0; i < pcm.size() / 2; ++i) {
        pcm[i * 2] = level * static_cast<float>(std::sin(kTau * left_hz * static_cast<double>(i) / rate + 0.5));
        pcm[i * 2 + 1] = level * static_cast<float>(std::sin(kTau * right_hz * static_cast<double>(i) / rate + 0.5));
    }
    return pcm;
}

std::vector<uint8_t> wav(const std::vector<float>& pcm, uint32_t rate) {
    std::vector<uint8_t> w;
    const auto num = [&](uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) w.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    const auto text = [&](const char* t) { w.insert(w.end(), t, t + 4); };
    const uint32_t bytes = static_cast<uint32_t>(pcm.size() * 2);
    text("RIFF"), num(36 + bytes, 4), text("WAVE"), text("fmt "), num(16, 4), num(1, 2), num(2, 2), num(rate, 4), num(rate * 4, 4), num(4, 2), num(16, 2);
    text("data"), num(bytes, 4);
    for (const float v : pcm) num(static_cast<uint16_t>(static_cast<int16_t>(std::lround(v * 32767))), 2);
    return w;
}

// The largest difference of what was heard from `want`, which begins at frame `at` of it
double worst(const std::vector<float>& heard, size_t at, const std::vector<float>& want, size_t from, size_t frames) {
    double most = 0;
    size_t first = 0;
    for (size_t i = from * 2; i < (from + frames) * 2; ++i) {
        most = std::max(most, i < want.size() && at * 2 + i < heard.size() ? std::fabs(static_cast<double>(heard[at * 2 + i]) - want[i]) : 9.0);
        if (!first && most > 0.01) first = i / 2;
    }
    if (first) std::fprintf(stderr, "other sound from frame %zu on\n", first);
    return most;
}

void check_below(double value, double limit, const char* what) {
    if (!(value < limit)) std::fprintf(stderr, "%s: %g\n", what, value);
    CHECK(value < limit);
}

// The pitch by the crossings of zero, of the left side
double pitch(const std::vector<float>& heard, size_t from, size_t frames) {
    int n = 0;
    size_t first = 0, last = 0;
    for (size_t i = from + 1; i < from + frames && i * 2 < heard.size(); ++i)
        if (heard[(i - 1) * 2] < 0 && heard[i * 2] >= 0) (n++ ? last : first) = i;
    return n > 1 ? (n - 1) * static_cast<double>(AudioOutput::kRate) / static_cast<double>(last - first) : 0;
}

void test_sound_has_no_gaps() {
    for (const uint32_t rate : {48000u, 44100u}) {
        const auto file = wav(tones(8, rate, 440, 660, 0.4f), rate);
        Speaker s;
        MediaElementPlayer p;
        CHECK(p.load_bytes(file.data(), file.size(), nullptr));
        p.play();
        play(p, s, 6, s.out.get());
        const auto want = tones(8, AudioOutput::kRate, 440, 660, 0.4f);
        const size_t at = s.begin();
        // The first block of the device ramps nothing; the resampler needs its first frames
        check_below(worst(s.heard, at, want, 100, AudioOutput::kRate * 5), 2e-3, "sound of a file");
        // The time is that of what is heard: the device has it at most a block longer
        const double heard_sec = static_cast<double>(s.heard.size() / 2 - at) / AudioOutput::kRate;
        check_below(std::fabs(p.current_time - heard_sec), 0.05, "time of a file");
    }
}

void test_sounds_are_mixed() {
    const auto a = wav(tones(4, 48000, 440, 660, 0.3f), 48000), b = wav(tones(4, 48000, 1000, 250, 0.3f), 48000), c = wav(tones(4, 48000, 3000, 3000, 0.9f), 48000);
    Speaker s;
    MediaElementPlayer pa, pb, silent;
    CHECK(pa.load_bytes(a.data(), a.size(), nullptr) && pb.load_bytes(b.data(), b.size(), nullptr) && silent.load_bytes(c.data(), c.size(), nullptr));
    silent.muted = true;
    bool update = false, ended = false;
    for (MediaElementPlayer* p : {&pa, &pb, &silent}) p->play(), p->tick(0, s.out.get(), nullptr, update, ended);
    for (int i = 0; i < 100; ++i) {
        s.pass(20);
        for (MediaElementPlayer* p : {&pa, &pb, &silent}) p->tick(0.02, s.out.get(), nullptr, update, ended);
    }
    auto want = tones(4, 48000, 440, 660, 0.3f);
    const auto other = tones(4, 48000, 1000, 250, 0.3f);
    for (size_t i = 0; i < want.size(); ++i) want[i] += other[i];
    // The volume of a muted one goes down within the first block
    check_below(worst(s.heard, 0, want, 1024, 48000), 1e-3, "two sounds and a muted one");
}

void test_sound_stops_and_goes_on() {
    const auto file = wav(tones(8, 48000, 440, 660, 0.4f), 48000);
    Speaker s;
    MediaElementPlayer p;
    CHECK(p.load_bytes(file.data(), file.size(), nullptr));
    p.play();
    play(p, s, 1.5, s.out.get());
    p.pause();
    const double stopped = p.current_time;
    const size_t end = s.heard.size();
    play(p, s, 1, s.out.get());
    CHECK(p.current_time == stopped);
    CHECK(std::all_of(s.heard.begin() + static_cast<std::ptrdiff_t>(end), s.heard.end(), [](float v) { return v == 0; }));
    p.play();
    const size_t again = s.heard.size() / 2;
    play(p, s, 2, s.out.get());
    size_t at = again;
    while (at * 2 < s.heard.size() && s.heard[at * 2] == 0 && s.heard[at * 2 + 1] == 0) ++at;
    const auto want = tones(8, 48000, 440, 660, 0.4f);
    const size_t place = static_cast<size_t>(stopped * 48000);
    double best = 9;
    for (size_t d = place > 3 ? place - 3 : 0; d <= place + 3; ++d) {
        const std::vector<float> rest(want.begin() + static_cast<std::ptrdiff_t>(d * 2), want.end());
        best = std::min(best, worst(s.heard, at, rest, 0, 48000));
    }
    check_below(best, 1e-3, "sound after a pause");
}

void test_speed_keeps_the_pitch() {
    for (const float speed : {0.5f, 1.25f, 2.0f}) {
        const auto file = wav(tones(12, 48000, 440, 660, 0.4f), 48000);
        Speaker s;
        MediaElementPlayer p;
        CHECK(p.load_bytes(file.data(), file.size(), nullptr));
        p.playback_rate = speed;
        p.play();
        play(p, s, 4, s.out.get());
        const size_t at = s.begin();
        check_below(std::fabs(pitch(s.heard, at + 4800, 3 * 48000) - 440), 3, "pitch of another speed");
        check_below(std::fabs(p.current_time - 4.0 * static_cast<double>(speed)), 0.15, "time of another speed");
        // As loud as it was: pieces that do not fit cancel each other
        double most = 0, least = 9;
        for (size_t i = at + 4800; i + 480 < at + 3 * 48000; i += 480) {
            float peak = 0;
            for (size_t k = i; k < i + 480; ++k) peak = std::max(peak, std::fabs(s.heard[k * 2]));
            most = std::max<double>(most, peak), least = std::min<double>(least, peak);
        }
        check_below(most, 0.42, "loudest piece");
        CHECK(least > 0.3);
    }
}

// A stream that comes in pieces sounds as in one piece, also when its rate is not that of the output
void test_pieces_have_no_seams() {
    for (const uint32_t rate : {48000u, 44100u}) {
        media::AacAudioEncoder enc;
        media::AudioEncoderConfig cfg{};
        cfg.sample_rate = rate, cfg.channels = 2, cfg.bitrate_kbps = 128;
        CHECK(enc.open(cfg));
        const auto pcm = tones(5, rate, 440, 660, 0.4f);
        media::Mp4Muxer mux;
        const uint32_t n = media::AacAudioEncoder::kFrameSamples;
        const uint32_t track = mux.add_audio_track(media::CodecId::Aac, rate, 2, enc.extradata(), n);
        std::vector<std::vector<uint8_t>> pieces(1);
        mux.write_init_to(pieces[0]);
        const size_t packets = pcm.size() / 2 / n;
        for (size_t i = 0; i < packets; ++i) {
            media::Packet pkt;
            const auto us = [&](size_t k) { return static_cast<int64_t>(k * n * 1000000 / rate); };
            CHECK(enc.encode(&pcm[i * n * 2], n, us(i), pkt, false));
            CHECK(mux.add_sample(track, pkt.data.data(), pkt.data.size(), us(i), us(i), us(i + 1) - us(i), true));
            if (i % 37 == 36 || i + 1 == packets) {
                pieces.emplace_back();
                CHECK(mux.flush_fragment_to(pieces.back()));
            }
        }
        const auto listen = [&](bool at_once) {
            Speaker s;
            MediaElementPlayer p;
            p.set_mse_mode(true);
            const auto append = [&](const std::vector<uint8_t>& piece) { p.append_bytes(piece.data(), piece.size(), nullptr, "audio/mp4; codecs=\"mp4a.40.2\""); };
            append(pieces[0]);
            for (size_t i = 1; i < pieces.size(); ++i) {
                append(pieces[i]);
                if (i == 1) p.play();
                if (!at_once) play(p, s, 0.5, s.out.get());
            }
            play(p, s, 3, s.out.get());
            return std::vector<float>(s.heard.begin() + static_cast<std::ptrdiff_t>(s.begin() * 2), s.heard.end());
        };
        const auto whole = listen(true), parts = listen(false);
        check_below(worst(parts, 0, whole, 0, AudioOutput::kRate * 2), 1e-6, "sound in pieces");
    }
}

// MSE, 3.15.3 and HTMLMediaElement.buffered: the packets that are there count, not the length that the stream or the page names
void test_buffered_is_what_is_there() {
    constexpr uint32_t rate = 48000, n = media::AacAudioEncoder::kFrameSamples;
    constexpr char kMime[] = "audio/mp4; codecs=\"mp4a.40.2\"";
    media::AacAudioEncoder enc;
    media::AudioEncoderConfig cfg{};
    cfg.sample_rate = rate, cfg.channels = 2, cfg.bitrate_kbps = 128;
    CHECK(enc.open(cfg));
    const auto pcm = tones(4, rate, 440, 660, 0.4f);
    media::Mp4Muxer mux;
    const uint32_t track = mux.add_audio_track(media::CodecId::Aac, rate, 2, enc.extradata(), n);
    std::vector<std::vector<uint8_t>> pieces(1);
    mux.write_init_to(pieces[0]);
    const auto us = [&](size_t k) { return static_cast<int64_t>(k * n * 1000000 / rate); };
    constexpr size_t kPackets = 40;
    for (size_t i = 0; i < 4 * kPackets; ++i) {
        media::Packet pkt;
        CHECK(enc.encode(&pcm[i * n * 2], n, us(i), pkt, false));
        CHECK(mux.add_sample(track, pkt.data.data(), pkt.data.size(), us(i), us(i), us(i + 1) - us(i), true));
        if (i % kPackets == kPackets - 1) {
            pieces.emplace_back();
            CHECK(mux.flush_fragment_to(pieces.back()));
        }
    }
    MediaElementPlayer p;
    p.set_mse_mode(true);
    p.set_mse_duration(20);
    const auto append = [&](const uint8_t* data, size_t size) { p.append_bytes(data, size, nullptr, kMime); };
    const auto is = [&](std::vector<std::pair<size_t, size_t>> packets) {
        const auto got = p.buffered_ranges(kMime);
        bool same = got.size() == packets.size();
        for (size_t i = 0; same && i < got.size(); ++i)
            same = std::fabs(got[i].start - static_cast<double>(us(packets[i].first)) * 1e-6) < 1e-3 &&
                   std::fabs(got[i].end - static_cast<double>(us(packets[i].second)) * 1e-6) < 1e-3;
        if (!same)
            for (const auto& r : got) std::printf("buffered %.3f to %.3f\n", r.start, r.end);
        return same;
    };
    append(pieces[0].data(), pieces[0].size());
    CHECK(is({}));
    append(pieces[1].data(), pieces[1].size());
    CHECK(is({{0, kPackets}}));
    append(pieces[3].data(), pieces[3].size());
    CHECK(is({{0, kPackets}, {2 * kPackets, 3 * kPackets}}));
    append(pieces[4].data(), pieces[4].size() / 2);
    const auto half = p.buffered_ranges(kMime);
    CHECK(half.size() == 2 && half[1].end < static_cast<double>(us(4 * kPackets)) * 1e-6 - 0.1);
    append(pieces[4].data() + pieces[4].size() / 2, pieces[4].size() - pieces[4].size() / 2);
    CHECK(is({{0, kPackets}, {2 * kPackets, 4 * kPackets}}));
    CHECK(p.duration == 20);

    using Ranges = std::vector<TimeRange>;
    const auto both = MseRegistry::common_ranges(Ranges{{0, 2}, {3, 5}}, Ranges{{1, 4}, {4.5, 9}});
    CHECK(both.size() == 3 && both[0].start == 1 && both[0].end == 2 && both[1].start == 3 && both[1].end == 4 && both[2].start == 4.5 && both[2].end == 5);
}

} // namespace

void run_sound_tests() {
    test_buffered_is_what_is_there();
    test_sound_has_no_gaps();
    test_sounds_are_mixed();
    test_sound_stops_and_goes_on();
    test_speed_keeps_the_pitch();
    test_pieces_have_no_seams();
}
