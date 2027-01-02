// Native macOS platform backend (AppKit window, Core Animation presentation, Audio Unit output)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "platform/platform.h"
#include "platform/display_geometry.h"
#include "platform/macos_input.h"

#import <AppKit/AppKit.h>
#import <Accelerate/Accelerate.h>
#import <AudioToolbox/AudioToolbox.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstring>
#include <unistd.h>

namespace brwsr {
struct CocoaWindow;
}

// ---------------------------------------------------------------------------
// AppKit side: the view collects input, the delegate watches the window
// ---------------------------------------------------------------------------

@interface BrwsrView : NSView <NSTextInputClient>
@property(nonatomic, assign) brwsr::CocoaWindow* state;
@end

@interface BrwsrWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) brwsr::CocoaWindow* state;
@end

@interface BrwsrAppTarget : NSObject
@property(nonatomic, assign) brwsr::CocoaWindow* state;
- (void)quit:(id)sender;
@end

@interface BrwsrFrameClock : NSObject
@property(nonatomic, assign) std::atomic<uint64_t>* ticks;
- (void)tick:(CADisplayLink*)link;
@end

namespace brwsr {

namespace {

constexpr short kWakeSubtype = 0x6272; // an application-defined event that only ends a wait

std::atomic<bool> g_app_ready{false};
std::atomic<bool> g_wake_pending{false};

uint64_t event_ms(NSEvent* e) { return static_cast<uint64_t>(e.timestamp * 1000.0); }

std::string utf8(NSString* s) {
    const char* c = s ? s.UTF8String : nullptr;
    return c ? std::string(c) : std::string();
}

// The layer that shows software frames as IOSurfaces
CALayer* frame_layer() {
    CALayer* layer = [CALayer layer];
    layer.opaque = YES;
    layer.contentsGravity = kCAGravityResize;
    layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    layer.actions = @{@"contents": [NSNull null], @"bounds": [NSNull null], @"position": [NSNull null]};
    return layer;
}

std::mutex      g_display_mu;
DisplayGeometry g_display;

// Screen and window in points from the top left of the main screen, as screen and window.screenX report them
void update_display_geometry(NSWindow* window) {
    NSScreen* screen = window.screen ?: NSScreen.mainScreen;
    NSScreen* main = NSScreen.screens.firstObject;
    if (!screen || !main) return;
    const CGFloat top = NSMaxY(main.frame);
    const NSRect all = screen.frame, work = screen.visibleFrame, frame = window.frame;
    const auto i = [](CGFloat v) { return static_cast<int>(std::lround(v)); };
    std::lock_guard lock(g_display_mu);
    g_display = {i(all.size.width), i(all.size.height), i(work.size.width), i(work.size.height),
                 i(work.origin.x), i(top - NSMaxY(work)), i(frame.size.width), i(frame.size.height),
                 i(frame.origin.x), i(top - NSMaxY(frame))};
}

uint32_t flags_of(NSEvent* e) { return static_cast<uint32_t>(e.modifierFlags); }
uint32_t pressed_buttons() { return macos::buttons_mask(static_cast<uint32_t>([NSEvent pressedMouseButtons])); }

} // namespace

DisplayGeometry display_geometry() {
    std::lock_guard lock(g_display_mu);
    return g_display;
}

struct CocoaWindow {
    NSWindow* __strong            window = nil;
    BrwsrView* __strong           view = nil;
    BrwsrWindowDelegate* __strong delegate = nil;
    BrwsrAppTarget* __strong      app_target = nil;
    CAMetalLayer* __strong        metal = nil;
    CADisplayLink* __strong       link = nil;
    BrwsrFrameClock* __strong     clock = nil;
    std::atomic<uint64_t>         ticks{0};

    // Software frames go to the layer as IOSurfaces, rotated so none is written while shown
    IOSurfaceRef surfaces[3] = {nullptr, nullptr, nullptr};
    int          surface_w = 0, surface_h = 0;
    int          next_surface = 0;

    std::vector<InputEvent> pending;
    int   w = 1280, h = 800;
    float scale = 1.0f;
    bool  fullscreen = false;
    macos::WheelState wheel;

    // The pointer over the view, as set_cursor() last named it
    std::string       cursor_name;
    NSCursor* __strong cursor = nil;
    bool              cursor_hidden = false;

    void push(InputEvent&& ie) { pending.push_back(std::move(ie)); }

    void update_size() {
        const NSSize sz = view.bounds.size;
        w = std::max(1, static_cast<int>(sz.width));
        h = std::max(1, static_cast<int>(sz.height));
        scale = window ? static_cast<float>(window.backingScaleFactor) : 1.0f;
        if (metal) {
            metal.contentsScale = scale;
            metal.drawableSize = CGSizeMake(w * scale, h * scale);
        }
    }

    // Runs the event loop until the display link fires once, at most 50 ms; input stays queued for the next poll
    void wait_vsync() {
        if (!link) return;
        const uint64_t before = ticks.load(std::memory_order_acquire);
        link.paused = NO;
        NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:0.05];
        while (ticks.load(std::memory_order_acquire) == before && limit.timeIntervalSinceNow > 0) {
            @autoreleasepool {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:limit];
            }
        }
        link.paused = YES;
    }

    void release_surfaces() {
        for (IOSurfaceRef& s : surfaces) {
            if (s) CFRelease(s);
            s = nullptr;
        }
        surface_w = surface_h = 0;
    }
};

} // namespace brwsr

using brwsr::InputEvent;
using brwsr::KeyCode;
using BrwsrEvent = brwsr::EventType; // Carbon has an EventType of its own

@implementation BrwsrFrameClock
- (void)tick:(CADisplayLink*)link {
    (void)link;
    if (_ticks) _ticks->fetch_add(1, std::memory_order_release);
}
@end

@implementation BrwsrAppTarget
- (void)quit:(id)sender {
    (void)sender;
    if (!_state) return;
    InputEvent ie;
    ie.type = BrwsrEvent::Quit;
    _state->push(std::move(ie));
}
@end

@implementation BrwsrWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    InputEvent ie;
    ie.type = BrwsrEvent::Quit;
    if (_state) _state->push(std::move(ie));
    return NO; // the main loop leaves and destroys the window
}
- (void)resized {
    if (!_state) return;
    const int ow = _state->w, oh = _state->h;
    const float os = _state->scale;
    _state->update_size();
    brwsr::update_display_geometry(_state->window);
    if (ow == _state->w && oh == _state->h && os == _state->scale) return;
    InputEvent ie;
    ie.type = BrwsrEvent::Resize;
    ie.x = _state->w;
    ie.y = _state->h;
    _state->push(std::move(ie));
}
- (void)windowDidResize:(NSNotification*)n { (void)n; [self resized]; }
- (void)windowDidChangeBackingProperties:(NSNotification*)n { (void)n; [self resized]; }
- (void)windowDidMove:(NSNotification*)n { (void)n; if (_state) brwsr::update_display_geometry(_state->window); }
- (void)windowDidChangeScreen:(NSNotification*)n { (void)n; if (_state) brwsr::update_display_geometry(_state->window); }
- (void)windowDidEnterFullScreen:(NSNotification*)n { (void)n; if (_state) _state->fullscreen = true; }
- (void)windowDidExitFullScreen:(NSNotification*)n { (void)n; if (_state) _state->fullscreen = false; }
@end

@implementation BrwsrView {
    NSString* _marked; // an unfinished composition (dead keys, input methods)
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { (void)e; return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)resetCursorRects {
    [self addCursorRect:self.bounds cursor:(_state && _state->cursor) ? _state->cursor : NSCursor.arrowCursor];
}

- (void)point:(NSEvent*)e into:(InputEvent&)ie {
    const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    ie.fx = static_cast<float>(p.x);
    ie.fy = static_cast<float>(p.y);
    ie.x = static_cast<int>(ie.fx);
    ie.y = static_cast<int>(ie.fy);
    brwsr::macos::set_modifiers(ie, brwsr::flags_of(e));
    ie.timestamp_ms = brwsr::event_ms(e);
}

- (void)button:(NSEvent*)e type:(BrwsrEvent)type {
    if (!_state) return;
    InputEvent ie;
    ie.type = type;
    [self point:e into:ie];
    ie.button = brwsr::macos::mouse_button(static_cast<int>(e.buttonNumber), brwsr::flags_of(e));
    ie.clicks = static_cast<uint8_t>(std::clamp<NSInteger>(e.clickCount, 1, 255));
    ie.buttons_mask = brwsr::pressed_buttons();
    if (type == BrwsrEvent::MouseDown) ie.buttons_mask |= ie.button == 0 ? 1u : ie.button == 2 ? 2u : 4u;
    _state->push(std::move(ie));
}

- (void)motion:(NSEvent*)e {
    if (!_state) return;
    InputEvent ie;
    ie.type = BrwsrEvent::MouseMove;
    [self point:e into:ie];
    ie.buttons_mask = brwsr::pressed_buttons();
    _state->push(std::move(ie));
}

- (void)mouseDown:(NSEvent*)e { [self button:e type:BrwsrEvent::MouseDown]; }
- (void)mouseUp:(NSEvent*)e { [self button:e type:BrwsrEvent::MouseUp]; }
- (void)rightMouseDown:(NSEvent*)e { [self button:e type:BrwsrEvent::MouseDown]; }
- (void)rightMouseUp:(NSEvent*)e { [self button:e type:BrwsrEvent::MouseUp]; }
- (void)otherMouseDown:(NSEvent*)e { [self button:e type:BrwsrEvent::MouseDown]; }
- (void)otherMouseUp:(NSEvent*)e { [self button:e type:BrwsrEvent::MouseUp]; }
- (void)mouseMoved:(NSEvent*)e { [self motion:e]; }
- (void)mouseDragged:(NSEvent*)e { [self motion:e]; }
- (void)rightMouseDragged:(NSEvent*)e { [self motion:e]; }
- (void)otherMouseDragged:(NSEvent*)e { [self motion:e]; }

- (void)scrollWheel:(NSEvent*)e {
    if (!_state) return;
    InputEvent ie;
    ie.type = BrwsrEvent::MouseWheel;
    [self point:e into:ie];
    ie.buttons_mask = brwsr::pressed_buttons();
    if (!brwsr::macos::translate_wheel(ie, _state->wheel, e.hasPreciseScrollingDeltas, e.scrollingDeltaX, e.scrollingDeltaY))
        return;
    _state->push(std::move(ie));
}

- (void)magnifyWithEvent:(NSEvent*)e {
    if (!_state) return;
    InputEvent ie;
    ie.type = BrwsrEvent::PinchZoom;
    [self point:e into:ie];
    ie.pinch_scale = std::max(0.1f, 1.0f + static_cast<float>(e.magnification));
    _state->push(std::move(ie));
}

- (void)smartMagnifyWithEvent:(NSEvent*)e {
    if (!_state) return;
    InputEvent ie;
    ie.type = BrwsrEvent::SmartZoom;
    [self point:e into:ie];
    _state->push(std::move(ie));
}

- (void)key:(NSEvent*)e down:(BOOL)down {
    InputEvent ie;
    ie.type = down ? BrwsrEvent::KeyDown : BrwsrEvent::KeyUp;
    ie.repeat = down && e.ARepeat;
    ie.timestamp_ms = brwsr::event_ms(e);
    const uint32_t flags = brwsr::flags_of(e);
    NSString* with_option = (flags & brwsr::macos::kModOption)
        ? [e charactersByApplyingModifiers:e.modifierFlags & (NSEventModifierFlagShift | NSEventModifierFlagOption)] : nil;
    brwsr::macos::translate_key(ie, e.keyCode, flags, brwsr::utf8(e.characters), brwsr::utf8(e.charactersIgnoringModifiers),
                                brwsr::utf8(with_option));
    _state->push(std::move(ie));
}

- (void)keyDown:(NSEvent*)e {
    if (!_state) return;
    [self key:e down:YES];
    // Text comes through the input system: dead keys, Option characters and input methods compose there.
    // Command and Control combinations are shortcuts and type nothing.
    const NSEventModifierFlags f = e.modifierFlags;
    if (!(f & (NSEventModifierFlagCommand | NSEventModifierFlagControl))) [self interpretKeyEvents:@[e]];
}

- (void)keyUp:(NSEvent*)e {
    if (_state) [self key:e down:NO];
}

// Command combinations reach keyDown only when no menu item takes them
- (BOOL)performKeyEquivalent:(NSEvent*)e {
    if (!_state || self.window.firstResponder != self) return NO;
    if ([[NSApp mainMenu] performKeyEquivalent:e]) return YES;
    [self keyDown:e];
    return YES;
}

- (void)flagsChanged:(NSEvent*)e {
    if (!_state) return;
    InputEvent ie;
    ie.timestamp_ms = brwsr::event_ms(e);
    if (brwsr::macos::translate_modifier_key(ie, e.keyCode, brwsr::flags_of(e))) _state->push(std::move(ie));
}

// NSTextInputClient: committed text becomes TextInput, compositions wait until they are finished
- (void)insertText:(id)string replacementRange:(NSRange)range {
    (void)range;
    _marked = nil;
    NSString* s = [string isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString*)string string] : (NSString*)string;
    if (!_state) return;
    InputEvent ie;
    ie.type = BrwsrEvent::TextInput;
    ie.text = brwsr::utf8(s);
    if (!brwsr::macos::is_text(ie.text)) return;
    _state->push(std::move(ie));
}
- (void)doCommandBySelector:(SEL)selector { (void)selector; } // the keys were reported as KeyDown
- (void)setMarkedText:(id)string selectedRange:(NSRange)sel replacementRange:(NSRange)range {
    (void)sel; (void)range;
    NSString* s = [string isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString*)string string] : (NSString*)string;
    _marked = s.length ? [s copy] : nil;
}
- (void)unmarkText { _marked = nil; }
- (NSRange)selectedRange { return NSMakeRange(NSNotFound, 0); }
- (NSRange)markedRange { return _marked ? NSMakeRange(0, _marked.length) : NSMakeRange(NSNotFound, 0); }
- (BOOL)hasMarkedText { return _marked != nil; }
- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actual {
    (void)range; (void)actual;
    return nil;
}
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return @[]; }
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actual {
    (void)range; (void)actual;
    const NSRect r = [self convertRect:NSMakeRect(0, 0, 1, 20) toView:nil];
    return self.window ? [self.window convertRectToScreen:r] : r;
}
- (NSUInteger)characterIndexForPoint:(NSPoint)p { (void)p; return NSNotFound; }
@end

namespace brwsr {

struct PlatformWindow::Impl : CocoaWindow {};

PlatformWindow::PlatformWindow() : _impl(std::make_unique<Impl>()) {}
PlatformWindow::~PlatformWindow() { destroy(); }

namespace {

void build_menu(BrwsrAppTarget* target) {
    if ([NSApp mainMenu]) return;
    NSMenu* bar = [NSMenu new];
    NSMenuItem* app_item = [NSMenuItem new];
    [bar addItem:app_item];
    NSMenu* app_menu = [NSMenu new];
    NSString* name = [[NSProcessInfo processInfo] processName];
    [app_menu addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
    NSMenuItem* others = [app_menu addItemWithTitle:@"Hide Others" action:@selector(hideOtherApplications:) keyEquivalent:@"h"];
    others.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
    [app_menu addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [app_menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* quit = [app_menu addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(quit:) keyEquivalent:@"q"];
    quit.target = target;
    app_item.submenu = app_menu;

    NSMenuItem* view_item = [NSMenuItem new];
    [bar addItem:view_item];
    NSMenu* view_menu = [[NSMenu alloc] initWithTitle:@"View"];
    NSMenuItem* fs = [view_menu addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
    fs.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
    view_item.submenu = view_menu;

    NSMenuItem* win_item = [NSMenuItem new];
    [bar addItem:win_item];
    NSMenu* win_menu = [[NSMenu alloc] initWithTitle:@"Window"];
    [win_menu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [win_menu addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
    win_item.submenu = win_menu;
    NSApp.windowsMenu = win_menu;
    NSApp.mainMenu = bar;
}

// Hands one AppKit event to its window; our own wake events only end the wait
void dispatch(NSEvent* e) {
    if (e.type == NSEventTypeApplicationDefined && e.subtype == kWakeSubtype) {
        g_wake_pending.store(false, std::memory_order_release);
        return;
    }
    [NSApp sendEvent:e];
}

} // namespace

bool PlatformWindow::create(const std::string& title, int width, int height, bool want_gl) {
    (void)want_gl;
    @autoreleasepool {
        CocoaWindow& s = *_impl;
        [NSApplication sharedApplication];
        if (!g_app_ready.load(std::memory_order_acquire)) {
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            s.app_target = [BrwsrAppTarget new];
            build_menu(s.app_target);
            [NSApp finishLaunching];
        }
        s.app_target.state = &s;

        const NSRect frame = NSMakeRect(0, 0, std::max(1, width), std::max(1, height));
        const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        s.window = [[NSWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
        if (!s.window) return false;
        s.window.releasedWhenClosed = NO;
        s.window.title = [NSString stringWithUTF8String:title.c_str()] ?: @"brwsr";
        s.window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
        s.window.acceptsMouseMovedEvents = YES;
        s.window.backgroundColor = NSColor.blackColor;

        s.view = [[BrwsrView alloc] initWithFrame:frame];
        s.view.state = &s;
        // A layer-hosting view: the layer shows our frames and AppKit never draws into it
        s.view.layer = frame_layer();
        s.view.wantsLayer = YES;
        s.view.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
        s.window.contentView = s.view;

        s.delegate = [BrwsrWindowDelegate new];
        s.delegate.state = &s;
        s.window.delegate = s.delegate;
        [s.window center];
        [s.window makeFirstResponder:s.view];
        [s.window makeKeyAndOrderFront:nil];
        if (@available(macOS 14.0, *)) {
            [NSApp activate];
        } else {
            [NSApp activateIgnoringOtherApps:YES];
        }
        s.update_size();
        update_display_geometry(s.window);

        // Frames are paced by the display: 120 Hz on ProMotion panels
        if (@available(macOS 14.0, *)) {
            s.clock = [BrwsrFrameClock new];
            s.clock.ticks = &s.ticks;
            s.link = [s.view displayLinkWithTarget:s.clock selector:@selector(tick:)];
            s.link.preferredFrameRateRange = CAFrameRateRangeMake(60.0f, 120.0f, 120.0f);
            s.link.paused = YES;
            [s.link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
        }
        g_wake_pending.store(false, std::memory_order_release);
        g_app_ready.store(true, std::memory_order_release);
    }
    return true;
}

void PlatformWindow::destroy() {
    @autoreleasepool {
        CocoaWindow& s = *_impl;
        if (s.link) {
            [s.link invalidate];
            s.link = nil;
        }
        s.clock = nil;
        s.release_surfaces();
        if (s.cursor_hidden) [NSCursor unhide];
        s.cursor_hidden = false;
        if (s.window) {
            s.window.delegate = nil;
            s.view.state = nullptr;
            [s.window orderOut:nil];
            [s.window close];
        }
        s.metal = nil;
        s.view = nil;
        s.delegate = nil;
        s.window = nil;
        if (s.app_target) s.app_target.state = nullptr;
    }
}

void PlatformWindow::set_title(const std::string& title) {
    if (!_impl->window) return;
    @autoreleasepool {
        NSString* t = [NSString stringWithUTF8String:title.c_str()];
        if (t) _impl->window.title = t;
    }
}

namespace {

NSCursor* cursor_of(std::string_view name) {
    if (name == "pointer") return NSCursor.pointingHandCursor;
    if (name == "grab") return NSCursor.openHandCursor;
    if (name == "grabbing") return NSCursor.closedHandCursor;
    if (name == "text") return NSCursor.IBeamCursor;
    if (name == "vertical-text") return NSCursor.IBeamCursorForVerticalLayout;
    if (name == "crosshair" || name == "cell") return NSCursor.crosshairCursor;
    if (name == "not-allowed" || name == "no-drop") return NSCursor.operationNotAllowedCursor;
    if (name == "copy") return NSCursor.dragCopyCursor;
    if (name == "alias") return NSCursor.dragLinkCursor;
    if (name == "context-menu") return NSCursor.contextualMenuCursor;
    if (name == "n-resize" || name == "s-resize" || name == "ns-resize" || name == "row-resize") return NSCursor.resizeUpDownCursor;
    if (name == "e-resize" || name == "w-resize" || name == "ew-resize" || name == "col-resize") return NSCursor.resizeLeftRightCursor;
    return NSCursor.arrowCursor;
}

} // namespace

void PlatformWindow::set_cursor(std::string_view name) {
    CocoaWindow& s = *_impl;
    if (!s.view || name == s.cursor_name) return;
    s.cursor_name = name;
    const bool hide = name == "none";
    if (hide != s.cursor_hidden) {
        if (hide) [NSCursor hide];
        else [NSCursor unhide];
        s.cursor_hidden = hide;
    }
    if (hide) return;
    s.cursor = cursor_of(name);
    [s.cursor set];
    [s.window invalidateCursorRectsForView:s.view];
}

void PlatformWindow::set_fullscreen(bool fullscreen) {
    if (_impl->window && fullscreen != _impl->fullscreen) [_impl->window toggleFullScreen:nil];
    _impl->fullscreen = fullscreen; // the delegate confirms it once the animation is done
}

bool PlatformWindow::is_fullscreen() const { return _impl->fullscreen; }

bool PlatformWindow::has_gl() const { return false; }
bool PlatformWindow::has_vsync() const { return _impl->link != nil || _impl->metal != nil; }
int  PlatformWindow::width() const { return _impl->w; }
int  PlatformWindow::height() const { return _impl->h; }
float PlatformWindow::backing_scale() const { return _impl->scale; }

#ifdef BRWSR_HAS_METAL
void* PlatformWindow::metal_layer() const {
    CocoaWindow& s = *_impl;
    if (!s.view) return nullptr;
    if (!s.metal) {
        s.metal = [CAMetalLayer layer];
        s.metal.opaque = YES;
        s.metal.framebufferOnly = YES;
        s.metal.contentsGravity = kCAGravityTopLeft;
        s.metal.actions = @{@"contents": [NSNull null], @"bounds": [NSNull null], @"position": [NSNull null]};
        s.release_surfaces();
        s.view.layer = s.metal;
        s.view.wantsLayer = YES;
        s.update_size();
    }
    return (__bridge void*)s.metal;
}
#endif

void PlatformWindow::poll_events(std::vector<InputEvent>& out) {
    @autoreleasepool {
        while (NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast]
                                                  inMode:NSDefaultRunLoopMode dequeue:YES]) {
            dispatch(e);
        }
    }
    CocoaWindow& s = *_impl;
    if (out.empty()) {
        out.swap(s.pending);
    } else {
        out.insert(out.end(), std::make_move_iterator(s.pending.begin()), std::make_move_iterator(s.pending.end()));
    }
    s.pending.clear();
}

void PlatformWindow::wait_events(std::vector<InputEvent>& out, int timeout_ms) {
    if (_impl->pending.empty()) {
        @autoreleasepool {
            NSDate* until = [NSDate dateWithTimeIntervalSinceNow:std::max(0, timeout_ms) / 1000.0];
            if (NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until
                                                   inMode:NSDefaultRunLoopMode dequeue:YES]) {
                dispatch(e);
            }
        }
    }
    poll_events(out);
}

void PlatformWindow::wake_event_loop() {
    if (!g_app_ready.load(std::memory_order_acquire)) return;
    if (g_wake_pending.exchange(true, std::memory_order_acq_rel)) return;
    @autoreleasepool {
        // postEvent:atStart: may be called from any thread
        NSEvent* e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0
                                       timestamp:0 windowNumber:0 context:nil subtype:kWakeSubtype data1:0 data2:0];
        if (e) [NSApp postEvent:e atStart:NO];
        else g_wake_pending.store(false, std::memory_order_release);
    }
}

void PlatformWindow::swap_gl() {}

void PlatformWindow::present_rgba(const uint8_t* rgba, int w, int h) {
    CocoaWindow& s = *_impl;
    if (!s.view || !rgba || w <= 0 || h <= 0) return;
    if (s.metal) { // the Metal compositor did not start on the layer it asked for
        s.metal = nil;
        s.view.layer = frame_layer();
    }
    if (s.surface_w != w || s.surface_h != h) {
        s.release_surfaces();
        NSDictionary* props = @{
            (__bridge id)kIOSurfaceWidth: @(w),
            (__bridge id)kIOSurfaceHeight: @(h),
            (__bridge id)kIOSurfaceBytesPerElement: @4,
            (__bridge id)kIOSurfaceBytesPerRow: @(IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, static_cast<size_t>(w) * 4)),
            (__bridge id)kIOSurfacePixelFormat: @(static_cast<uint32_t>('BGRA')),
        };
        for (IOSurfaceRef& surf : s.surfaces) surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!s.surfaces[0] || !s.surfaces[1] || !s.surfaces[2]) {
            s.release_surfaces();
            return;
        }
        s.surface_w = w;
        s.surface_h = h;
    }
    // The window server may still be scanning out the last frames: take one it has let go
    IOSurfaceRef surf = s.surfaces[s.next_surface];
    for (int i = 0; i < 3; ++i) {
        IOSurfaceRef cand = s.surfaces[(s.next_surface + i) % 3];
        if (!IOSurfaceIsInUse(cand)) {
            surf = cand;
            s.next_surface = (s.next_surface + i) % 3;
            break;
        }
    }
    s.next_surface = (s.next_surface + 1) % 3;

    IOSurfaceLock(surf, 0, nullptr);
    // RGBA bytes to the BGRA layout Core Animation composites without another conversion
    vImage_Buffer src{const_cast<uint8_t*>(rgba), static_cast<vImagePixelCount>(h), static_cast<vImagePixelCount>(w),
                      static_cast<size_t>(w) * 4};
    vImage_Buffer dst{IOSurfaceGetBaseAddress(surf), static_cast<vImagePixelCount>(h), static_cast<vImagePixelCount>(w),
                      IOSurfaceGetBytesPerRow(surf)};
    static const uint8_t to_bgra[4] = {2, 1, 0, 3};
    vImagePermuteChannels_ARGB8888(&src, &dst, to_bgra, kvImageNoFlags);
    IOSurfaceUnlock(surf, 0, nullptr);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    s.view.layer.contents = (__bridge id)surf;
    [CATransaction commit];

    s.wait_vsync(); // the display takes the frame
}

void PlatformWindow::wait_vsync() { _impl->wait_vsync(); }

void PlatformWindow::sleep_ms(int ms) {
    ::usleep(static_cast<useconds_t>(std::max(0, ms)) * 1000u);
}

// Without a window (headless runs, tests) the system pasteboard is left alone, as SDL does
namespace {
std::string g_fallback_clipboard;
}

std::string PlatformWindow::get_clipboard_text() {
    if (!g_app_ready.load(std::memory_order_acquire)) return g_fallback_clipboard;
    @autoreleasepool {
        return utf8([[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString]);
    }
}

void PlatformWindow::set_clipboard_text(std::string_view text) {
    g_fallback_clipboard.assign(text.data(), text.size());
    if (!g_app_ready.load(std::memory_order_acquire)) return;
    @autoreleasepool {
        NSString* s = [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
        if (!s) return;
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:s forType:NSPasteboardTypeString];
    }
}

// ---------------------------------------------------------------------------
// Audio: the default output unit pulls interleaved float stereo from fill
// ---------------------------------------------------------------------------

struct PlatformAudio::Impl {
    Fill fill;
    AudioComponentInstance unit = nullptr;

    static OSStatus render(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32,
                           UInt32 frames, AudioBufferList* io) {
        static_cast<Impl*>(ref)->fill(static_cast<float*>(io->mBuffers[0].mData), frames);
        return noErr;
    }

    void dispose() {
        AudioComponentInstanceDispose(unit);
        unit = nullptr;
    }
};

PlatformAudio::PlatformAudio() : _impl(std::make_unique<Impl>()) {}
PlatformAudio::~PlatformAudio() { close(); }

bool PlatformAudio::open(uint32_t sample_rate, Fill fill) {
    close();
    Impl& a = *_impl;
    a.fill = std::move(fill);

    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
    if (!comp || AudioComponentInstanceNew(comp, &a.unit) != noErr) {
        a.unit = nullptr;
        return false;
    }
    // The unit converts the rate to the device
    AudioStreamBasicDescription fmt{};
    fmt.mSampleRate = sample_rate ? sample_rate : 48000;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mChannelsPerFrame = 2;
    fmt.mBitsPerChannel = 32;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = 2 * sizeof(float);
    fmt.mBytesPerPacket = fmt.mBytesPerFrame;
    AURenderCallbackStruct cb{&Impl::render, &a};
    if (AudioUnitSetProperty(a.unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof(fmt)) != noErr ||
        AudioUnitSetProperty(a.unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof(cb)) != noErr ||
        AudioUnitInitialize(a.unit) != noErr) {
        a.dispose();
        return false;
    }
    if (AudioOutputUnitStart(a.unit) != noErr) {
        AudioUnitUninitialize(a.unit);
        a.dispose();
        return false;
    }
    return true;
}

void PlatformAudio::close() {
    Impl& a = *_impl;
    if (!a.unit) return;
    AudioOutputUnitStop(a.unit); // waits for a render in progress: fill is not called after it
    AudioUnitUninitialize(a.unit);
    a.dispose();
}

} // namespace brwsr
