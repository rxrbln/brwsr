// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/text.h"
#include "core/str.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdlib>

namespace brwsr {

// Shared by the threaded desktop host and the single-threaded browser.
// Both endpoints are byte offsets at the ends of grapheme clusters.
class AddressBar {
public:
    const std::string& text() const { return value; }
    void set(std::string_view url) {
        pressed = false;
        menu = {};
        value.assign(url);
        scroll_x = 0;
        anchor = caret = value.size();
    }
    void select_all() { anchor = 0; caret = value.size(); }

    void insert(std::string_view text) {
        const size_t start = std::min(anchor, caret);
        value.replace(start, std::max(anchor, caret) - start, text.empty() ? "" : text.data(), text.size());
        anchor = caret = start + text.size();
    }

    bool handle_key(const InputEvent& ev) {
        const size_t start = std::min(anchor, caret);
        const size_t end = std::max(anchor, caret);
        if (ev.primary()) {
            switch (ev.key) {
            case KeyCode::CharA:
                select_all();
                return true;
            case KeyCode::CharC:
            case KeyCode::CharX:
                if (start != end) {
                    PlatformWindow::set_clipboard_text(std::string_view(value).substr(start, end - start));
                    if (ev.key == KeyCode::CharX) insert({});
                } else if (ev.key == KeyCode::CharC && !value.empty()) {
                    PlatformWindow::set_clipboard_text(value);
                }
                return true;
            case KeyCode::CharV: {
                const auto clip = PlatformWindow::get_clipboard_text();
                auto line = trim_view(clip);
                line = trim_view(line.substr(0, line.find_first_of("\r\n")));
                if (!line.empty()) insert(line);
                return true;
            }
            default: break;
            }
        }
#ifdef __APPLE__
        // Command moves to the ends of the line and Option by words, as in every macOS text field
        if (ev.meta || ev.alt) {
            const bool left = ev.key == KeyCode::Left || ev.key == KeyCode::Backspace;
            const size_t from = ev.shift ? caret : (left ? start : end);
            const size_t to = ev.meta ? (left ? 0 : value.size()) : (left ? word_left(from) : word_right(from));
            if (ev.key == KeyCode::Backspace || ev.key == KeyCode::Delete) {
                if (start == end) anchor = to;
                insert({});
                return true;
            }
            if (ev.key == KeyCode::Left || ev.key == KeyCode::Right) {
                caret = to;
                if (!ev.shift) anchor = caret;
                return true;
            }
        }
#endif
        switch (ev.key) {
        case KeyCode::Home: caret = 0; break;
        case KeyCode::End: caret = value.size(); break;
        case KeyCode::Left: caret = !ev.shift && start != end ? start : previous(caret); break;
        case KeyCode::Right: caret = !ev.shift && start != end ? end : next(caret); break;
        case KeyCode::Backspace:
        case KeyCode::Delete:
            if (start == end) anchor = ev.key == KeyCode::Backspace ? previous(caret) : next(caret);
            insert({});
            return true;
        default: return false;
        }
        if (!ev.shift) anchor = caret;
        return true;
    }

    void press(FontEngine& fonts, const InputEvent& ev, bool focused) {
        pressed = true;
        dragging = false;
        press_x = pointer_x = ev.x;
        drag_time = 0;
        if (!focused) scroll_x = 0;
        if (!ev.shift && (ev.clicks == 2 || ev.clicks == 3) && !value.empty()) {
            if (ev.clicks == 3) select_all();
            else select_word(hit_test(fonts, ev.x, true));
            drag_anchor = anchor;
            return;
        }
        const size_t pos = hit_test(fonts, ev.x);
        drag_anchor = focused && ev.shift ? anchor : pos;
        if (!focused) {
            // Keep the start of a long URL under the pointer for a second click.
            anchor = value.size();
            caret = 0;
        } else {
            anchor = drag_anchor;
            caret = pos;
        }
    }

    bool handle_drag(FontEngine& fonts, const InputEvent& ev) {
        if (!pressed) return false;
        if (ev.type == EventType::MouseDown || ev.type == EventType::KeyDown ||
            ev.type == EventType::TextInput || ev.type == EventType::Resize) {
            pressed = false;
            return false;
        }
        const bool release = ev.type == EventType::MouseUp && ev.button == 0;
        if (!release && ev.type != EventType::MouseMove) return false;
#ifndef BRWSR_KRNL
        // Recover if the window lost the release while the pointer was outside.
        if (!release && !(ev.buttons_mask & 1u)) {
            pressed = false;
            return false;
        }
#endif
        pointer_x = ev.x;
        if (dragging || std::abs(pointer_x - press_x) >= 3) {
            dragging = true;
            anchor = drag_anchor;
            caret = hit_test(fonts, pointer_x);
        }
        if (release) pressed = false;
        return true;
    }

    bool scrolling_selection() const {
        return pressed && dragging && ((pointer_x < bounds.x + 10 && caret > 0) ||
                                       (pointer_x >= bounds.x + bounds.w - 10 && caret < value.size()));
    }

    // Continue extending a selection while the pointer rests past either edge.
    bool tick_drag(float dt) {
        if (!scrolling_selection()) return false;
        const bool left = pointer_x < bounds.x + 10;
        const size_t before = caret;
        drag_time += dt;
        while (drag_time >= 0.02f) {
            drag_time -= 0.02f;
            caret = left ? previous(caret) : next(caret);
        }
        return caret != before;
    }

    void paint(std::vector<DrawCmd>& dst, FontEngine& fonts, Rect box, bool focused) const {
        bounds = {box.x - 10, box.y, box.w + 20, box.h};
        DisplayList::push_clip_into(dst, box);
        // Keep the first press on a long URL anchored to the visible text.
        const float offset = !focused ? 0 : (pressed && !dragging ? scroll_x : scroll(fonts, box.w));
        if (focused) {
            if (anchor != caret) {
                for (const auto& [left, right] : fonts.text_parts(value, std::min(anchor, caret), std::max(anchor, caret), font()))
                    DisplayList::fill_rect_into(dst, {box.x + left - offset, box.y + 4, right - left, 20}, Color::rgb(29, 78, 160));
            } else {
                DisplayList::fill_rect_into(dst, {box.x + fonts.text_x(value, caret, font()) - offset, box.y + 5, 1, 18}, Color::rgb(241, 245, 249));
            }
        }
        DrawCmd cmd;
        cmd.op = DrawOp::Text;
        cmd.rect = {box.x - offset, box.y, box.w + offset, box.h};
        cmd.text = value;
        cmd.color = Color::rgb(241, 245, 249);
        cmd.font_size = font_size;
        cmd.font_family = FontFamily::Mono;
        cmd.flow = font().flow;
        dst.push_back(std::move(cmd));
        DisplayList::pop_clip_into(dst);
    }

    enum class MenuResult { Pass, Consumed, Opened, Changed, Edited, Dismissed };

    MenuResult handle_menu(const InputEvent& ev, bool focused, int width, int height) {
        if (ev.type == EventType::MouseUp && ev.button == menu_button) {
            menu_button = -1;
            return MenuResult::Consumed;
        }
        if (ev.type == EventType::MouseDown && ev.button == 2 && bounds.contains(ev.x, ev.y)) {
            if (!focused) select_all();
            menu = {std::clamp(float(ev.x), 0.0f, std::max(0.0f, width - menu_width)),
                    std::min(bounds.y + bounds.h + 3, std::max(0.0f, height - menu_height)),
                    menu_width, menu_height};
            can_paste = !trim_view(PlatformWindow::get_clipboard_text()).empty();
            hover = -1;
            menu_button = ev.button;
            return MenuResult::Opened;
        }
        if (menu.empty()) return MenuResult::Pass;
        if (ev.type == EventType::MouseMove || ev.type == EventType::MouseDown) {
            int row = -1;
            if (menu.contains(ev.x, ev.y) && ev.y >= menu.y + 4 && ev.y < menu.y + menu.h - 4)
                row = int((ev.y - menu.y - 4) / row_height);
            if (ev.type == EventType::MouseMove) {
                if (hover == row) return MenuResult::Consumed;
                hover = row;
                return MenuResult::Changed;
            }
            menu_button = ev.button;
            menu = {};
            if (ev.button == 0 && row >= 0 && row < item_count && enabled(row)) {
                InputEvent shortcut{};
                shortcut.set_primary(true);
                shortcut.key = items[row].key;
                handle_key(shortcut);
                return shortcut.key == KeyCode::CharX || shortcut.key == KeyCode::CharV
                    ? MenuResult::Edited : MenuResult::Changed;
            }
            return MenuResult::Changed;
        }
        if (ev.type == EventType::KeyDown || ev.type == EventType::TextInput ||
            ev.type == EventType::Resize || ev.type == EventType::MouseWheel) {
            menu = {};
            if (ev.type == EventType::KeyDown && ev.key == KeyCode::Escape) return MenuResult::Changed;
            return MenuResult::Dismissed;
        }
        return MenuResult::Pass;
    }

    void paint_menu(std::vector<DrawCmd>& dst) const {
        if (menu.empty()) return;
        DisplayList::fill_rect_into(dst, menu, Color::rgb(71, 85, 105), 6);
        DisplayList::fill_rect_into(dst, {menu.x + 1, menu.y + 1, menu.w - 2, menu.h - 2},
                                    Color::rgb(15, 23, 42), 5);
        for (int i = 0; i < item_count; ++i) {
            const float y = menu.y + 4 + i * row_height;
            if (i == hover && enabled(i))
                DisplayList::fill_rect_into(dst, {menu.x + 4, y, menu.w - 8, row_height},
                                            Color::rgb(37, 99, 235), 4);
            DrawCmd label;
            label.op = DrawOp::Text;
            label.rect = {menu.x + 12, y + 5, menu.w - 24, row_height - 6};
            label.text = items[i].label;
            label.color = enabled(i) ? Color::rgb(241, 245, 249) : Color::rgb(148, 163, 184);
            label.font_size = 13;
            dst.push_back(std::move(label));
        }
    }

private:
    struct Item { const char* label; KeyCode key; };
    static constexpr Item items[] = {{"Cut", KeyCode::CharX}, {"Copy", KeyCode::CharC},
                                     {"Paste", KeyCode::CharV}, {"Select All", KeyCode::CharA}};
    static constexpr int item_count = sizeof(items) / sizeof(items[0]);
    static constexpr float menu_width = 150, row_height = 26, menu_height = item_count * row_height + 8;
    mutable Rect bounds;
    Rect menu;
    int hover = -1, menu_button = -1;
    bool can_paste = false;

    bool enabled(int row) const {
        if (row < 0 || row >= item_count) return false;
        switch (items[row].key) {
        case KeyCode::CharX: return anchor != caret;
        case KeyCode::CharV: return can_paste;
        default: return !value.empty();
        }
    }

    static constexpr float font_size = 13;
    std::string value;
    size_t anchor = 0, caret = 0;
    mutable float scroll_x = 0;

    bool pressed = false, dragging = false;
    int press_x = 0, pointer_x = 0;
    size_t drag_anchor = 0;
    float drag_time = 0;

    // Treat URL delimiters as separate targets. Walk UTF-8 boundaries even
    // when a hostname or path contains non-ASCII letters.
    void select_word(size_t pos) {
        auto is_word = [&](size_t i) { return word_char(i); };
        anchor = pos == value.size() ? previous(pos) : pos;
        caret = next(anchor);
        if (!is_word(anchor)) return;
        while (anchor && is_word(previous(anchor))) anchor = previous(anchor);
        while (caret < value.size() && is_word(caret)) caret = next(caret);
    }

    size_t hit_test(FontEngine& fonts, float window_x, bool character = false) const {
        return fonts.text_at(value, window_x - bounds.x - 10 + scroll_x, font(), character);
    }

    size_t previous(size_t i) const { return previous_grapheme(value, i); }
    size_t next(size_t i) const { return next_grapheme(value, i); }
    TextFont font() const { return {FontFamily::Mono, font_size, 400, false, nullptr, {}, {TextDirection::FromLeft}}; }
    bool word_char(size_t i) const {
        const char c = value[i];
        return is_ascii_alpha(c) || is_ascii_digit(c) || c == '_' || static_cast<unsigned char>(c) >= 0x80;
    }
#ifdef __APPLE__
    // Option+arrow: to the start of this or the previous word, or past the end of the next one
    size_t word_left(size_t i) const {
        while (i && !word_char(previous(i))) i = previous(i);
        while (i && word_char(previous(i))) i = previous(i);
        return i;
    }
    size_t word_right(size_t i) const {
        while (i < value.size() && !word_char(i)) i = next(i);
        while (i < value.size() && word_char(i)) i = next(i);
        return i;
    }
#endif
    float scroll(FontEngine& fonts, float width) const {
        // Keep the text stationary while the caret moves inside the viewport.
        const float x = fonts.text_x(value, caret, font());
        const float visible = std::max(0.0f, width - 2);
        scroll_x = std::clamp(scroll_x, std::max(0.0f, x - visible), x);
        if (scroll_x > 0)
            scroll_x = std::min(scroll_x, std::max(0.0f, fonts.measure_text(value, FontFamily::Mono, font_size, 400, false, nullptr, font().flow) - visible));
        return scroll_x;
    }
};

} // namespace brwsr
