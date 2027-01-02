// The boxes in which a page asks the user: alert(), confirm(), prompt(), leaving a page, print()
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "browser/address_bar.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "platform/platform.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace brwsr {

struct Dialog {
    enum class Kind : uint8_t { Alert, Confirm, Prompt, Leave, Print, Handler };
    Kind kind = Kind::Alert;
    std::string title;      // who asks
    std::string message;    // lines end with \n
    std::string text;       // Prompt: what stands in the field
    bool may_block = false; // offers to stop further dialogs of the page
};

struct DialogAnswer {
    bool accepted = false;
    bool block = false;
    std::string text;
};

// Shows a dialog and waits for the answer of the user
using DialogHandler = std::function<DialogAnswer(const Dialog&)>;

// How long dialogs have held up this thread. Time limits of the browser do not count it
int64_t& paused_ms();

// One of them in the window, with keyboard, mouse and touch
class DialogBox {
public:
    explicit DialogBox(Dialog d);
    void paint(std::vector<DrawCmd>& dst, FontEngine& fonts, Rect area);
    bool handle(FontEngine& fonts, const InputEvent& ev); // true once the user has answered
    bool tick(float dt) { return _field.tick_drag(dt); }
    bool selecting() const { return _field.scrolling_selection(); }
    DialogAnswer answer() const;

private:
    enum class Part : uint8_t { None, Field, Yes, No, Block };
    Part part_at(float x, float y) const;
    Part next_part(bool backwards) const;
    bool has(Part p) const;
    bool activate(Part p);
    void lay_out(FontEngine& fonts, Rect area);

    Dialog _d;
    AddressBar _field;
    Part _focus = Part::Yes, _pressed = Part::None;
    bool _accepted = false, _block = false;
    Rect _area, _box, _field_box, _yes, _no, _check;
    std::vector<std::string> _title, _lines; // as they fit
    float _laid_out_for = -1.0f;
};

// The text in lines of this width; what is beyond max_lines ends with an ellipsis
std::vector<std::string> wrapped_lines(FontEngine& fonts, std::string_view text, float width, const TextFont& font, size_t max_lines);

} // namespace brwsr
