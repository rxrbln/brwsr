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
#include "gfx/tile_cache.h"
#include "html/dom.h"
#include "js/js_engine.h"
#include "layout/layout.h"
#include "net/http.h"
#include "platform/platform.h"

#include <memory>
#include <string>
#include <unordered_set>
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

    // Advances smooth scroll easing, JS timers, and optional idle overscan tile pre-rendering.
    // Returns true if a frame redraw/present is needed.
    bool tick_frame(bool allow_idle_prerender = true);
    bool needs_redraw() const;

    void set_scroll_y(float y);
    void scroll_by(float dy, bool smooth = true);
    float scroll_y() const { return _scroll_y; }
    float target_scroll_y() const { return _target_scroll_y; }

    void render_software();
    void render_gl(GlRenderer& gl);

    const DisplayList& display_list() const { return _dl; }
    const SoftwareRenderer& software_renderer() const { return _sw; }
    const TileCache& tile_cache() const { return _tiles; }
    const Document* document() const { return _doc.get(); }
    const LayoutBox* layout_root() const { return _layout.get(); }
    std::string window_title() const;

private:
    void collect_resources(Node* node);
    void sync_stylesheets();
    void collect_visible_images();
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
    TileCache  _tiles;

    Url _current_url;
    std::vector<Url> _history;
    int _history_idx = -1;

    std::unique_ptr<Document> _doc;
    std::vector<Stylesheet> _author_sheets;
    std::vector<std::string> _loaded_sheet_keys;
    StyleMap _styles;
    ImageCache _images;
    std::unique_ptr<LayoutBox> _layout;
    DisplayList _dl;

    std::unordered_set<uint32_t>    _executed_scripts;
    std::unordered_set<std::string> _seen_module_urls;
    std::unordered_set<uint32_t>    _fired_links;
    size_t                          _total_ext_scripts = 0;

    float _scroll_y = 0.0f;
    float _target_scroll_y = 0.0f;
    int   _scroll_dir = 1; // +1 down, -1 up (biases overscan pre-rendering)
    float _content_h = 0.0f;
    bool  _dirty_chrome = true;
    bool  _dirty_present = true;
    bool  _url_focused = false;
    std::string _url_input;
    Node* _hovered_node = nullptr;
    std::string _status_text;
};

} // namespace brwsr
