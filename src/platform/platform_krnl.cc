// Native krnl platform backend over wm-srv and libGL
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "platform/platform.h"
#include "unicode/text.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include "GL/gl.h"
#include "abi/wm.h"
#include "libc/fcntl.h"
#include "libc/poll.h"
#include "libc/time.h"
#include "libc/unistd.h"

namespace brwsr {

namespace {

std::atomic<int>  g_wake_wfd{-1};
std::atomic<bool> g_wake_pending{false};

int64_t krnl_monotonic_ms() {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000L);
}

} // namespace

struct PlatformWindow::Impl {
    int     w = 1024, h = 768;
    bool    gl_ok = false;
    bool    fullscreen = false;
    int     wake_rfd = -1;
    int     wake_wfd = -1;
    int64_t last_activity_ms = 0;
};

PlatformWindow::PlatformWindow() : _impl(std::make_unique<Impl>()) {}
PlatformWindow::~PlatformWindow() { destroy(); }

bool PlatformWindow::create(const std::string& title, int width, int height, bool want_gl) {
    (void)want_gl;
    destroy();
    _impl->w = width;
    _impl->h = height;
    if (!title.empty()) glWindowTitle(title.c_str());
    if (!glCreateWindowContext(GL_TRUE, width, height)) {
        if (!glCreateContext()) return false;
    }
    _impl->gl_ok = true;
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0) {
        _impl->wake_rfd = fds[0];
        _impl->wake_wfd = fds[1];
        g_wake_pending.store(false, std::memory_order_release);
        g_wake_wfd.store(fds[1], std::memory_order_release);
    }
    _impl->last_activity_ms = krnl_monotonic_ms();
    return true;
}

void PlatformWindow::destroy() {
    if (_impl->wake_wfd >= 0) {
        int expected = _impl->wake_wfd;
        (void)g_wake_wfd.compare_exchange_strong(expected, -1, std::memory_order_acq_rel);
        g_wake_pending.store(false, std::memory_order_release);
        ::close(_impl->wake_wfd);
        _impl->wake_wfd = -1;
    }
    if (_impl->wake_rfd >= 0) {
        ::close(_impl->wake_rfd);
        _impl->wake_rfd = -1;
    }
    if (_impl->gl_ok) {
        glDestroyContext();
        _impl->gl_ok = false;
    }
}

void PlatformWindow::set_title(const std::string&) {}
void PlatformWindow::set_cursor(std::string_view) {}
void PlatformWindow::set_fullscreen(bool fullscreen) { _impl->fullscreen = fullscreen; }
bool PlatformWindow::is_fullscreen() const { return _impl->fullscreen; }

bool PlatformWindow::has_gl() const { return _impl->gl_ok; }
bool PlatformWindow::has_vsync() const { return _impl->gl_ok; }
int  PlatformWindow::width() const { return _impl->w; }
int  PlatformWindow::height() const { return _impl->h; }

void PlatformWindow::poll_events(std::vector<InputEvent>& out) {
    const size_t before = out.size();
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
            // abi/wm.h: 0=left, 1=right, 2=middle -> W3C MouseEvent.button: 0=left, 1=middle, 2=right
            ie.button = (ev.a == 0) ? 0 : (ev.a == 1 ? 2 : 1);
            ie.buttons_mask = ev.b ? ((ev.a == 0) ? 1u : (ev.a == 1 ? 2u : 4u)) : 0u;
            ie.x = ev.c;
            ie.y = ev.d;
            out.push_back(ie);
            break;
        case abi::WmEvType::kKey: {
            ie.type = ev.b ? EventType::KeyDown : EventType::KeyUp;
            ie.shift = (ev.d & 1) != 0;
            ie.ctrl = (ev.d & 2) != 0;
            ie.alt = (ev.d & 4) != 0;
            ie.meta = (ev.d & 8) != 0;
            switch (ev.a) {
            case 1:  ie.key = KeyCode::Escape;    ie.key_name = "Escape";     ie.key_code = "Escape";     ie.dom_key_code = 27; break;
            case 11: ie.key = KeyCode::Zero;      ie.key_name = ie.shift ? ")" : "0"; ie.key_code = "Digit0"; ie.dom_key_code = 48; break;
            case 12: case 74: ie.key = KeyCode::Minus; ie.key_name = ie.shift ? "_" : "-"; ie.key_code = "Minus"; ie.dom_key_code = 189; break;
            case 13: case 78: ie.key = KeyCode::Plus;  ie.key_name = ie.shift ? "+" : "="; ie.key_code = "Equal"; ie.dom_key_code = 187; break;
            case 14: ie.key = KeyCode::Backspace; ie.key_name = "Backspace";  ie.key_code = "Backspace";  ie.dom_key_code = 8; break;
            case 15: ie.key = KeyCode::Tab;       ie.key_name = "Tab";        ie.key_code = "Tab";        ie.dom_key_code = 9; break;
            case 17: ie.key = KeyCode::CharW; break;
            case 19: ie.key = KeyCode::CharR; break;
            case 20: ie.key = KeyCode::CharT; break;
            case 23: ie.key = KeyCode::CharI; break;
            case 28: ie.key = KeyCode::Return;    ie.key_name = "Enter";      ie.key_code = "Enter";      ie.dom_key_code = 13; break;
            case 30: ie.key = KeyCode::CharA; break;
            case 31: ie.key = KeyCode::CharS; break;
            case 32: ie.key = KeyCode::CharD; break;
            case 33: ie.key = KeyCode::CharF; break;
            case 38: ie.key = KeyCode::CharL; break;
            case 45: ie.key = KeyCode::CharX; break;
            case 46: ie.key = KeyCode::CharC; break;
            case 47: ie.key = KeyCode::CharV; break;
            case 57: ie.key = KeyCode::Space;     ie.key_name = " ";          ie.key_code = "Space";      ie.dom_key_code = 32; break;
            case 63: ie.key = KeyCode::F5;        ie.key_name = "F5";         ie.key_code = "F5";         ie.dom_key_code = 116; break;
            case 87: ie.key = KeyCode::F11;       ie.key_name = "F11";        ie.key_code = "F11";        ie.dom_key_code = 122; break;
            case 88: ie.key = KeyCode::F12;       ie.key_name = "F12";        ie.key_code = "F12";        ie.dom_key_code = 123; break;
            case 71: ie.key = KeyCode::Home;      ie.key_name = "Home";       ie.key_code = "Home";       ie.dom_key_code = 36; break;
            case 72: ie.key = KeyCode::Up;        ie.key_name = "ArrowUp";    ie.key_code = "ArrowUp";    ie.dom_key_code = 38; break;
            case 73: ie.key = KeyCode::PageUp;    ie.key_name = "PageUp";     ie.key_code = "PageUp";     ie.dom_key_code = 33; break;
            case 75: ie.key = KeyCode::Left;      ie.key_name = "ArrowLeft";  ie.key_code = "ArrowLeft";  ie.dom_key_code = 37; break;
            case 77: ie.key = KeyCode::Right;     ie.key_name = "ArrowRight"; ie.key_code = "ArrowRight"; ie.dom_key_code = 39; break;
            case 79: ie.key = KeyCode::End;       ie.key_name = "End";        ie.key_code = "End";        ie.dom_key_code = 35; break;
            case 80: ie.key = KeyCode::Down;      ie.key_name = "ArrowDown";  ie.key_code = "ArrowDown";  ie.dom_key_code = 40; break;
            case 81: ie.key = KeyCode::PageDown;  ie.key_name = "PageDown";   ie.key_code = "PageDown";   ie.dom_key_code = 34; break;
            case 83: ie.key = KeyCode::Delete;    ie.key_name = "Delete";     ie.key_code = "Delete";     ie.dom_key_code = 46; break;
            default: break;
            }
            if (ie.key_name.empty() && ev.c >= 32 && ev.c < 127) {
                ie.key_name.assign(1, static_cast<char>(ev.c));
                if (ev.c >= 'a' && ev.c <= 'z') {
                    char up = static_cast<char>(ev.c - 'a' + 'A');
                    ie.key_code = std::string("Key") + up;
                    ie.dom_key_code = static_cast<int>(up);
                } else if (ev.c >= 'A' && ev.c <= 'Z') {
                    ie.key_code = std::string("Key") + static_cast<char>(ev.c);
                    ie.dom_key_code = static_cast<int>(ev.c);
                } else if (ev.c >= '0' && ev.c <= '9') {
                    ie.key_code = std::string("Digit") + static_cast<char>(ev.c);
                    ie.dom_key_code = static_cast<int>(ev.c);
                } else {
                    ie.dom_key_code = static_cast<int>(ev.c);
                }
            }
            out.push_back(ie);
            if (ev.b != 0 && ev.c >= 32 && ev.c < 127 && !ie.ctrl && !ie.alt && !ie.meta) {
                InputEvent ti;
                ti.type = EventType::TextInput;
                ti.text.push_back(static_cast<char>(ev.c));
                out.push_back(ti);
            }
            break;
        }
        default:
            break;
        }
    }
    if (out.size() > before) {
        _impl->last_activity_ms = krnl_monotonic_ms();
    }
}

void PlatformWindow::wait_events(std::vector<InputEvent>& out, int timeout_ms) {
    poll_events(out);
    if (!out.empty() || timeout_ms <= 0) return;

    const int64_t start_ms = krnl_monotonic_ms();
    const int64_t deadline_ms = start_ms + static_cast<int64_t>(timeout_ms);

    for (;;) {
        const int64_t now_ms = krnl_monotonic_ms();
        const int64_t rem_ms = deadline_ms - now_ms;
        if (rem_ms <= 0) break;

        // libgl exposes non-blocking glPollWmEvent() (wm-srv polls input at ~16ms and does not
        // yet implement kServePoll on /wm/session). Block in kernel poll() on our wakeup pipe
        // for zero-latency wake_event_loop() wakeups, with adaptive idle backoff (16 -> 32 -> 64ms)
        // so idle ULV devices do not spin at 8ms intervals.
        const int64_t idle_ms = (now_ms >= _impl->last_activity_ms) ? (now_ms - _impl->last_activity_ms) : 0;
        int slice_ms = (idle_ms < 250) ? 16 : (idle_ms < 2000 ? 32 : 64);
        if (rem_ms < static_cast<int64_t>(slice_ms)) slice_ms = static_cast<int>(rem_ms);
        if (slice_ms < 1) slice_ms = 1;

        if (_impl->wake_rfd >= 0) {
            struct pollfd pfd{};
            pfd.fd = _impl->wake_rfd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            const int pr = ::poll(&pfd, 1, slice_ms);
            if (pr > 0 && (pfd.revents & POLLIN) != 0) {
                uint8_t drain[64];
                while (::read(_impl->wake_rfd, drain, sizeof(drain)) > 0) {}
                g_wake_pending.store(false, std::memory_order_release);
                _impl->last_activity_ms = krnl_monotonic_ms();
                poll_events(out);
                return;
            }
        } else {
            sleep_ms(slice_ms);
        }

        poll_events(out);
        if (!out.empty()) return;
    }
}

void PlatformWindow::wake_event_loop() {
    const int wfd = g_wake_wfd.load(std::memory_order_acquire);
    if (wfd < 0) return;
    if (!g_wake_pending.exchange(true, std::memory_order_acq_rel)) {
        const uint8_t b = 1u;
        if (::write(wfd, &b, 1) < 0) {
            g_wake_pending.store(false, std::memory_order_release);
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

namespace {
std::string g_krnl_clipboard;
}

std::string PlatformWindow::get_clipboard_text() { return g_krnl_clipboard; }
void PlatformWindow::set_clipboard_text(std::string_view text) {
    g_krnl_clipboard = utf8::well_formed(text);
}

struct PlatformAudio::Impl {
    uint32_t rate = 48000;
    uint32_t ch = 2;
    bool open_ok = false;
};

PlatformAudio::PlatformAudio() : _impl(std::make_unique<Impl>()) {}
PlatformAudio::~PlatformAudio() { close(); }
bool PlatformAudio::open(uint32_t sample_rate, uint32_t channels) {
    _impl->rate = sample_rate ? sample_rate : 48000;
    _impl->ch = (channels >= 1 && channels <= 2) ? channels : 2;
    _impl->open_ok = false;
    return false;
}
void PlatformAudio::close() { _impl->open_ok = false; }
bool PlatformAudio::is_open() const { return _impl->open_ok; }
uint32_t PlatformAudio::sample_rate() const { return _impl->rate; }
uint32_t PlatformAudio::channels() const { return _impl->ch; }
void PlatformAudio::queue_s16(const int16_t*, size_t) {}
void PlatformAudio::queue_f32(const float*, size_t) {}
size_t PlatformAudio::queued_bytes() const { return 0; }
void PlatformAudio::clear() {}

} // namespace brwsr
