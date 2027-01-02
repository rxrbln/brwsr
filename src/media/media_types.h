// Media types and codecs that brwsr plays and records: one table for every question about them
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "media/types.h"

#include <string_view>

namespace brwsr {

// Answers of HTMLMediaElement.canPlayType(): "", "maybe" and "probably"
enum class MediaSupport { No, Maybe, Probably };

MediaSupport play_support(std::string_view mime);
bool mse_type_supported(std::string_view mime);
bool recorder_type_supported(std::string_view mime);

// True if frames of the codec come out as the specification wants them
bool decodes_video(media::CodecId codec);
// The video codec that the type names first, or that its container usually has
bool video_codec_of(std::string_view mime, media::CodecId& codec);

} // namespace brwsr
