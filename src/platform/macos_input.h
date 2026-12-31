// macOS input translation: AppKit event values to InputEvent, in plain C++
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

// platform_macos.mm only reads the values out of NSEvent and passes them here,
// so all decisions stay in C++ that any compiler builds.

#pragma once

#include "platform/platform.h"

#include <cstdint>
#include <string_view>

namespace brwsr::macos {

// NSEventModifierFlags bits
constexpr uint32_t kModCapsLock = 1u << 16;
constexpr uint32_t kModShift    = 1u << 17;
constexpr uint32_t kModControl  = 1u << 18;
constexpr uint32_t kModOption   = 1u << 19;
constexpr uint32_t kModCommand  = 1u << 20;

void set_modifiers(InputEvent& ie, uint32_t flags);

// NSEvent.pressedMouseButtons to the W3C MouseEvent.buttons mask
uint32_t buttons_mask(uint32_t pressed);

// NSEvent.buttonNumber to MouseEvent.button; a Control click is the secondary click of one-button devices
int mouse_button(int button_number, uint32_t flags);

// A key press or release: `typed` is NSEvent.characters, `bare` charactersIgnoringModifiers and
// `with_option` the characters with only Shift and Option applied (may be empty without Option).
void translate_key(InputEvent& ie, uint16_t virtual_key, uint32_t flags,
                   std::string_view typed, std::string_view bare, std::string_view with_option);

// flagsChanged: a modifier key went down or up. False for keys that are no modifiers.
bool translate_modifier_key(InputEvent& ie, uint16_t virtual_key, uint32_t flags);

// Committed text from the input system; controls and function keys arrive as keys instead
bool is_text(std::string_view utf8);

struct WheelState {
    float rest_x = 0.0f, rest_y = 0.0f; // fractions of accelerated mouse wheel notches
};

// scrollingDeltaX/Y of a scroll event. Precise deltas (trackpads, Magic Mouse) already follow the
// natural scrolling setting and include the system momentum, so they are distances in window px.
// False if the event moves nothing.
bool translate_wheel(InputEvent& ie, WheelState& state, bool precise, double delta_x, double delta_y);

} // namespace brwsr::macos
