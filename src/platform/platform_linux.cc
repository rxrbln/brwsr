// Linux host platform backend (SDL2 + OpenGL with software framebuffer fallback)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "platform/platform.h"

#ifdef BRWSR_HAS_SDL2
#include <SDL2/SDL.h>
#endif

#include <unistd.h>

namespace brwsr {

struct PlatformWindow::Impl {
    int  w = 1280, h = 800;
    bool gl_ok = false;
#ifdef BRWSR_HAS_SDL2
    SDL_Window*   win = nullptr;
    SDL_GLContext gl_ctx = nullptr;
    SDL_Renderer* ren = nullptr;
    SDL_Texture*  tex = nullptr;
    int           tex_w = 0, tex_h = 0;
#endif
};

PlatformWindow::PlatformWindow() : _impl(std::make_unique<Impl>()) {}
PlatformWindow::~PlatformWindow() { destroy(); }

bool PlatformWindow::create(const std::string& title, int width, int height, bool want_gl) {
    _impl->w = width;
    _impl->h = height;
#ifdef BRWSR_HAS_SDL2
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return false;
    uint32_t flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN;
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
    if (!_impl->win) return false;

    if (want_gl) {
        _impl->gl_ctx = SDL_GL_CreateContext(_impl->win);
        if (_impl->gl_ctx) {
            SDL_GL_SetSwapInterval(1);
            _impl->gl_ok = true;
        }
    }
    if (!_impl->gl_ok) {
        _impl->ren = SDL_CreateRenderer(_impl->win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!_impl->ren) _impl->ren = SDL_CreateRenderer(_impl->win, -1, SDL_RENDERER_SOFTWARE);
    }
    SDL_StartTextInput();
    return true;
#else
    (void)title; (void)want_gl;
    return false;
#endif
}

void PlatformWindow::destroy() {
#ifdef BRWSR_HAS_SDL2
    if (_impl->tex) { SDL_DestroyTexture(_impl->tex); _impl->tex = nullptr; }
    if (_impl->ren) { SDL_DestroyRenderer(_impl->ren); _impl->ren = nullptr; }
    if (_impl->gl_ctx) { SDL_GL_DeleteContext(_impl->gl_ctx); _impl->gl_ctx = nullptr; }
    if (_impl->win) { SDL_DestroyWindow(_impl->win); _impl->win = nullptr; }
    SDL_Quit();
#endif
    _impl->gl_ok = false;
}

void PlatformWindow::set_title(const std::string& title) {
#ifdef BRWSR_HAS_SDL2
    if (_impl->win) SDL_SetWindowTitle(_impl->win, title.c_str());
#else
    (void)title;
#endif
}

bool PlatformWindow::has_gl() const { return _impl->gl_ok; }
int  PlatformWindow::width() const { return _impl->w; }
int  PlatformWindow::height() const { return _impl->h; }

void PlatformWindow::poll_events(std::vector<InputEvent>& out) {
#ifdef BRWSR_HAS_SDL2
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        InputEvent ie;
        switch (ev.type) {
        case SDL_QUIT:
            ie.type = EventType::Quit;
            out.push_back(ie);
            break;
        case SDL_WINDOWEVENT:
            if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                _impl->w = ev.window.data1;
                _impl->h = ev.window.data2;
                ie.type = EventType::Resize;
                ie.x = _impl->w;
                ie.y = _impl->h;
                out.push_back(ie);
            }
            break;
        case SDL_MOUSEMOTION:
            ie.type = EventType::MouseMove;
            ie.x = ev.motion.x;
            ie.y = ev.motion.y;
            out.push_back(ie);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            ie.type = (ev.type == SDL_MOUSEBUTTONDOWN) ? EventType::MouseDown : EventType::MouseUp;
            ie.x = ev.button.x;
            ie.y = ev.button.y;
            ie.button = (ev.button.button == SDL_BUTTON_LEFT) ? 0 : (ev.button.button == SDL_BUTTON_RIGHT ? 1 : 2);
            out.push_back(ie);
            break;
        case SDL_MOUSEWHEEL:
            ie.type = EventType::MouseWheel;
            ie.wheel_y = ev.wheel.y;
            ie.ctrl = (SDL_GetModState() & KMOD_CTRL) != 0;
            SDL_GetMouseState(&ie.x, &ie.y);
            ie.fx = static_cast<float>(ie.x);
            ie.fy = static_cast<float>(ie.y);
            ie.timestamp_ms = ev.wheel.timestamp;
            out.push_back(ie);
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            ie.type = (ev.type == SDL_FINGERDOWN) ? EventType::TouchDown
                    : (ev.type == SDL_FINGERMOTION) ? EventType::TouchMove
                    : EventType::TouchUp;
            ie.finger_id = static_cast<int64_t>(ev.tfinger.fingerId);
            ie.fx = ev.tfinger.x * static_cast<float>(_impl->w);
            ie.fy = ev.tfinger.y * static_cast<float>(_impl->h);
            ie.x = static_cast<int>(ie.fx);
            ie.y = static_cast<int>(ie.fy);
            ie.timestamp_ms = ev.tfinger.timestamp;
            out.push_back(ie);
            break;
        case SDL_MULTIGESTURE:
            if (ev.mgesture.numFingers >= 2 && (ev.mgesture.dDist > 1e-4f || ev.mgesture.dDist < -1e-4f)) {
                ie.type = EventType::PinchZoom;
                ie.fx = ev.mgesture.x * static_cast<float>(_impl->w);
                ie.fy = ev.mgesture.y * static_cast<float>(_impl->h);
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
            ie.type = EventType::KeyDown;
            ie.ctrl = (ev.key.keysym.mod & KMOD_CTRL) != 0;
            ie.alt = (ev.key.keysym.mod & KMOD_ALT) != 0;
            switch (ev.key.keysym.sym) {
            case SDLK_BACKSPACE: ie.key = KeyCode::Backspace; break;
            case SDLK_RETURN:    ie.key = KeyCode::Return; break;
            case SDLK_ESCAPE:    ie.key = KeyCode::Escape; break;
            case SDLK_TAB:       ie.key = KeyCode::Tab; break;
            case SDLK_UP:        ie.key = KeyCode::Up; break;
            case SDLK_DOWN:      ie.key = KeyCode::Down; break;
            case SDLK_LEFT:      ie.key = KeyCode::Left; break;
            case SDLK_RIGHT:     ie.key = KeyCode::Right; break;
            case SDLK_PAGEUP:    ie.key = KeyCode::PageUp; break;
            case SDLK_PAGEDOWN:  ie.key = KeyCode::PageDown; break;
            case SDLK_HOME:      ie.key = KeyCode::Home; break;
            case SDLK_END:       ie.key = KeyCode::End; break;
            case SDLK_F5:        ie.key = KeyCode::F5; break;
            case SDLK_l:         ie.key = KeyCode::CharL; break;
            case SDLK_PLUS:
            case SDLK_EQUALS:
            case SDLK_KP_PLUS:   ie.key = KeyCode::Plus; break;
            case SDLK_MINUS:
            case SDLK_KP_MINUS:  ie.key = KeyCode::Minus; break;
            case SDLK_0:
            case SDLK_KP_0:      ie.key = KeyCode::Zero; break;
            default: break;
            }
            out.push_back(ie);
            break;
        default: break;
        }
    }
#else
    (void)out;
#endif
}

void PlatformWindow::swap_gl() {
#ifdef BRWSR_HAS_SDL2
    if (_impl->win && _impl->gl_ok) SDL_GL_SwapWindow(_impl->win);
#endif
}

void PlatformWindow::present_rgba(const uint8_t* rgba, int w, int h) {
#ifdef BRWSR_HAS_SDL2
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

} // namespace brwsr
