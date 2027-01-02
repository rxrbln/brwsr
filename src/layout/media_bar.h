// Where the built-in controls of <video> and <audio> are, for drawing and for the pointer
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"

#include <algorithm>

namespace brwsr {

struct MediaBar {
    static constexpr float kHeight = 34.0f, kButton = 34.0f;
    Rect bar, play, track, mute, full; // `track` from its first to its last moment; `full` only of a video with room for it

    MediaBar(const Rect& box, bool video) {
        const float h = video ? std::min(kHeight, box.h) : box.h, y = box.y + box.h - h, right = box.x + box.w;
        const float buttons = video && box.w >= 120.0f ? 2.0f * kButton : kButton;
        bar = {box.x, y, box.w, h};
        play = {box.x, y, kButton, h};
        mute = {right - buttons, y, kButton, h};
        if (buttons > kButton) full = {right - kButton, y, kButton, h};
        track = {box.x + kButton + 2.0f, y, std::max(16.0f, box.w - kButton - buttons - 4.0f), h};
    }
    bool on(const Rect& r, float x, float y) const { return r.w > 0.0f && x >= r.x && x < r.x + r.w && y >= r.y && y <= r.y + r.h; }
    float moment(float x) const { return std::clamp((x - track.x) / track.w, 0.0f, 1.0f); } // 0 to 1
};

} // namespace brwsr
