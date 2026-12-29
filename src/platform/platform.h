// Thin OS platform abstraction for Linux host and krnl wm-srv/libGL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace brwsr {

enum class EventType : uint8_t {
    Quit,
    Resize,
    MouseMove,
    MouseDown,
    MouseUp,
    MouseWheel,
    KeyDown,
    TextInput,
};

enum class KeyCode : uint16_t {
    Unknown = 0,
    Backspace,
    Return,
    Escape,
    Tab,
    Up,
    Down,
    Left,
    Right,
    PageUp,
    PageDown,
    Home,
    End,
    F5,
    CharL,
};

struct InputEvent {
    EventType type = EventType::Quit;
    int       x = 0, y = 0;
    int       button = 0;  // 0=left, 1=right, 2=middle
    int       wheel_y = 0;
    KeyCode   key = KeyCode::Unknown;
    bool      ctrl = false;
    bool      alt = false;
    std::string text;
};

class PlatformWindow {
public:
    PlatformWindow();
    ~PlatformWindow();

    PlatformWindow(const PlatformWindow&) = delete;
    PlatformWindow& operator=(const PlatformWindow&) = delete;

    bool create(const std::string& title, int width, int height, bool want_gl);
    void destroy();
    void set_title(const std::string& title);

    bool has_gl() const;
    int  width() const;
    int  height() const;

    void poll_events(std::vector<InputEvent>& out);
    void swap_gl();
    void present_rgba(const uint8_t* rgba, int w, int h);
    void sleep_ms(int ms);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
