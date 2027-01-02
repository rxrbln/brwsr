// Thin OS platform abstraction for Linux host and krnl wm-srv/libGL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

enum class EventType : uint8_t {
    Quit,
    Resize,
    MouseMove,
    MouseDown,
    MouseUp,
    MouseWheel,
    TouchDown,
    TouchMove,
    TouchUp,
    TouchCancel,
    PinchZoom,
    KeyDown,
    KeyUp,
    TextInput,
    SmartZoom, // a two-finger double tap on a trackpad: zoom in on the point or back
};

enum class KeyCode : uint16_t {
    Unknown = 0,
    Backspace,
    Delete,
    Return,
    Escape,
    Tab,
    Space,
    Up,
    Down,
    Left,
    Right,
    PageUp,
    PageDown,
    Home,
    End,
    F5,
    F11,
    F12,
    CharA,
    CharC,
    CharD,
    CharF,
    CharI,
    CharL,
    CharQ,
    CharR,
    CharS,
    CharT,
    CharV,
    CharW,
    CharX,
    Plus,
    Minus,
    Zero,
    BracketLeft,
    BracketRight,
    Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9,
};

// The digit of Digit1..Digit9, 0 for other keys
inline int key_digit(KeyCode key) {
    return key >= KeyCode::Digit1 && key <= KeyCode::Digit9
        ? 1 + static_cast<int>(key) - static_cast<int>(KeyCode::Digit1) : 0;
}
inline KeyCode digit_key(int digit) {
    return static_cast<KeyCode>(static_cast<int>(KeyCode::Digit1) + digit - 1);
}

struct InputEvent {
    EventType type = EventType::Quit;
    int       x = 0, y = 0;
    int       button = 0;       // W3C MouseEvent.button: 0=left, 1=middle, 2=right
    uint8_t   clicks = 1;       // W3C MouseEvent.detail click count (1=single, 2=double, 3=triple)
    uint32_t  buttons_mask = 0; // W3C MouseEvent.buttons bitmask (1=left, 2=right, 4=middle)
    int       wheel_x = 0;
    int       wheel_y = 0;
    bool      wheel_precise = false; // a trackpad: wheel_px_x/y hold the distance instead of notches
    float     wheel_px_x = 0.0f, wheel_px_y = 0.0f; // window px to scroll, positive to the right and down
    int64_t   finger_id = 0;
    float     fx = 0.0f, fy = 0.0f; // subpixel touch / pinch focal coordinates in window px
    float     pinch_scale = 1.0f;   // relative zoom factor for PinchZoom
    uint64_t  timestamp_ms = 0;
    KeyCode   key = KeyCode::Unknown;
    bool      ctrl = false;
    bool      shift = false;
    bool      alt = false;
    bool      meta = false;
    bool      repeat = false;
    bool      from_touch = false;   // a mouse event made for a tap: its pointer events were sent already
    int       dom_key_code = 0; // legacy KeyboardEvent.keyCode / which
    std::string key_name;       // W3C KeyboardEvent.key (e.g. "Enter", "a", "ArrowDown")
    std::string key_code;       // W3C KeyboardEvent.code (e.g. "Enter", "KeyA", "ArrowDown")
    std::string text;

    // The modifier of browser shortcuts: Command on macOS, Control elsewhere
    bool primary() const {
#ifdef __APPLE__
        return meta;
#else
        return ctrl;
#endif
    }
    void set_primary(bool on) {
#ifdef __APPLE__
        meta = on;
#else
        ctrl = on;
#endif
    }
    // The modifier that moves the caret by words: Option on macOS, Control elsewhere
    bool by_word() const {
#ifdef __APPLE__
        return alt;
#else
        return ctrl;
#endif
    }
    // Distance to scroll in CSS px at a zoom: 96 px a notch, or what the fingers moved
    float wheel_dx(float zoom) const {
        return wheel_precise ? wheel_px_x / std::max(0.1f, zoom) : static_cast<float>(wheel_x) * 96.0f / std::max(0.25f, zoom);
    }
    float wheel_dy(float zoom) const {
        return wheel_precise ? wheel_px_y / std::max(0.1f, zoom) : -static_cast<float>(wheel_y) * 96.0f / std::max(0.25f, zoom);
    }
    // Zoom factor of a wheel with Ctrl held: a step a notch, or in proportion to the distance
    float wheel_zoom_factor() const {
        if (wheel_precise) return std::exp(-wheel_px_y * 0.01f);
        return wheel_y > 0 ? 1.15f : 1.0f / 1.15f;
    }
    // Ctrl-Q (Cmd-Q on macOS) closes the window; AltGr-Q writes @
    bool quits() const { return type == EventType::KeyDown && key == KeyCode::CharQ && primary() && !alt && !repeat; }
};

using PlatformEvent = InputEvent;

class PlatformWindow {
public:
    PlatformWindow();
    ~PlatformWindow();

    PlatformWindow(const PlatformWindow&) = delete;
    PlatformWindow& operator=(const PlatformWindow&) = delete;

    bool create(const std::string& title, int width, int height, bool want_gl);
    void destroy();
    void set_title(const std::string& title);
    void set_cursor(std::string_view name); // a keyword of the CSS property
    void set_fullscreen(bool fullscreen);
    bool is_fullscreen() const;

    bool has_gl() const;
#ifdef BRWSR_HAS_METAL
    // CAMetalLayer of a window created with want_gpu, or null.
    void* metal_layer() const;
#endif
    bool has_vsync() const;
    int  width() const;
    int  height() const;
    float backing_scale() const; // device pixels per window px (2 on Retina)

    void poll_events(std::vector<InputEvent>& out);
    void wait_events(std::vector<InputEvent>& out, int timeout_ms);
    static void wake_event_loop();
    void swap_gl();
    void present_rgba(const uint8_t* rgba, int w, int h);
    // Returns at the next refresh of the display where a GPU present does not wait for it (the macOS display link)
    void wait_vsync();
    void sleep_ms(int ms);

    static std::string get_clipboard_text();
    static void set_clipboard_text(std::string_view text);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

class PlatformAudio {
public:
    PlatformAudio();
    ~PlatformAudio();

    PlatformAudio(const PlatformAudio&) = delete;
    PlatformAudio& operator=(const PlatformAudio&) = delete;

    using Fill = std::function<void(float* stereo, size_t frames)>; // from the thread of the device
    bool open(uint32_t sample_rate, Fill fill);
    void close(); // fill is not called after it

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
