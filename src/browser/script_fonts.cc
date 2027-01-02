// The fonts of a document for its scripts: CSS Font Loading 3
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

namespace brwsr {

namespace {

constexpr uint32_t kUnused = 0x80000000u; // scope of the fonts of a frame that are loaded, but not in document.fonts

// For the same rule again, when the sheets were read anew
std::string rule_key(const FontFaceDecl& d) {
    std::string key = std::to_string(d.scope) + '\n' + d.family + '\n' + (d.italic ? "i" : "") + (d.upright ? "u" : "");
    for (const float v : {d.weight_min, d.weight_max, d.stretch_min, d.stretch_max, d.size, d.ascent, d.descent, d.line_gap}) key += ' ' + std::to_string(v);
    for (const bool b : {d.auto_weight, d.auto_stretch, d.auto_style}) key += b ? 'a' : '-';
    for (const auto& [lo, hi] : d.ranges) key += ' ' + std::to_string(lo) + '-' + std::to_string(hi);
    for (const auto& url : d.urls) key += '\n' + url;
    return key;
}

FontFaceDecl scoped(FontFaceDecl d, uint32_t frame, bool used) {
    d.scope = (d.scope >> 32) << 32 | (used ? frame : frame | kUnused);
    return d;
}

} // namespace

void Browser::declare_script_fonts(std::vector<FontFaceDecl>& decls) {
    std::erase_if(_script_fonts, [&](const auto& f) { return f.second.document != font_document(f.second.frame); }); // of documents that left
    // Rules that scripts know already keep their number
    if (!_css_font_numbers.empty())
        for (CssFont& f : _css_fonts) if (const auto it = _css_font_numbers.find(rule_key(f.decl)); it != _css_font_numbers.end()) f.number = it->second;
    for (const auto& [number, f] : _script_fonts) {
        if (!f.used && !f.wanted) continue;
        decls.push_back(scoped(f.decl, f.frame, f.used));
        for (const std::string& key : f.decl.urls)
            if (is_local_font(key)) continue;
            else if (std::string url = key.substr(f.document.size()); Url::parse(url).valid) _font_sources.emplace(key, FontSource{f.frame, std::move(url)});
    }
}

uint64_t Browser::script_font(Document& doc, JsEngine::FontQuery& q) {
    using Op = JsEngine::FontQuery::Op;
    const ResourceScope scope = resource_scope(doc.root.get());
    if (scope.doc != &doc) return 0;
    const std::string document = font_document(scope.frame);
    auto own = _script_fonts.find(q.number);
    if (own != _script_fonts.end() && own->second.document != document) own = _script_fonts.end();
    const auto css = own != _script_fonts.end() ? _css_fonts.end()
        : std::find_if(_css_fonts.begin(), _css_fonts.end(), [&](const CssFont& f) { return q.number && f.number == q.number && f.decl.scope == font_scope(_font_page, scope.frame); });
    const auto number_of = [&](CssFont& f) {
        if (!f.number) {
            uint64_t& n = _css_font_numbers[rule_key(f.decl)];
            if (!n) n = ++_font_number;
            f.number = n;
        }
        return f.number;
    };
    const auto refresh = [&] {
        if (_in_layout_query) return;
        if (!scope.frame && doc.needs_style_recompute()) recompute_styles();
        if (doc.resources_dirty || !_fonts_synced) declare_web_fonts();
    };
    const auto load = [&](const FontFaceDecl& d) { return static_cast<uint64_t>(_fonts.font_load(d)); };

    switch (q.op) {
    case Op::Make: {
        FontFaceRule rule = font_face_rule(std::move(q.descriptors), scope.base);
        FontFaceDecl d = font_decl(rule, scope.base, csp_of(doc), scope.frame);
        const bool again = own != _script_fonts.end();
        if (again) d.urls = own->second.decl.urls;
        const uint64_t number = again ? q.number : ++_font_number;
        if (q.bytes) d.urls = {document + std::to_string(number)}; // not a URL, so that no rule can name it
        if (!rule.valid || rule.family.empty() || d.urls.empty()) return 0;
        ScriptFont& f = _script_fonts[number];
        f.frame = scope.frame;
        f.document = document;
        f.decl = std::move(d);
        if (q.bytes) {
            f.wanted = true;
            _fonts.add_font(scoped(f.decl, f.frame, false));
            _fonts.finish_font(f.decl.urls[0], FontEngine::prepare_font(q.bytes->data(), q.bytes->size()));
            note_glyph_units();
        } else if (f.used || f.wanted) {
            declare_web_fonts();
        }
        return number;
    }
    case Op::Use:
    case Op::Unuse:
        if (own == _script_fonts.end() || own->second.used == (q.op == Op::Use)) return 0;
        own->second.used = q.op == Op::Use;
        own->second.wanted |= !own->second.used; // keeps the file
        if (own->second.used) _fonts.add_font(scoped(own->second.decl, scope.frame, true));
        else declare_web_fonts();
        note_glyph_units();
        doc.dirty_layout = true;
        return 1;
    case Op::Load:
    case Op::State: {
        if (own == _script_fonts.end() && css == _css_fonts.end()) return 0;
        const bool script = own != _script_fonts.end();
        if (script && q.op == Op::Load && !own->second.used && !std::exchange(own->second.wanted, true)) _fonts.add_font(scoped(own->second.decl, scope.frame, false));
        const FontFaceDecl d = script ? scoped(own->second.decl, scope.frame, own->second.used) : css->decl;
        if (q.op == Op::Load) {
            _fonts.want_font(d);
            _font_watch.emplace(scope.frame, _fonts.web_font_generation());
        }
        return load(d);
    }
    case Op::Rules:
        refresh();
        for (CssFont& f : _css_fonts)
            if (f.decl.scope == font_scope(_font_page, scope.frame)) q.rules.push_back({number_of(f), load(f.decl), f.descriptors});
        return 1;
    case Op::For: {
        ComputedStyle st;
        if (!parse_font_shorthand(q.font, st)) return 0;
        refresh();
        if (!st.font_families) return 1;
        FontFamilyList families = *st.font_families;
        families.scope = font_scope(_font_page, scope.frame);
        families.axes = st.font_axes;
        for (const FontFaceDecl& d : _fonts.fonts_for(q.text, st.font_weight, st.font_italic, families)) {
            for (CssFont& f : _css_fonts) if (f.decl == d) { q.numbers.push_back(number_of(f)); break; }
            for (const auto& [number, f] : _script_fonts) if (f.used && scoped(f.decl, f.frame, true) == d) { q.numbers.push_back(number); break; }
        }
        return 1;
    }
    case Op::Watch:
        // Layout shows which fonts are needed
        if (q.number && !scope.frame) flush_layout();
        _font_watch.emplace(scope.frame, _fonts.web_font_generation());
        return _fonts.loading_fonts(font_scope(_font_page, scope.frame)) || _fonts.loading_fonts(font_scope(_font_page, scope.frame | kUnused));
    }
    return 0;
}

void Browser::step_script_fonts() {
    if (_font_watch.empty() || !_doc) return;
    if (load_wanted_fonts()) _doc->dirty_layout = true;
    const uint64_t now = _fonts.web_font_generation();
    std::vector<uint32_t> changed;
    for (auto& [frame, told] : _font_watch) if (std::exchange(told, now) != now) changed.push_back(frame);
    for (const uint32_t frame : changed)
        if (const ResourceScope scope = resource_scope(frame); scope.doc) _js.fonts_changed(scope.doc->root.get());
}

} // namespace brwsr
