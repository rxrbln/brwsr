// Browser engine shell: navigation, chrome UI, resource loading, layout, and JS orchestration
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/gl_renderer.h"
#include "gfx/image.h"
#include "gfx/sw_raster.h"
#include "html/dom.h"
#include "js/js_engine.h"
#include "layout/layout.h"
#include "net/http.h"
#include "platform/platform.h"

#include <memory>
#include <string>
#include <vector>

namespace brwsr {

class Browser {
public:
    static constexpr float kChromeHeight = 44.0f;

    Browser(int width = 1280, int height = 800, bool headless = false);

    bool navigate(std::string_view url_str, bool push_history = true);
    bool load_html(std::string_view html, const Url& base_url);
    void go_back();
    void go_forward();
    void reload();

    void resize(int width, int height);
    bool handle_event(const InputEvent& ev);
    void update();

    void render_software();
    void render_gl(GlRenderer& gl);

    const DisplayList& display_list() const { return _dl; }
    const SoftwareRenderer& software_renderer() const { return _sw; }
    const Document* document() const { return _doc.get(); }
    const LayoutBox* layout_root() const { return _layout.get(); }
    std::string window_title() const;

private:
    void collect_resources(Node* node);
    void run_scripts(Node* node);
    void paint_chrome(DisplayList& dl);
    void clamp_scroll();
    void update_hover(int mx, int my);
    void handle_click(int mx, int my);

    int  _w = 1280, _h = 800;
    bool _headless = false;

    HttpClient _http;
    FontEngine _fonts;
    JsEngine   _js;
    SoftwareRenderer _sw;

    Url _current_url;
    std::vector<Url> _history;
    int _history_idx = -1;

    std::unique_ptr<Document> _doc;
    std::vector<Stylesheet> _author_sheets;
    StyleMap _styles;
    ImageCache _images;
    std::unique_ptr<LayoutBox> _layout;
    DisplayList _dl;

    float _scroll_y = 0.0f;
    float _content_h = 0.0f;
    bool  _url_focused = false;
    std::string _url_input;
    Node* _hovered_node = nullptr;
    std::string _status_text;
};

} // namespace brwsr
