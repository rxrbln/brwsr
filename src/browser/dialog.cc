// The boxes in which a page asks the user: alert(), confirm(), prompt(), leaving a page, print()
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/dialog.h"

#include "core/text.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace brwsr {
namespace {

constexpr float kPad = 18.0f, kLine = 20.0f, kButtonH = 32.0f, kGap = 12.0f;

TextFont font_of(bool bold) { return {FontFamily::Sans, 14.0f, bold ? 700 : 400, false, nullptr, {}, {}}; }

void text_into(std::vector<DrawCmd>& dst, std::string text, Rect r, Color color, bool bold) {
    DrawCmd cmd;
    cmd.op = DrawOp::Text;
    cmd.rect = r;
    cmd.text = std::move(text);
    cmd.color = color;
    cmd.font_size = font_of(bold).size_px;
    cmd.font_weight = font_of(bold).weight;
    dst.push_back(std::move(cmd));
}

const char* yes_label(Dialog::Kind k) { return k == Dialog::Kind::Leave ? "Leave" : k == Dialog::Kind::Handler ? "Allow" : "OK"; }
const char* no_label(Dialog::Kind k) { return k == Dialog::Kind::Leave ? "Stay" : k == Dialog::Kind::Handler ? "Block" : "Cancel"; }
constexpr const char* kBlockLabel = "No more dialogs from this page";

} // namespace

int64_t& paused_ms() {
    static thread_local int64_t ms = 0;
    return ms;
}

std::vector<std::string> wrapped_lines(FontEngine& fonts, std::string_view text, float width, const TextFont& font, size_t max_lines) {
    std::vector<std::string> lines;
    for (size_t at = 0; at <= text.size() && max_lines;) {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string_view rest = text.substr(at, end - at);
        do {
            if (lines.size() == max_lines) { // there is more
                lines.back() += "\xE2\x80\xA6";
                return lines;
            }
            std::string_view part = rest; // no line is longer, however long the text is
            if (part.size() > 4096) part = part.substr(0, next_grapheme(part, 4095));
            size_t cut = part.size();
            if (cut < rest.size() || fonts.measure_text(part, font.family, font.size_px, font.weight, font.italic) > width) {
                cut = fonts.text_at(part, width, font, true);
                const size_t space = rest.rfind(' ', cut);
                if (space != rest.npos && space > 0) cut = space;
                else if (cut == 0) cut = next_grapheme(rest, 0);
            }
            lines.emplace_back(rest.substr(0, cut));
            rest.remove_prefix(cut);
            while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
        } while (!rest.empty());
        at = end + 1;
    }
    return lines;
}

DialogBox::DialogBox(Dialog d) : _d(std::move(d)) {
    _field.set(_d.text);
    _field.select_all();
    if (_d.kind == Dialog::Kind::Prompt) _focus = Part::Field;
}

bool DialogBox::has(Part p) const {
    switch (p) {
    case Part::Field: return _d.kind == Dialog::Kind::Prompt;
    case Part::Yes: return true;
    case Part::No: return _d.kind != Dialog::Kind::Alert && _d.kind != Dialog::Kind::Print;
    case Part::Block: return _d.may_block;
    default: return false;
    }
}

DialogBox::Part DialogBox::next_part(bool backwards) const {
    int at = static_cast<int>(_focus);
    do at = (at + (backwards ? 4 : 1)) % 5; while (!has(static_cast<Part>(at)));
    return static_cast<Part>(at);
}

DialogBox::Part DialogBox::part_at(float x, float y) const {
    const std::pair<Part, const Rect*> parts[] = {{Part::Field, &_field_box}, {Part::Yes, &_yes}, {Part::No, &_no}, {Part::Block, &_check}};
    for (const auto& [part, r] : parts)
        if (has(part) && r->contains(x, y)) return part;
    return Part::None;
}

bool DialogBox::activate(Part p) {
    if (p == Part::Block) _block = !_block;
    _accepted = p == Part::Yes || p == Part::Field;
    return p == Part::Yes || p == Part::No || p == Part::Field;
}

DialogAnswer DialogBox::answer() const { return {_accepted, _block, _field.text()}; }

bool DialogBox::handle(FontEngine& fonts, const InputEvent& ev) {
    if (has(Part::Field)) {
        if (_field.handle_drag(fonts, ev)) return false;
        if (_field.handle_menu(ev, _focus == Part::Field, static_cast<int>(_area.x + _area.w), static_cast<int>(_area.y + _area.h)) != AddressBar::MenuResult::Pass) {
            if (ev.type == EventType::MouseDown) _focus = Part::Field;
            return false;
        }
    }
    const bool touch = ev.type == EventType::TouchDown || ev.type == EventType::TouchUp;
    const float x = touch ? ev.fx : static_cast<float>(ev.x), y = touch ? ev.fy : static_cast<float>(ev.y);
    switch (ev.type) {
    case EventType::MouseDown:
    case EventType::TouchDown:
        if (!touch && ev.button != 0) return false;
        _pressed = part_at(x, y);
        if (_pressed == Part::Field && !touch) _field.press(fonts, ev, _focus == Part::Field);
        if (_pressed != Part::None) _focus = _pressed;
        return false;
    case EventType::MouseUp:
    case EventType::TouchUp: {
        const Part pressed = std::exchange(_pressed, Part::None);
        return pressed != Part::None && pressed != Part::Field && pressed == part_at(x, y) && activate(pressed);
    }
    case EventType::TouchCancel:
        _pressed = Part::None;
        return false;
    case EventType::TextInput:
        if (_focus == Part::Field) _field.insert(ev.text);
        return false;
    case EventType::KeyDown:
        if (ev.key == KeyCode::Escape) return activate(has(Part::No) ? Part::No : Part::Yes);
        if (ev.key == KeyCode::Tab) _focus = next_part(ev.shift);
        else if (ev.key == KeyCode::Return) return activate(_focus);
        else if (_focus == Part::Field) _field.handle_key(ev);
        else if (ev.key == KeyCode::Space) return activate(_focus);
        else if (ev.key == KeyCode::Left || ev.key == KeyCode::Right) _focus = next_part(ev.key == KeyCode::Left);
        return false;
    default:
        return false;
    }
}

void DialogBox::lay_out(FontEngine& fonts, Rect area) {
    const float w = std::max(40.0f, std::min(460.0f, area.w - 16.0f)), inner = std::max(10.0f, w - 2 * kPad);
    const float fixed = 2 * kPad + kGap + kButtonH + (has(Part::Field) ? 28.0f + kGap : 0.0f) + (has(Part::Block) ? kLine + kGap : 0.0f);
    _title = wrapped_lines(fonts, _d.title, inner, font_of(true), 2);
    const float title_h = static_cast<float>(_title.size()) * kLine + kGap;
    const float room = std::max(kLine, std::min(area.h - 16.0f, 560.0f) - fixed - title_h);
    _lines = wrapped_lines(fonts, _d.message, inner, font_of(false), static_cast<size_t>(room / kLine));
    _area = area;
    const float h = fixed + title_h + static_cast<float>(_lines.size()) * kLine;
    _box = {std::floor(area.x + (area.w - w) * 0.5f), std::floor(area.y + std::max(4.0f, std::min(48.0f, (area.h - h) * 0.5f))), w, h};
    float y = _box.y + kPad + title_h + static_cast<float>(_lines.size()) * kLine + kGap;
    const float left = _box.x + kPad;
    if (has(Part::Field)) {
        _field_box = {left, y, inner, 28.0f};
        y += 28.0f + kGap;
    }
    if (has(Part::Block)) {
        _check = {left, y, inner, kLine};
        y += kLine + kGap;
    }
    const float bw = std::min(96.0f, (inner - 8.0f) * 0.5f);
    _yes = {_box.x + w - kPad - bw, y, bw, kButtonH};
    _no = {_yes.x - 8.0f - bw, y, bw, kButtonH};
}

void DialogBox::paint(std::vector<DrawCmd>& dst, FontEngine& fonts, Rect area) {
    if (_laid_out_for != area.w || area.h != _area.h || area.y != _area.y) lay_out(fonts, area);
    _laid_out_for = area.w;
    const Color ink = Color::rgb(241, 245, 249), line = Color::rgb(71, 85, 105), blue = Color::rgb(37, 99, 235), ring = Color::rgb(147, 197, 253);
    DisplayList::fill_rect_into(dst, area, Color::rgba(2, 6, 23, 110));
    DisplayList::fill_rect_into(dst, {_box.x - 1, _box.y - 1, _box.w + 2, _box.h + 2}, line, 11.0f);
    DisplayList::fill_rect_into(dst, _box, Color::rgb(15, 23, 42), 10.0f);
    DisplayList::push_clip_into(dst, _box);
    const float left = _box.x + kPad, inner = _box.w - 2 * kPad;
    float y = _box.y + kPad;
    for (const std::string& s : _title) {
        text_into(dst, s, {left, y, inner, kLine}, ink, true);
        y += kLine;
    }
    y += kGap;
    for (const std::string& s : _lines) {
        text_into(dst, s, {left, y, inner, kLine}, Color::rgb(203, 213, 225), false);
        y += kLine;
    }
    if (has(Part::Field)) {
        DisplayList::fill_rect_into(dst, {_field_box.x - 1, _field_box.y - 1, _field_box.w + 2, _field_box.h + 2}, _focus == Part::Field ? ring : line, 6.0f);
        DisplayList::fill_rect_into(dst, _field_box, Color::rgb(30, 41, 59), 5.0f);
        _field.paint(dst, fonts, {_field_box.x + 10, _field_box.y, _field_box.w - 20, _field_box.h}, _focus == Part::Field);
    }
    if (has(Part::Block)) {
        const Rect mark = {_check.x, _check.y + 2, 16, 16};
        DisplayList::fill_rect_into(dst, mark, _focus == Part::Block ? ring : line, 4.0f);
        DisplayList::fill_rect_into(dst, {mark.x + 1, mark.y + 1, 14, 14}, Color::rgb(30, 41, 59), 3.0f);
        if (_block) DisplayList::fill_rect_into(dst, {mark.x + 4, mark.y + 4, 8, 8}, ring, 2.0f);
        text_into(dst, kBlockLabel, {mark.x + 24, _check.y, _check.w - 24, kLine}, ink, false);
    }
    const auto button = [&](Part part, const Rect& r, const char* label, Color fill) {
        if (!has(part)) return;
        if (_focus == part) DisplayList::fill_rect_into(dst, {r.x - 2, r.y - 2, r.w + 4, r.h + 4}, ring, 8.0f);
        DisplayList::fill_rect_into(dst, r, fill, 6.0f);
        const float w = fonts.measure_text(label, FontFamily::Sans, 14.0f, 700, false);
        text_into(dst, label, {r.x + (r.w - w) * 0.5f, r.y + 6, r.w, kLine}, ink, true);
    };
    button(Part::Yes, _yes, yes_label(_d.kind), blue);
    button(Part::No, _no, no_label(_d.kind), Color::rgb(51, 65, 85));
    DisplayList::pop_clip_into(dst);
    if (has(Part::Field)) _field.paint_menu(dst);
}

} // namespace brwsr
