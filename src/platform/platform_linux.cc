// Linux host platform backend (SDL2 + OpenGL with software framebuffer fallback)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "platform/platform.h"
#include "platform/display_geometry.h"
#include "core/encoding.h"
#include "unicode/text.h"

#ifdef BRWSR_HAS_SDL2
#include <SDL2/SDL.h>
#endif

#include <algorithm>
#include <atomic>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace brwsr {

namespace {
std::mutex g_display_mu;
DisplayGeometry g_display;

#ifdef BRWSR_HAS_SDL2
void update_display_geometry(SDL_Window* window) {
    if (!window) return;
    const int display = SDL_GetWindowDisplayIndex(window);
    SDL_Rect bounds{}, work{};
    if (display < 0 || SDL_GetDisplayBounds(display, &bounds) != 0) return;
    if (SDL_GetDisplayUsableBounds(display, &work) != 0 || work.w <= 0 || work.h <= 0)
        work = bounds;

    int x, y, w, h;
    SDL_GetWindowPosition(window, &x, &y);
    SDL_GetWindowSize(window, &w, &h);
    int top = 0, left = 0, bottom = 0, right = 0;
    SDL_GetWindowBordersSize(window, &top, &left, &bottom, &right);
    std::lock_guard lock(g_display_mu);
    g_display = {bounds.w, bounds.h, work.w, work.h, work.x, work.y,
                 w + left + right, h + top + bottom, x - left, y - top};
}
#endif

std::mutex  g_clipboard_mu;
std::string g_fallback_clipboard;
#ifdef BRWSR_HAS_SDL2
std::atomic<uint32_t> g_wake_event_type{0};
std::atomic<bool>     g_wake_pending{false};
bool                  g_has_sdl_main_thread = false;
std::thread::id       g_sdl_main_thread;
bool                  g_clipboard_pending_sdl_sync = false;

void flush_pending_clipboard_to_sdl_on_main_thread() {
    std::string to_set;
    {
        std::lock_guard<std::mutex> lk(g_clipboard_mu);
        if (!g_clipboard_pending_sdl_sync) return;
        to_set = g_fallback_clipboard;
        g_clipboard_pending_sdl_sync = false;
    }
    if (SDL_WasInit(SDL_INIT_VIDEO)) {
        SDL_SetClipboardText(to_set.c_str());
    }
}
#endif
} // namespace

DisplayGeometry display_geometry() {
    std::lock_guard lock(g_display_mu);
    return g_display;
}

struct PlatformWindow::Impl {
    int  w = 1280, h = 800;
    bool gl_ok = false;
    bool vsync_ok = false;
    bool fullscreen = false;
#ifdef BRWSR_HAS_SDL2
    SDL_Window*   win = nullptr;
    SDL_GLContext gl_ctx = nullptr;
    SDL_Renderer* ren = nullptr;
    SDL_Texture*  tex = nullptr;
    int           tex_w = 0, tex_h = 0;
    std::map<SDL_SystemCursor, SDL_Cursor*> cursors;
#ifdef BRWSR_HAS_METAL
    SDL_MetalView metal_view = nullptr;
    void*         metal_layer = nullptr;
#endif
#endif
};

PlatformWindow::PlatformWindow() : _impl(std::make_unique<Impl>()) {}
PlatformWindow::~PlatformWindow() { destroy(); }

bool PlatformWindow::create(const std::string& title, int width, int height, bool want_gl) {
    _impl->w = width;
    _impl->h = height;
#ifdef BRWSR_HAS_SDL2
#ifdef SDL_MAIN_HANDLED
    SDL_SetMainReady();
#endif
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0"); // taps become clicks here, not twice
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return false;
    uint32_t flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN;
#ifdef BRWSR_HAS_METAL
    // macOS composites with Metal; GL there is a translation layer on top of it
    if (want_gl) flags |= SDL_WINDOW_METAL | SDL_WINDOW_ALLOW_HIGHDPI;
    _impl->win = SDL_CreateWindow(title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                  width, height, flags);
    if (_impl->win && want_gl) {
        _impl->metal_view = SDL_Metal_CreateView(_impl->win);
        if (_impl->metal_view) {
            _impl->metal_layer = SDL_Metal_GetLayer(_impl->metal_view);
            _impl->vsync_ok = _impl->metal_layer != nullptr;
        }
    }
    want_gl = false;
#else
    if (want_gl) {
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
        flags |= SDL_WINDOW_OPENGL;
    }
    _impl->win = SDL_CreateWindow(title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                  width, height, flags);
    if (!_impl->win && want_gl) {
        // Fallback to non-GL window if OpenGL visual unavailable
        flags &= ~uint32_t(SDL_WINDOW_OPENGL);
        _impl->win = SDL_CreateWindow(title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                      width, height, flags);
        want_gl = false;
    }
#endif
    if (!_impl->win) return false;

    if (want_gl) {
        _impl->gl_ctx = SDL_GL_CreateContext(_impl->win);
        if (_impl->gl_ctx) {
            _impl->vsync_ok = (SDL_GL_SetSwapInterval(1) == 0);
            _impl->gl_ok = true;
        }
    }
#ifdef BRWSR_HAS_METAL
    if (!_impl->gl_ok && !_impl->metal_layer) {
#else
    if (!_impl->gl_ok) {
#endif
        _impl->ren = SDL_CreateRenderer(_impl->win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (_impl->ren) {
            _impl->vsync_ok = true;
        } else {
            _impl->ren = SDL_CreateRenderer(_impl->win, -1, SDL_RENDERER_SOFTWARE);
            _impl->vsync_ok = false;
        }
    }
    if (g_wake_event_type.load(std::memory_order_acquire) == 0) {
        uint32_t ev_type = SDL_RegisterEvents(1);
        if (ev_type != static_cast<uint32_t>(-1)) {
            g_wake_event_type.store(ev_type, std::memory_order_release);
        }
    }
    g_wake_pending.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_clipboard_mu);
        g_sdl_main_thread = std::this_thread::get_id();
        g_has_sdl_main_thread = true;
    }
    update_display_geometry(_impl->win);
    SDL_StartTextInput();
    return true;
#else
    (void)title; (void)want_gl;
    return false;
#endif
}

void PlatformWindow::destroy() {
#ifdef BRWSR_HAS_SDL2
    {
        std::lock_guard<std::mutex> lk(g_clipboard_mu);
        g_has_sdl_main_thread = false;
        g_clipboard_pending_sdl_sync = false;
    }
    g_wake_event_type.store(0, std::memory_order_release);
    g_wake_pending.store(false, std::memory_order_release);
    for (const auto& [shape, cursor] : _impl->cursors) SDL_FreeCursor(cursor);
    _impl->cursors.clear();
    if (_impl->tex) { SDL_DestroyTexture(_impl->tex); _impl->tex = nullptr; }
    if (_impl->ren) { SDL_DestroyRenderer(_impl->ren); _impl->ren = nullptr; }
    if (_impl->gl_ctx) { SDL_GL_DeleteContext(_impl->gl_ctx); _impl->gl_ctx = nullptr; }
#ifdef BRWSR_HAS_METAL
    if (_impl->metal_view) { SDL_Metal_DestroyView(_impl->metal_view); _impl->metal_view = nullptr; }
    _impl->metal_layer = nullptr;
#endif
    if (_impl->win) { SDL_DestroyWindow(_impl->win); _impl->win = nullptr; }
    SDL_Quit();
    std::lock_guard lock(g_display_mu);
    g_display = {};
#endif
    _impl->gl_ok = false;
    _impl->vsync_ok = false;
}

void PlatformWindow::set_title(const std::string& title) {
#ifdef BRWSR_HAS_SDL2
    if (_impl->win) SDL_SetWindowTitle(_impl->win, utf8::well_formed(title).c_str());
#else
    (void)title;
#endif
}

void PlatformWindow::set_cursor(std::string_view name) {
#ifdef BRWSR_HAS_SDL2
    if (!_impl->win) return;
    SDL_ShowCursor(name == "none" ? SDL_DISABLE : SDL_ENABLE);
    if (name == "none") return;
    static constexpr std::pair<std::string_view, SDL_SystemCursor> kShapes[] = {
        {"pointer", SDL_SYSTEM_CURSOR_HAND}, {"grab", SDL_SYSTEM_CURSOR_HAND}, {"grabbing", SDL_SYSTEM_CURSOR_HAND}, {"text", SDL_SYSTEM_CURSOR_IBEAM},
        {"vertical-text", SDL_SYSTEM_CURSOR_IBEAM}, {"wait", SDL_SYSTEM_CURSOR_WAIT}, {"progress", SDL_SYSTEM_CURSOR_WAITARROW}, {"crosshair", SDL_SYSTEM_CURSOR_CROSSHAIR},
        {"cell", SDL_SYSTEM_CURSOR_CROSSHAIR}, {"move", SDL_SYSTEM_CURSOR_SIZEALL}, {"all-scroll", SDL_SYSTEM_CURSOR_SIZEALL}, {"not-allowed", SDL_SYSTEM_CURSOR_NO},
        {"no-drop", SDL_SYSTEM_CURSOR_NO}, {"n-resize", SDL_SYSTEM_CURSOR_SIZENS}, {"s-resize", SDL_SYSTEM_CURSOR_SIZENS}, {"ns-resize", SDL_SYSTEM_CURSOR_SIZENS},
        {"row-resize", SDL_SYSTEM_CURSOR_SIZENS}, {"e-resize", SDL_SYSTEM_CURSOR_SIZEWE}, {"w-resize", SDL_SYSTEM_CURSOR_SIZEWE}, {"ew-resize", SDL_SYSTEM_CURSOR_SIZEWE},
        {"col-resize", SDL_SYSTEM_CURSOR_SIZEWE}, {"ne-resize", SDL_SYSTEM_CURSOR_SIZENESW}, {"sw-resize", SDL_SYSTEM_CURSOR_SIZENESW}, {"nesw-resize", SDL_SYSTEM_CURSOR_SIZENESW},
        {"nw-resize", SDL_SYSTEM_CURSOR_SIZENWSE}, {"se-resize", SDL_SYSTEM_CURSOR_SIZENWSE}, {"nwse-resize", SDL_SYSTEM_CURSOR_SIZENWSE}};
    const auto it = std::find_if(std::begin(kShapes), std::end(kShapes), [&](const auto& s) { return s.first == name; });
    const SDL_SystemCursor shape = it != std::end(kShapes) ? it->second : SDL_SYSTEM_CURSOR_ARROW;
    SDL_Cursor*& cursor = _impl->cursors[shape];
    if (!cursor) cursor = SDL_CreateSystemCursor(shape);
    if (cursor) SDL_SetCursor(cursor);
#else
    (void)name;
#endif
}

void PlatformWindow::set_fullscreen(bool fullscreen) {
    _impl->fullscreen = fullscreen;
#ifdef BRWSR_HAS_SDL2
    if (_impl->win) {
        SDL_SetWindowFullscreen(_impl->win, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        update_display_geometry(_impl->win);
    }
#endif
}

bool PlatformWindow::is_fullscreen() const { return _impl->fullscreen; }

bool PlatformWindow::has_gl() const { return _impl->gl_ok; }
#ifdef BRWSR_HAS_METAL
void* PlatformWindow::metal_layer() const {
#ifdef BRWSR_HAS_SDL2
    return _impl->metal_layer;
#else
    return nullptr;
#endif
}
#endif
bool PlatformWindow::has_vsync() const { return _impl->vsync_ok; }
int  PlatformWindow::width() const { return _impl->w; }
int  PlatformWindow::height() const { return _impl->h; }
float PlatformWindow::backing_scale() const { return 1.0f; }

#ifdef BRWSR_HAS_SDL2
namespace {
void translate_sdl_event(const SDL_Event& ev, SDL_Window* window, int& win_w, int& win_h, std::vector<InputEvent>& out) {
    const uint32_t wake_type = g_wake_event_type.load(std::memory_order_acquire);
    if (wake_type != 0 && ev.type == wake_type) {
        g_wake_pending.store(false, std::memory_order_release);
        return;
    }
    InputEvent ie;
    switch (ev.type) {
    case SDL_QUIT:
        ie.type = EventType::Quit;
        out.push_back(ie);
        break;
#if SDL_VERSION_ATLEAST(2, 0, 9)
    case SDL_DISPLAYEVENT:
        update_display_geometry(window);
        break;
#endif
    case SDL_WINDOWEVENT:
        if (ev.window.event != SDL_WINDOWEVENT_EXPOSED)
            update_display_geometry(window);
        if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
            win_w = ev.window.data1;
            win_h = ev.window.data2;
            ie.type = EventType::Resize;
            ie.x = win_w;
            ie.y = win_h;
            out.push_back(ie);
        }
        break;
    case SDL_MOUSEMOTION: {
        ie.type = EventType::MouseMove;
        ie.x = ev.motion.x;
        ie.y = ev.motion.y;
        uint32_t st = ev.motion.state;
        ie.buttons_mask = ((st & SDL_BUTTON_LMASK) ? 1u : 0u) |
                          ((st & SDL_BUTTON_RMASK) ? 2u : 0u) |
                          ((st & SDL_BUTTON_MMASK) ? 4u : 0u);
        SDL_Keymod km = SDL_GetModState();
        ie.ctrl = (km & KMOD_CTRL) != 0;
        ie.shift = (km & KMOD_SHIFT) != 0;
        ie.alt = (km & KMOD_ALT) != 0;
        ie.meta = (km & KMOD_GUI) != 0;
        ie.timestamp_ms = ev.motion.timestamp;
        out.push_back(ie);
        break;
    }
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        ie.type = (ev.type == SDL_MOUSEBUTTONDOWN) ? EventType::MouseDown : EventType::MouseUp;
        ie.clicks = ev.button.clicks;
        ie.x = ev.button.x;
        ie.y = ev.button.y;
        ie.button = (ev.button.button == SDL_BUTTON_LEFT) ? 0
                  : (ev.button.button == SDL_BUTTON_MIDDLE ? 1
                  : (ev.button.button == SDL_BUTTON_RIGHT ? 2 : 0));
        uint32_t st = SDL_GetMouseState(nullptr, nullptr);
        ie.buttons_mask = ((st & SDL_BUTTON_LMASK) ? 1u : 0u) |
                          ((st & SDL_BUTTON_RMASK) ? 2u : 0u) |
                          ((st & SDL_BUTTON_MMASK) ? 4u : 0u);
        SDL_Keymod km = SDL_GetModState();
        ie.ctrl = (km & KMOD_CTRL) != 0;
        ie.shift = (km & KMOD_SHIFT) != 0;
        ie.alt = (km & KMOD_ALT) != 0;
        ie.meta = (km & KMOD_GUI) != 0;
        ie.timestamp_ms = ev.button.timestamp;
        out.push_back(ie);
        break;
    }
    case SDL_MOUSEWHEEL: {
        ie.type = EventType::MouseWheel;
        ie.wheel_x = ev.wheel.x;
        ie.wheel_y = ev.wheel.y;
        SDL_Keymod km = SDL_GetModState();
        ie.ctrl = (km & KMOD_CTRL) != 0;
        ie.shift = (km & KMOD_SHIFT) != 0;
        ie.alt = (km & KMOD_ALT) != 0;
        ie.meta = (km & KMOD_GUI) != 0;
        SDL_GetMouseState(&ie.x, &ie.y);
        ie.fx = static_cast<float>(ie.x);
        ie.fy = static_cast<float>(ie.y);
        ie.timestamp_ms = ev.wheel.timestamp;
        out.push_back(ie);
        break;
    }
    case SDL_FINGERDOWN:
    case SDL_FINGERMOTION:
    case SDL_FINGERUP:
        ie.type = (ev.type == SDL_FINGERDOWN) ? EventType::TouchDown
                : (ev.type == SDL_FINGERMOTION) ? EventType::TouchMove
                : EventType::TouchUp;
        ie.finger_id = static_cast<int64_t>(ev.tfinger.fingerId);
        ie.fx = ev.tfinger.x * static_cast<float>(win_w);
        ie.fy = ev.tfinger.y * static_cast<float>(win_h);
        ie.x = static_cast<int>(ie.fx);
        ie.y = static_cast<int>(ie.fy);
        ie.timestamp_ms = ev.tfinger.timestamp;
        out.push_back(ie);
        break;
    case SDL_MULTIGESTURE:
        if (ev.mgesture.numFingers >= 2 && (ev.mgesture.dDist > 1e-4f || ev.mgesture.dDist < -1e-4f)) {
            ie.type = EventType::PinchZoom;
            ie.fx = ev.mgesture.x * static_cast<float>(win_w);
            ie.fy = ev.mgesture.y * static_cast<float>(win_h);
            ie.x = static_cast<int>(ie.fx);
            ie.y = static_cast<int>(ie.fy);
            ie.pinch_scale = 1.0f + ev.mgesture.dDist * 2.5f;
            ie.timestamp_ms = ev.mgesture.timestamp;
            out.push_back(ie);
        }
        break;
    case SDL_TEXTINPUT:
        ie.type = EventType::TextInput;
        ie.text = ev.text.text;
        out.push_back(ie);
        break;
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        ie.type = (ev.type == SDL_KEYDOWN) ? EventType::KeyDown : EventType::KeyUp;
        ie.ctrl = (ev.key.keysym.mod & KMOD_CTRL) != 0;
        ie.shift = (ev.key.keysym.mod & KMOD_SHIFT) != 0;
        ie.alt = (ev.key.keysym.mod & KMOD_ALT) != 0;
        ie.meta = (ev.key.keysym.mod & KMOD_GUI) != 0;
        ie.repeat = ev.key.repeat != 0;
        ie.timestamp_ms = ev.key.timestamp;
        const SDL_Keycode sym = ev.key.keysym.sym;
        switch (sym) {
        case SDLK_BACKSPACE: ie.key = KeyCode::Backspace; ie.key_name = "Backspace"; ie.key_code = "Backspace"; ie.dom_key_code = 8; break;
        case SDLK_DELETE:    ie.key = KeyCode::Delete;    ie.key_name = "Delete";    ie.key_code = "Delete";    ie.dom_key_code = 46; break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:  ie.key = KeyCode::Return;    ie.key_name = "Enter";     ie.key_code = "Enter";     ie.dom_key_code = 13; break;
        case SDLK_ESCAPE:    ie.key = KeyCode::Escape;    ie.key_name = "Escape";    ie.key_code = "Escape";    ie.dom_key_code = 27; break;
        case SDLK_TAB:       ie.key = KeyCode::Tab;       ie.key_name = "Tab";       ie.key_code = "Tab";       ie.dom_key_code = 9; break;
        case SDLK_SPACE:     ie.key = KeyCode::Space;     ie.key_name = " ";         ie.key_code = "Space";     ie.dom_key_code = 32; break;
        case SDLK_UP:        ie.key = KeyCode::Up;        ie.key_name = "ArrowUp";   ie.key_code = "ArrowUp";   ie.dom_key_code = 38; break;
        case SDLK_DOWN:      ie.key = KeyCode::Down;      ie.key_name = "ArrowDown"; ie.key_code = "ArrowDown"; ie.dom_key_code = 40; break;
        case SDLK_LEFT:      ie.key = KeyCode::Left;      ie.key_name = "ArrowLeft"; ie.key_code = "ArrowLeft"; ie.dom_key_code = 37; break;
        case SDLK_RIGHT:     ie.key = KeyCode::Right;     ie.key_name = "ArrowRight";ie.key_code = "ArrowRight";ie.dom_key_code = 39; break;
        case SDLK_PAGEUP:    ie.key = KeyCode::PageUp;    ie.key_name = "PageUp";    ie.key_code = "PageUp";    ie.dom_key_code = 33; break;
        case SDLK_PAGEDOWN:  ie.key = KeyCode::PageDown;  ie.key_name = "PageDown";  ie.key_code = "PageDown";  ie.dom_key_code = 34; break;
        case SDLK_HOME:      ie.key = KeyCode::Home;      ie.key_name = "Home";      ie.key_code = "Home";      ie.dom_key_code = 36; break;
        case SDLK_END:       ie.key = KeyCode::End;       ie.key_name = "End";       ie.key_code = "End";       ie.dom_key_code = 35; break;
        case SDLK_F5:        ie.key = KeyCode::F5;        ie.key_name = "F5";        ie.key_code = "F5";        ie.dom_key_code = 116; break;
        case SDLK_F11:       ie.key = KeyCode::F11;       ie.key_name = "F11";       ie.key_code = "F11";       ie.dom_key_code = 122; break;
        case SDLK_F12:       ie.key = KeyCode::F12;       ie.key_name = "F12";       ie.key_code = "F12";       ie.dom_key_code = 123; break;
        case SDLK_a:         ie.key = KeyCode::CharA; break;
        case SDLK_c:         ie.key = KeyCode::CharC; break;
        case SDLK_d:         ie.key = KeyCode::CharD; break;
        case SDLK_f:         ie.key = KeyCode::CharF; break;
        case SDLK_i:         ie.key = KeyCode::CharI; break;
        case SDLK_l:         ie.key = KeyCode::CharL; break;
        case SDLK_q:         ie.key = KeyCode::CharQ; break;
        case SDLK_r:         ie.key = KeyCode::CharR; break;
        case SDLK_s:         ie.key = KeyCode::CharS; break;
        case SDLK_t:         ie.key = KeyCode::CharT; break;
        case SDLK_v:         ie.key = KeyCode::CharV; break;
        case SDLK_w:         ie.key = KeyCode::CharW; break;
        case SDLK_x:         ie.key = KeyCode::CharX; break;
        case SDLK_PLUS:
        case SDLK_EQUALS:
        case SDLK_KP_PLUS:   ie.key = KeyCode::Plus;  ie.key_name = (sym == SDLK_EQUALS && !ie.shift) ? "=" : "+"; ie.key_code = "Equal"; ie.dom_key_code = 187; break;
        case SDLK_MINUS:
        case SDLK_KP_MINUS:  ie.key = KeyCode::Minus; ie.key_name = ie.shift ? "_" : "-"; ie.key_code = "Minus"; ie.dom_key_code = 189; break;
        case SDLK_1: case SDLK_2: case SDLK_3: case SDLK_4: case SDLK_5:
        case SDLK_6: case SDLK_7: case SDLK_8: case SDLK_9:
            ie.key = digit_key(static_cast<int>(sym - SDLK_0)); // key name and code as other digits below
            break;
        case SDLK_0:
        case SDLK_KP_0:      ie.key = KeyCode::Zero;  ie.key_name = ie.shift ? ")" : "0"; ie.key_code = "Digit0"; ie.dom_key_code = 48; break;
        default: break;
        }
        if (ie.key_name.empty()) {
            if (sym >= 'a' && sym <= 'z') {
                char ch = static_cast<char>(ie.shift ? (sym - 'a' + 'A') : sym);
                ie.key_name.assign(1, ch);
                ie.key_code = std::string("Key") + static_cast<char>(sym - 'a' + 'A');
                ie.dom_key_code = static_cast<int>(sym - 'a' + 'A');
            } else if (sym >= '0' && sym <= '9') {
                ie.key_name.assign(1, static_cast<char>(sym));
                ie.key_code = std::string("Digit") + static_cast<char>(sym);
                ie.dom_key_code = static_cast<int>(sym);
            } else if (sym >= 32 && sym < 127) {
                ie.key_name.assign(1, static_cast<char>(sym));
                ie.dom_key_code = static_cast<int>(sym);
            } else if (const char* nm = SDL_GetKeyName(sym); nm && nm[0]) {
                ie.key_name = nm;
            }
        }
        if (ie.quits()) ie.type = EventType::Quit;
        out.push_back(ie);
        break;
    }
    case SDL_CLIPBOARDUPDATE: {
        std::string cur;
        if (SDL_HasClipboardText()) {
            if (char* s = SDL_GetClipboardText()) {
                cur.assign(s);
                SDL_free(s);
            }
        }
        std::lock_guard<std::mutex> lk(g_clipboard_mu);
        if (!g_clipboard_pending_sdl_sync) g_fallback_clipboard = std::move(cur);
        break;
    }
    default: break;
    }
}
} // namespace
#endif

void PlatformWindow::poll_events(std::vector<InputEvent>& out) {
#ifdef BRWSR_HAS_SDL2
    flush_pending_clipboard_to_sdl_on_main_thread();
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        translate_sdl_event(ev, _impl->win, _impl->w, _impl->h, out);
    }
#else
    (void)out;
#endif
}

void PlatformWindow::wait_events(std::vector<InputEvent>& out, int timeout_ms) {
#ifdef BRWSR_HAS_SDL2
    flush_pending_clipboard_to_sdl_on_main_thread();
    SDL_Event ev;
    if (SDL_PollEvent(&ev)) {
        translate_sdl_event(ev, _impl->win, _impl->w, _impl->h, out);
        while (SDL_PollEvent(&ev)) {
            translate_sdl_event(ev, _impl->win, _impl->w, _impl->h, out);
        }
        return;
    }
    if (SDL_WaitEventTimeout(&ev, std::max(0, timeout_ms))) {
        translate_sdl_event(ev, _impl->win, _impl->w, _impl->h, out);
        while (SDL_PollEvent(&ev)) {
            translate_sdl_event(ev, _impl->win, _impl->w, _impl->h, out);
        }
    }
    flush_pending_clipboard_to_sdl_on_main_thread();
#else
    (void)out;
    if (timeout_ms > 0) sleep_ms(std::min(timeout_ms, 16));
#endif
}

void PlatformWindow::wake_event_loop() {
#ifdef BRWSR_HAS_SDL2
    const uint32_t wt = g_wake_event_type.load(std::memory_order_acquire);
    if (wt == 0 || wt == static_cast<uint32_t>(-1)) return;
    if (!(SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO)) return;
    if (!g_wake_pending.exchange(true, std::memory_order_acq_rel)) {
        SDL_Event ev{};
        ev.type = wt;
        if (SDL_PushEvent(&ev) <= 0) {
            g_wake_pending.store(false, std::memory_order_release);
        }
    }
#endif
}

void PlatformWindow::swap_gl() {
#ifdef BRWSR_HAS_SDL2
    if (_impl->win && _impl->gl_ok) SDL_GL_SwapWindow(_impl->win);
#endif
}

void PlatformWindow::wait_vsync() {} // SDL's presents wait themselves

void PlatformWindow::present_rgba(const uint8_t* rgba, int w, int h) {
#ifdef BRWSR_HAS_SDL2
#ifdef BRWSR_HAS_METAL
    // The window has a Metal layer, but the compositor could not use it
    if (!_impl->ren && _impl->win) {
        _impl->ren = SDL_CreateRenderer(_impl->win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    }
#endif
    if (!_impl->ren || !rgba || w <= 0 || h <= 0) return;
    if (!_impl->tex || _impl->tex_w != w || _impl->tex_h != h) {
        if (_impl->tex) SDL_DestroyTexture(_impl->tex);
        _impl->tex = SDL_CreateTexture(_impl->ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, w, h);
        _impl->tex_w = w;
        _impl->tex_h = h;
    }
    SDL_UpdateTexture(_impl->tex, nullptr, rgba, w * 4);
    SDL_RenderClear(_impl->ren);
    SDL_RenderCopy(_impl->ren, _impl->tex, nullptr, nullptr);
    SDL_RenderPresent(_impl->ren);
#else
    (void)rgba; (void)w; (void)h;
#endif
}

void PlatformWindow::sleep_ms(int ms) {
#ifdef BRWSR_HAS_SDL2
    SDL_Delay(static_cast<uint32_t>(ms));
#else
    ::usleep(static_cast<useconds_t>(ms) * 1000u);
#endif
}

std::string PlatformWindow::get_clipboard_text() {
#ifdef BRWSR_HAS_SDL2
    bool on_main = false;
    bool has_pending = false;
    std::string pending_sync;
    {
        std::lock_guard<std::mutex> lk(g_clipboard_mu);
        on_main = g_has_sdl_main_thread && (std::this_thread::get_id() == g_sdl_main_thread);
        if (!on_main) {
            return g_fallback_clipboard;
        }
        if (g_clipboard_pending_sdl_sync) {
            pending_sync = g_fallback_clipboard;
            g_clipboard_pending_sdl_sync = false;
            has_pending = true;
        }
    }
    if (SDL_WasInit(SDL_INIT_VIDEO)) {
        if (has_pending) {
            SDL_SetClipboardText(pending_sync.c_str());
        }
        // An empty system clipboard must not paste a previous copy.
        if (!SDL_HasClipboardText()) {
            std::lock_guard<std::mutex> lk(g_clipboard_mu);
            if (!g_clipboard_pending_sdl_sync) g_fallback_clipboard.clear();
            return {};
        }
        char* s = SDL_GetClipboardText();
        if (s) {
            std::string out = decode_text(s, Encoding::Utf8); // from any program
            SDL_free(s);
            std::lock_guard<std::mutex> lk(g_clipboard_mu);
            if (!g_clipboard_pending_sdl_sync) g_fallback_clipboard = out;
            return out;
        }
    }
#endif
    std::lock_guard<std::mutex> lk(g_clipboard_mu);
    return g_fallback_clipboard;
}

void PlatformWindow::set_clipboard_text(std::string_view text) {
#ifdef BRWSR_HAS_SDL2
    bool call_sdl = false;
    bool need_wake = false;
    std::string copy;
    {
        std::lock_guard<std::mutex> lk(g_clipboard_mu);
        g_fallback_clipboard = utf8::well_formed(text);
        if (g_has_sdl_main_thread) {
            if (std::this_thread::get_id() == g_sdl_main_thread) {
                g_clipboard_pending_sdl_sync = false;
                call_sdl = true;
                copy = g_fallback_clipboard;
            } else {
                g_clipboard_pending_sdl_sync = true;
                need_wake = true;
            }
        }
    }
    if (call_sdl && SDL_WasInit(SDL_INIT_VIDEO)) {
        SDL_SetClipboardText(copy.c_str());
    } else if (need_wake) {
        wake_event_loop();
    }
#else
    std::lock_guard<std::mutex> lk(g_clipboard_mu);
    g_fallback_clipboard = utf8::well_formed(text);
#endif
}

struct PlatformAudio::Impl {
    Fill fill;
#ifdef BRWSR_HAS_SDL2
    SDL_AudioDeviceID dev = 0;

    static void SDLCALL wants(void* self, Uint8* to, int bytes) {
        static_cast<Impl*>(self)->fill(reinterpret_cast<float*>(to), static_cast<size_t>(bytes) / (2 * sizeof(float)));
    }
#endif
};

PlatformAudio::PlatformAudio() : _impl(std::make_unique<Impl>()) {}
PlatformAudio::~PlatformAudio() { close(); }

bool PlatformAudio::open(uint32_t sample_rate, Fill fill) {
    close();
    _impl->fill = std::move(fill);
#ifdef BRWSR_HAS_SDL2
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) return false;
    SDL_AudioSpec want{}, have{};
    want.freq = static_cast<int>(sample_rate);
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = Impl::wants;
    want.userdata = _impl.get();
    _impl->dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (_impl->dev != 0) SDL_PauseAudioDevice(_impl->dev, 0);
    return _impl->dev != 0;
#else
    (void)sample_rate;
    return false;
#endif
}

void PlatformAudio::close() {
#ifdef BRWSR_HAS_SDL2
    if (_impl->dev != 0) SDL_CloseAudioDevice(_impl->dev);
    _impl->dev = 0;
#endif
}

} // namespace brwsr
