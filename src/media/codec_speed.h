// How fast the video decoders and the encoder are on this machine, for navigator.mediaCapabilities
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "media/types.h"

#include <string_view>

namespace brwsr {

// What a codec needs: nanoseconds for each pixel and for each bit. Zero for both if there is none
struct CodecCost { double pixel = 0, bit = 0; };

// What is asked for: a video to decode, or one to record (always H.264)
struct VideoWork {
    media::CodecId codec{};
    bool recorded = false;
    bool valid = false; // the type has a video that we know
};
VideoWork video_work(std::string_view mime, bool recorded);

const CodecCost* known_cost(const VideoWork& work); // null until it was measured
CodecCost measure_cost(const VideoWork& work);      // once in a process; takes some milliseconds, not for the thread of a page

// Whether one thread does a video of this size and rate as fast as it plays; MediaElementPlayer decodes each in a thread of the pool
bool runs_smoothly(const CodecCost& cost, double pixels_per_second, double bits_per_second);

} // namespace brwsr
