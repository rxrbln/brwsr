// Native krnl platform backend over wm-srv and libGL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "platform/platform.h"

#include "GL/gl.h"
#include "abi/wm.h"
#include "libc/unistd.h"

namespace brwsr {

struct PlatformWindow::Impl {
    int  w = 1024, h = 768;
    bool gl_ok = false;
};

PlatformWindow::PlatformWindow() : _impl(std::make_unique<Impl>()) {}
PlatformWindow::~PlatformWindow() { destroy(); }

bool PlatformWindow::create(const std::string& title, int width, int height, bool want_gl) {
    (void)title;
    (void)want_gl;
    _impl->w = width;
    _impl->h = height;
    if (!glCreateWindowContext(GL_TRUE, width, height)) {
        if (!glCreateContext()) return false;
    }
    _impl->gl_ok = true;
    return true;
}

void PlatformWindow::destroy() {
    _impl->gl_ok = false;
}

void PlatformWindow::set_title(const std::string&) {}

bool PlatformWindow::has_gl() const { return _impl->gl_ok; }
int  PlatformWindow::width() const { return _impl->w; }
int  PlatformWindow::height() const { return _impl->h; }

void PlatformWindow::poll_events(std::vector<InputEvent>& out) {
    abi::WmEvent ev{};
    while (glPollWmEvent(&ev, sizeof(ev)) == static_cast<int>(sizeof(ev))) {
        InputEvent ie;
        switch (static_cast<abi::WmEvType>(ev.type)) {
        case abi::WmEvType::kClose:
            ie.type = EventType::Quit;
            out.push_back(ie);
            break;
        case abi::WmEvType::kResize:
            _impl->w = ev.a;
            _impl->h = ev.b;
            ie.type = EventType::Resize;
            ie.x = ev.a;
            ie.y = ev.b;
            out.push_back(ie);
            break;
        case abi::WmEvType::kPointerMove:
            ie.type = EventType::MouseMove;
            ie.x = ev.a;
            ie.y = ev.b;
            out.push_back(ie);
            break;
        case abi::WmEvType::kPointerBtn:
            ie.type = ev.b ? EventType::MouseDown : EventType::MouseUp;
            ie.button = ev.a;
            ie.x = ev.c;
            ie.y = ev.d;
            out.push_back(ie);
            break;
        case abi::WmEvType::kKey:
            if (ev.b == 0) break; // key up
            ie.type = EventType::KeyDown;
            ie.ctrl = (ev.d & 2) != 0;
            ie.alt = (ev.d & 4) != 0;
            switch (ev.a) {
            case 1:  ie.key = KeyCode::Escape; break;
            case 11: ie.key = KeyCode::Zero; break;
            case 12: case 74: ie.key = KeyCode::Minus; break;
            case 13: case 78: ie.key = KeyCode::Plus; break;
            case 14: ie.key = KeyCode::Backspace; break;
            case 15: ie.key = KeyCode::Tab; break;
            case 28: ie.key = KeyCode::Return; break;
            case 63: ie.key = KeyCode::F5; break;
            case 71: ie.key = KeyCode::Home; break;
            case 72: ie.key = KeyCode::Up; break;
            case 73: ie.key = KeyCode::PageUp; break;
            case 75: ie.key = KeyCode::Left; break;
            case 77: ie.key = KeyCode::Right; break;
            case 79: ie.key = KeyCode::End; break;
            case 80: ie.key = KeyCode::Down; break;
            case 81: ie.key = KeyCode::PageDown; break;
            default: break;
            }
            out.push_back(ie);
            if (ev.c >= 32 && ev.c < 127 && !ie.ctrl && !ie.alt) {
                InputEvent ti;
                ti.type = EventType::TextInput;
                ti.text.push_back(static_cast<char>(ev.c));
                out.push_back(ti);
            }
            break;
        default:
            break;
        }
    }
}

void PlatformWindow::swap_gl() {
    if (_impl->gl_ok) glSwapBuffers(true);
}

void PlatformWindow::present_rgba(const uint8_t* rgba, int w, int h) {
    if (!_impl->gl_ok || !rgba || w <= 0 || h <= 0) return;
    glViewport(0, 0, w, h);
    glRasterPos2i(-1, 1);
    glPixelZoom(1.0f, -1.0f);
    glDrawPixels(w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glSwapBuffers(true);
}

void PlatformWindow::sleep_ms(int ms) {
    ::usleep(static_cast<useconds_t>(ms) * 1000u);
}

} // namespace brwsr
