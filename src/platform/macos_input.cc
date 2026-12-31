// macOS input translation: AppKit event values to InputEvent, in plain C++
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "platform/macos_input.h"

namespace brwsr::macos {

namespace {

// Virtual key codes of the Carbon HIToolbox (kVK_*), the same on every layout
enum : uint16_t {
    kVkReturn = 0x24, kVkTab = 0x30, kVkSpace = 0x31, kVkDelete = 0x33, kVkEscape = 0x35,
    kVkCommand = 0x37, kVkShift = 0x38, kVkCapsLock = 0x39, kVkOption = 0x3A, kVkControl = 0x3B,
    kVkRightCommand = 0x36, kVkRightShift = 0x3C, kVkRightOption = 0x3D, kVkRightControl = 0x3E,
    kVkKeypadPlus = 0x45, kVkKeypadEnter = 0x4C, kVkKeypadMinus = 0x4E, kVkKeypad0 = 0x52,
    kVkF5 = 0x60, kVkF11 = 0x67, kVkF12 = 0x6F,
    kVkHome = 0x73, kVkPageUp = 0x74, kVkForwardDelete = 0x75, kVkEnd = 0x77, kVkPageDown = 0x79,
    kVkLeft = 0x7B, kVkRight = 0x7C, kVkDown = 0x7D, kVkUp = 0x7E,
};

// The first code point of UTF-8 text, 0 for none
uint32_t first_code_point(std::string_view s) {
    if (s.empty()) return 0;
    const auto b = [&](size_t i) { return i < s.size() ? static_cast<uint32_t>(static_cast<unsigned char>(s[i])) : 0u; };
    const uint32_t c = b(0);
    if (c < 0x80) return c;
    if ((c & 0xE0) == 0xC0) return ((c & 0x1F) << 6) | (b(1) & 0x3F);
    if ((c & 0xF0) == 0xE0) return ((c & 0x0F) << 12) | ((b(1) & 0x3F) << 6) | (b(2) & 0x3F);
    return ((c & 0x07) << 18) | ((b(1) & 0x3F) << 12) | ((b(2) & 0x3F) << 6) | (b(3) & 0x3F);
}

// AppKit reports arrows and function keys as code points of the Unicode private use area
bool printable(uint32_t cp) { return cp >= 32 && cp != 127 && !(cp >= 0xF700 && cp <= 0xF8FF); }

bool special_key(uint16_t vk, InputEvent& ie) {
    struct Entry { uint16_t vk; KeyCode key; const char* name; const char* code; int dom; };
    static constexpr Entry table[] = {
        {kVkDelete,        KeyCode::Backspace, "Backspace",  "Backspace",  8},
        {kVkForwardDelete, KeyCode::Delete,    "Delete",     "Delete",     46},
        {kVkReturn,        KeyCode::Return,    "Enter",      "Enter",      13},
        {kVkKeypadEnter,   KeyCode::Return,    "Enter",      "Enter",      13},
        {kVkEscape,        KeyCode::Escape,    "Escape",     "Escape",     27},
        {kVkTab,           KeyCode::Tab,       "Tab",        "Tab",        9},
        {kVkSpace,         KeyCode::Space,     " ",          "Space",      32},
        {kVkUp,            KeyCode::Up,        "ArrowUp",    "ArrowUp",    38},
        {kVkDown,          KeyCode::Down,      "ArrowDown",  "ArrowDown",  40},
        {kVkLeft,          KeyCode::Left,      "ArrowLeft",  "ArrowLeft",  37},
        {kVkRight,         KeyCode::Right,     "ArrowRight", "ArrowRight", 39},
        {kVkPageUp,        KeyCode::PageUp,    "PageUp",     "PageUp",     33},
        {kVkPageDown,      KeyCode::PageDown,  "PageDown",   "PageDown",   34},
        {kVkHome,          KeyCode::Home,      "Home",       "Home",       36},
        {kVkEnd,           KeyCode::End,       "End",        "End",        35},
        {kVkF5,            KeyCode::F5,        "F5",         "F5",         116},
        {kVkF11,           KeyCode::F11,       "F11",        "F11",        122},
        {kVkF12,           KeyCode::F12,       "F12",        "F12",        123},
    };
    for (const Entry& e : table) {
        if (e.vk != vk) continue;
        ie.key = e.key;
        ie.key_name = e.name;
        ie.key_code = e.code;
        ie.dom_key_code = e.dom;
        return true;
    }
    return false;
}

} // namespace

void set_modifiers(InputEvent& ie, uint32_t flags) {
    ie.ctrl = (flags & kModControl) != 0;
    ie.shift = (flags & kModShift) != 0;
    ie.alt = (flags & kModOption) != 0;
    ie.meta = (flags & kModCommand) != 0;
}

uint32_t buttons_mask(uint32_t pressed) {
    // Bit 0 left, 1 right, 2 middle: the W3C order already
    return pressed & 7u;
}

int mouse_button(int button_number, uint32_t flags) {
    if (button_number == 0) return ((flags & kModControl) && !(flags & kModCommand)) ? 2 : 0;
    if (button_number == 1) return 2;
    if (button_number == 2) return 1;
    return 0;
}

void translate_key(InputEvent& ie, uint16_t vk, uint32_t flags,
                   std::string_view typed, std::string_view bare, std::string_view with_option) {
    set_modifiers(ie, flags);
    if (special_key(vk, ie)) return;

    // Shortcut keys go by the character of the current layout, as SDL does with its key symbols
    const uint32_t c = first_code_point(bare);
    const uint32_t lower = (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
    switch (lower) {
    case 'a': ie.key = KeyCode::CharA; break;
    case 'c': ie.key = KeyCode::CharC; break;
    case 'd': ie.key = KeyCode::CharD; break;
    case 'f': ie.key = KeyCode::CharF; break;
    case 'i': ie.key = KeyCode::CharI; break;
    case 'l': ie.key = KeyCode::CharL; break;
    case 'q': ie.key = KeyCode::CharQ; break;
    case 'r': ie.key = KeyCode::CharR; break;
    case 's': ie.key = KeyCode::CharS; break;
    case 't': ie.key = KeyCode::CharT; break;
    case 'v': ie.key = KeyCode::CharV; break;
    case 'w': ie.key = KeyCode::CharW; break;
    case 'x': ie.key = KeyCode::CharX; break;
    case '+':
    case '=': ie.key = KeyCode::Plus; ie.key_code = "Equal"; ie.dom_key_code = 187; break;
    case '-':
    case '_': ie.key = KeyCode::Minus; ie.key_code = "Minus"; ie.dom_key_code = 189; break;
    case '0':
    case ')': ie.key = KeyCode::Zero; ie.key_code = "Digit0"; ie.dom_key_code = 48; break;
    case '[':
    case '{': ie.key = KeyCode::BracketLeft; ie.key_code = "BracketLeft"; ie.dom_key_code = 219; break;
    case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9':
        ie.key = digit_key(static_cast<int>(lower - '0'));
        break;
    case ']':
    case '}': ie.key = KeyCode::BracketRight; ie.key_code = "BracketRight"; ie.dom_key_code = 221; break;
    default: break;
    }
    // Brackets need Option on many layouts (German: Option+5 and 6), so Command+Option+5 is Command+[ there
    if (ie.key == KeyCode::Unknown && (flags & kModOption)) {
        if (with_option == "[") ie.key = KeyCode::BracketLeft;
        else if (with_option == "]") ie.key = KeyCode::BracketRight;
    }
    if (vk == kVkKeypad0) ie.key = KeyCode::Zero;
    if (vk == kVkKeypadPlus) ie.key = KeyCode::Plus;
    if (vk == kVkKeypadMinus) ie.key = KeyCode::Minus;

    // KeyboardEvent.key is what the key types, Option included; with Command or Control the bare character
    const std::string_view name = (ie.meta || ie.ctrl) ? bare : typed;
    ie.key_name.assign(printable(first_code_point(name)) ? name : bare);
    if (lower >= 'a' && lower <= 'z') {
        ie.key_code = std::string("Key") + static_cast<char>(lower - 'a' + 'A');
        ie.dom_key_code = static_cast<int>(lower - 'a' + 'A');
    } else if (lower >= '0' && lower <= '9') {
        ie.key_code = std::string("Digit") + static_cast<char>(lower);
        ie.dom_key_code = static_cast<int>(lower);
    } else if (ie.dom_key_code == 0 && lower >= 32 && lower < 127) {
        ie.dom_key_code = static_cast<int>(lower);
    }
}

bool translate_modifier_key(InputEvent& ie, uint16_t vk, uint32_t flags) {
    struct Mod { uint16_t vk; uint32_t flag; const char* name; const char* code; int dom; };
    static constexpr Mod mods[] = {
        {kVkShift,        kModShift,    "Shift",    "ShiftLeft",    16},
        {kVkRightShift,   kModShift,    "Shift",    "ShiftRight",   16},
        {kVkControl,      kModControl,  "Control",  "ControlLeft",  17},
        {kVkRightControl, kModControl,  "Control",  "ControlRight", 17},
        {kVkOption,       kModOption,   "Alt",      "AltLeft",      18},
        {kVkRightOption,  kModOption,   "Alt",      "AltRight",     18},
        {kVkCommand,      kModCommand,  "Meta",     "MetaLeft",     91},
        {kVkRightCommand, kModCommand,  "Meta",     "MetaRight",    92},
        {kVkCapsLock,     kModCapsLock, "CapsLock", "CapsLock",     20},
    };
    for (const Mod& m : mods) {
        if (m.vk != vk) continue;
        ie.type = (flags & m.flag) ? EventType::KeyDown : EventType::KeyUp;
        set_modifiers(ie, flags);
        ie.key_name = m.name;
        ie.key_code = m.code;
        ie.dom_key_code = m.dom;
        return true;
    }
    return false;
}

bool is_text(std::string_view utf8) { return printable(first_code_point(utf8)); }

bool translate_wheel(InputEvent& ie, WheelState& state, bool precise, double delta_x, double delta_y) {
    ie.type = EventType::MouseWheel;
    if (precise) {
        // Positive AppKit deltas move the content right and down, which scrolls toward the start
        ie.wheel_precise = true;
        ie.wheel_px_x = -static_cast<float>(delta_x);
        ie.wheel_px_y = -static_cast<float>(delta_y);
        return ie.wheel_px_x != 0.0f || ie.wheel_px_y != 0.0f;
    }
    // Mouse wheels report accelerated fractions of notches: keep the rest for the next event.
    // SDL's convention: positive x is to the right, positive y up.
    const float dx = -static_cast<float>(delta_x) + state.rest_x;
    const float dy = static_cast<float>(delta_y) + state.rest_y;
    ie.wheel_x = static_cast<int>(dx);
    ie.wheel_y = static_cast<int>(dy);
    if (ie.wheel_x == 0 && dx != 0.0f && state.rest_x == 0.0f) ie.wheel_x = dx > 0.0f ? 1 : -1; // a first small step
    if (ie.wheel_y == 0 && dy != 0.0f && state.rest_y == 0.0f) ie.wheel_y = dy > 0.0f ? 1 : -1;
    state.rest_x = dx - static_cast<float>(ie.wheel_x);
    state.rest_y = dy - static_cast<float>(ie.wheel_y);
    return ie.wheel_x != 0 || ie.wheel_y != 0;
}

} // namespace brwsr::macos
