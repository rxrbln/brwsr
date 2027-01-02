// CSS Layout engine implementation (Block, Inline, Floats, Flexbox, Grid, Table, SVG, Positioning)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "layout/layout.h"
#include "layout/columns.h"
#include "layout/field_text.h"
#include "layout/space3d.h"
#include "unicode/bidi.h"
#include "unicode/text.h"
#include "core/line_breaks.h"
#include "core/memory_profile.h"
#include "core/stack.h"
#include "core/str.h"
#include "core/text.h"
#include "core/url.h"
#include "gfx/form_controls.h"
#include "gfx/layer_ops.h"
#include "gfx/paint.h"
#include "gfx/path_raster.h"
#include "gfx/svg.h"
#include "gfx/svg_file.h"
#include "gfx/svg_filter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#ifndef BRWSR_KRNL
#include <mutex>
#include <unordered_set>
#endif

namespace brwsr {

namespace {

// Collapse spaces/tabs to single space while preserving explicit '\n' newlines (for white-space: pre-line)
std::string collapse_spaces_keep_newlines(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in_sp = false;
    for (char c : s) {
        if (c == '\r') continue;
        if (c == '\n') {
            if (!out.empty() && out.back() == ' ') out.pop_back();
            out.push_back('\n');
            in_sp = true; // trim leading spaces after newline
        } else if (c == ' ' || c == '\t' || c == '\f') {
            if (!in_sp) { out.push_back(' '); in_sp = true; }
        } else {
            out.push_back(c);
            in_sp = false;
        }
    }
    return out;
}

// Where characters as users see them begin: out[0] = 0, out[k] = end of the k-th one
void collect_clusters(std::string_view s, std::vector<size_t>& out) {
    out.assign(1, 0);
    while (out.back() < s.size()) out.push_back(next_grapheme(s, out.back()));
}

bool is_ascii(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

// Content hash for <svg> rasterization caching across compute_layout() calls
void hash_fnv1a_bytes(uint64_t& h, std::string_view s) {
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    h ^= 0xFFu;
    h *= 1099511628211ull;
}

// Calls f(start, length) for each ID in the url(#id) of a value.
template <class F>
void for_each_url_id(std::string_view val, F&& f) {
    size_t p = 0;
    while (p < val.size()) {
        size_t pos = val.find("url(", p);
        if (pos == std::string_view::npos) break;
        pos += 4;
        while (pos < val.size() && (is_ascii_space(val[pos]) || val[pos] == '"' || val[pos] == '\'')) ++pos;
        if (pos < val.size() && val[pos] == '#') {
            ++pos;
            size_t st = pos;
            while (pos < val.size() && val[pos] != ')' && val[pos] != '"' && val[pos] != '\'' && !is_ascii_space(val[pos])) ++pos;
            if (pos > st) f(st, pos - st);
        }
        p = pos;
    }
}

// What the style of an <svg> in a page says about its picture: a new place, transform or opacity of its box changes nothing there
template <class F>
void for_each_outer_svg_property(const Node* svg, F&& f) {
    const auto add = [&](const std::string& name, const std::string& value) { if (!is_svg_box_property(name)) f(name, value); };
    for (const auto& kv : svg->attrs) if (kv.first != "style") add(kv.first, kv.second);
    if (svg->svg_css) for (const auto& kv : *svg->svg_css) add(kv.first, kv.second);
    else if (const std::string* style = svg->find_attr_lower("style"))
        for (const Declaration& d : parse_inline_style(*style)) if (draws_svg(d.prop_id)) add(d.property, d.value);
    if (svg->svg_shown) for (const auto& kv : *svg->svg_shown) add(kv.first, kv.second);
}

// Calls f(name, value) for the attributes of an element of an <svg> and the rules of the page for it.
template <class F>
void for_each_svg_property(const Node* n, F&& f) {
    for (const auto& kv : n->attrs) f(kv.first, kv.second);
    if (n->svg_css) for (const auto& kv : *n->svg_css) f(kv.first, kv.second);
    if (n->svg_shown) for (const auto& kv : *n->svg_shown) f(kv.first, kv.second);
}

bool is_svg_href(std::string_view name) { return ascii_ieq(name, "href") || ascii_ieq(name, "xlink:href"); }

// An element that an <svg> refers to, in the page or in a file
struct SvgRef {
    std::shared_ptr<const Image> file;
    std::string id;
    bool own_page = false; // named by its address

    const SvgDocument* doc() const { return file ? file->svg_doc.get() : nullptr; }
    const Node* target(const Document* page) const {
        return file ? svg_file_target(*file->svg_doc, id) : page ? page->get_element_by_id(id) : nullptr;
    }
};

std::string own_page_id(const Node* use) {
    const std::string_view href = svg_href(use);
    return Url::percent_decode(href.substr(std::min(href.size(), href.find('#') + 1)));
}

// Those of one element, which is in `file` or in the page
void collect_svg_refs(const Node* n, const std::shared_ptr<const Image>& file, std::vector<SvgRef>& refs) {
    if (auto other = svg_file_of(n, file ? file->svg_doc.get() : nullptr)) {
        const std::string_view href = svg_href(n);
        const size_t hash = href.find('#');
        refs.push_back({std::move(other), hash == std::string_view::npos ? std::string() : Url::percent_decode(href.substr(hash + 1))});
    } else if (!file && is_own_page(n)) {
        refs.push_back({nullptr, own_page_id(n), true});
    }
    for_each_svg_property(n, [&](const std::string& name, const std::string& text) {
        if (!is_svg_href(name)) return for_each_url_id(text, [&](size_t at, size_t len) { refs.push_back({file, text.substr(at, len)}); });
        const std::string_view value = trim_view(text);
        if (value.size() > 1 && value[0] == '#') refs.push_back({file, std::string(value.substr(1))});
    });
}

// Returns whether it is the same for all variables, and no other file has a part of it
bool hash_svg_tree(const Node* top, const std::shared_ptr<const Image>& file, const CustomPropMap* vars, const FontEngine& fonts, uint64_t& h, std::vector<SvgRef>& refs,
                   std::unordered_set<const Node*>& seen, bool outer = false) {
    bool fixed = true;
    std::string value;
    walk_nodes(top, false, [&](const Node* n) {
        h ^= static_cast<uint64_t>(n->type);
        h *= 1099511628211ull;
        if (n->is_element()) {
            if (!n->id_attr().empty()) seen.insert(n);
            hash_fnv1a_bytes(h, n->tag);
            if (n->tag == "use" && !svg_href(n).empty() && svg_href(n)[0] != '#') fixed = false; // that file may arrive later
            const auto add = [&](const std::string& name, const std::string& text) {
                hash_fnv1a_bytes(h, name);
                hash_fnv1a_bytes(h, text);
                if (contains_var(text)) {
                    fixed = false;
                    value.clear();
                    replace_vars(text, vars, value);
                    hash_fnv1a_bytes(h, value);
                }
            };
            if (outer && n == top) for_each_outer_svg_property(n, add);
            else for_each_svg_property(n, add);
            if (n->tag == "foreignobject" || (takes_svg_picture(n) && !svg_href(n).empty() && !ascii_istarts_with(svg_href(n), "data:"))) {
                h = (h ^ reinterpret_cast<uintptr_t>(n->media_image.get())) * 1099511628211ull;
                fixed = false;
            }
            if (n->svg_mask) {
                for (const auto& image : n->svg_mask->images) h = (h ^ reinterpret_cast<uintptr_t>(image.get())) * 1099511628211ull;
                fixed = false;
            }
            collect_svg_refs(n, file, refs);
            if (const SvgFont* f = n->svg_font.get()) {
                for (const float v : {f->size, f->spacing.letter, f->spacing.word, static_cast<float>(f->weight), static_cast<float>(f->italic), static_cast<float>(f->family)})
                    hash_fnv1a_bytes(h, std::string_view(reinterpret_cast<const char*>(&v), sizeof v));
                h = (h ^ (f->families ? f->families->key() : 0u)) * 1099511628211ull;
                h = (h ^ fonts.font_cache_key(f->family, f->weight, f->italic, f->families.get())) * 1099511628211ull;
            }
        } else if (n->is_text()) {
            hash_fnv1a_bytes(h, n->text);
        }
    });
    return fixed;
}

// Everything that decides what an <svg> looks like, with what it refers to elsewhere; `files` tells if that is in other files
uint64_t hash_svg(const Node* svg, const CustomPropMap* vars, const FontEngine& fonts, bool* files = nullptr, std::unordered_set<const Node*>* targets = nullptr) {
    const Document* const doc = svg->connected ? svg->owner_doc : nullptr;
    if (doc) {
        auto& kept = doc->_svg_hashes;
        const uint64_t fonts_gen = fonts.web_font_generation();
        if (kept.fonts_gen != fonts_gen) kept = {fonts_gen, {}};
        else if (const auto it = kept.of.find(svg->id); it != kept.of.end() && !targets)
            if (const auto& k = it->second; !k.refers || (k.svg_gen == doc->_svg_gen && k.names_gen == doc->_names_gen)) return k.hash;
    }
    uint64_t h = 14695981039346656037ull;
    std::vector<SvgRef> refs;
    std::unordered_set<const Node*> seen;
    bool keep = hash_svg_tree(svg, nullptr, vars, fonts, h, refs, seen, doc && svg->tag == "svg");
    for (size_t i = 0; i < refs.size(); ++i) {
        const SvgRef ref = refs[i]; // the list grows
        if (files && (ref.file || ref.own_page)) *files = true;
        const Node* target = ref.target(svg->owner_doc);
        if (targets && target && !ref.file) targets->insert(target);
        if (target && seen.insert(target).second) keep = hash_svg_tree(target, ref.file, vars, fonts, h, refs, seen) && in_svg(target) && keep;
    }
    if (doc && keep) doc->_svg_hashes.of.insert_or_assign(svg->id, Document::SvgHashes::Hash{h, doc->_svg_gen, doc->_names_gen, !refs.empty()});
    return h;
}

struct SvgCacheKey {
    uint64_t content_hash;
    int w;
    int h;
    bool open; // overflow: visible
    SvgColors colors;
    bool operator==(const SvgCacheKey& o) const = default;
};

struct SvgCacheKeyHash {
    size_t operator()(const SvgCacheKey& k) const noexcept {
        uint64_t h = k.content_hash;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.w)) * 2654435761ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.h)) * 40503ull;
        auto rgba = [](Color c) {
            return (static_cast<uint32_t>(c.r) << 24) | (static_cast<uint32_t>(c.g) << 16) | (static_cast<uint32_t>(c.b) << 8) | c.a;
        };
        h ^= ((static_cast<uint64_t>(rgba(k.colors.current)) << 32) | rgba(k.colors.fill)) * 11400714819323198485ull;
        h += k.colors.fill_is_current + 2u * k.open + 4u * k.colors.dark;
        return static_cast<size_t>(h ^ (h >> 32));
    }
};

struct SvgLruNode {
    SvgCacheKey key;
    std::shared_ptr<Image> img;
    Rect at; // of a <mask>
    size_t bytes = 0;
    SvgLruNode* prev = nullptr;
    SvgLruNode* next = nullptr;
};

struct SvgRasterCache {
    std::unordered_map<SvgCacheKey, std::unique_ptr<SvgLruNode>, SvgCacheKeyHash> map;
    std::unordered_map<SvgCacheKey, std::weak_ptr<Image>, SvgCacheKeyHash> later; // those to be drawn when they are shown
    size_t sweep_at = 64;
    SvgLruNode* head = nullptr; // MRU
    SvgLruNode* tail = nullptr; // LRU
    size_t total_bytes = 0;

    void unlink(SvgLruNode* n) {
        if (n->prev) n->prev->next = n->next;
        else head = n->next;
        if (n->next) n->next->prev = n->prev;
        else tail = n->prev;
        n->prev = n->next = nullptr;
    }

    void push_front(SvgLruNode* n) {
        n->prev = nullptr;
        n->next = head;
        if (head) head->prev = n;
        else tail = n;
        head = n;
    }

    void touch(SvgLruNode* n) {
        if (n == head) return;
        unlink(n);
        push_front(n);
    }

    void evict_lru() {
        if (!tail) return;
        SvgLruNode* victim = tail;
        unlink(victim);
        total_bytes = (total_bytes >= victim->bytes) ? (total_bytes - victim->bytes) : 0;
        map.erase(victim->key);
    }

    void clear() {
        head = tail = nullptr;
        total_bytes = 0;
        map.clear();
        later.clear();
    }

    void note_later(const SvgCacheKey& key, const std::shared_ptr<Image>& img) {
        later.insert_or_assign(key, img);
        if (later.size() < sweep_at) return;
        std::erase_if(later, [](const auto& kv) { return kv.second.expired(); });
        sweep_at = std::max<size_t>(64, later.size() * 2);
    }
};

#ifndef BRWSR_KRNL
std::mutex g_svg_cache_mu;
#endif
SvgRasterCache* g_svg_cache = nullptr;

// Drawn, or noted to be drawn later
std::shared_ptr<Image> lookup_svg_cached(const SvgCacheKey& key) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_svg_cache_mu);
#endif
    if (g_svg_cache) {
        auto it = g_svg_cache->map.find(key);
        if (it != g_svg_cache->map.end()) {
            g_svg_cache->touch(it->second.get());
            return it->second->img;
        }
        if (const auto at = g_svg_cache->later.find(key); at != g_svg_cache->later.end()) return at->second.lock();
    }
    return nullptr;
}

std::shared_ptr<Image> store_svg(const SvgCacheKey& key, std::shared_ptr<Image> img, const Rect& at = {}) {
    const size_t px_bytes = std::max(
        img->rgba.size(),
        static_cast<size_t>(std::max(0, img->width)) * static_cast<size_t>(std::max(0, img->height)) * 4u);
    const size_t entry_bytes = px_bytes + sizeof(Image) + sizeof(SvgLruNode) + 64u;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_svg_cache_mu);
#endif
    if (!g_svg_cache) g_svg_cache = new SvgRasterCache();
    if (auto it = g_svg_cache->map.find(key); it != g_svg_cache->map.end()) {
        g_svg_cache->touch(it->second.get());
        return it->second->img;
    }
    const size_t budget = 2 * svg_picture_bytes();
    if (entry_bytes > budget) return img;
    while (g_svg_cache->tail && g_svg_cache->total_bytes + entry_bytes > budget) {
        g_svg_cache->evict_lru();
    }
    auto lnode = std::make_unique<SvgLruNode>();
    lnode->key = key;
    lnode->img = std::move(img);
    lnode->at = at;
    lnode->bytes = entry_bytes;
    SvgLruNode* raw = lnode.get();
    g_svg_cache->map.emplace(key, std::move(lnode));
    g_svg_cache->push_front(raw);
    g_svg_cache->total_bytes += entry_bytes;
    return raw->img;
}

std::shared_ptr<Image> draw_svg_mask_cached(const SvgMaskUse& use, FontEngine& fonts, Rect& at) {
    if (!use.mask) return nullptr;
    uint64_t h = hash_svg(use.mask, use.vars.get(), fonts);
    for (const float v : {use.box.w, use.box.h, use.limit.x, use.limit.y, use.limit.w, use.limit.h, static_cast<float>(use.mode)}) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof bits);
        h = (h ^ bits) * 1099511628211ull;
    }
    const SvgCacheKey key{h, -1, -1, false, {.current = use.current}};
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_svg_cache_mu);
#endif
        if (g_svg_cache) if (const auto it = g_svg_cache->map.find(key); it != g_svg_cache->map.end()) {
            g_svg_cache->touch(it->second.get());
            at = it->second->at;
            return it->second->img;
        }
    }
    auto img = draw_svg_mask(use, &fonts, at);
    return img ? store_svg(key, std::move(img), at) : nullptr;
}

std::shared_ptr<const Node> clone_svg_subtree_detached(const Node* svg_node);

// `keep`: the same picture may be wanted again, unlike one step of an animation
std::shared_ptr<Image> rasterize_svg_cached(const Node* node, int tw, int th, bool open, const SvgColors& colors,
                                             const std::shared_ptr<const CustomPropMap>& vars, FontEngine& fonts, bool keep = true) {
    bool files = false;
    const uint64_t chash = hash_svg(node, vars.get(), fonts, &files);
    const SvgCacheKey key{chash, tw, th, open, colors};
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(g_svg_cache_mu);
#endif
        if (g_svg_cache) {
            auto it = g_svg_cache->map.find(key);
            if (it != g_svg_cache->map.end()) {
                g_svg_cache->touch(it->second.get());
                return it->second->img;
            }
        }
    }
    auto svg_img = std::make_shared<Image>();
    std::shared_ptr<const Node> copy; // has the parts of other files in it
    if (files && (copy = clone_svg_subtree_detached(node))) node = copy.get();
    if (!rasterize_svg_node(node, tw, th, colors, *svg_img, &fonts, vars, false, open)) return nullptr;
    return keep ? store_svg(key, std::move(svg_img)) : svg_img;
}

// Copies an <svg> with all that it refers to, which goes into a <defs> of its own. IDs of files get the number of the file
// before them, so that those of the page and of other files stay apart.
class SvgCloner {
public:
    explicit SvgCloner(const Document* page) : _page(page) {}

    std::shared_ptr<const Node> clone(const Node* svg) {
        auto root = copy(svg, nullptr, nullptr);
        if (!root) return nullptr;
        std::unique_ptr<Node> defs;
        for (size_t i = 0; i < _refs.size(); ++i) {
            const SvgRef ref = _refs[i]; // the list grows
            if (ref.id.empty() && !ref.file) continue;
            const std::string name = name_of(ref.doc(), ref.id);
            if (!_names.insert(name).second) continue;
            auto target = copy(ref.target(_page), ref.file, ref.file ? &name : nullptr);
            if (!target) continue;
            if (!defs) {
                defs = std::make_unique<Node>();
                defs->type = NodeType::Element;
                defs->tag = "defs";
                defs->parent = root.get();
            }
            target->parent = defs.get();
            defs->children.push_back(std::move(target));
        }
        if (defs) root->children.push_back(std::move(defs));
        return std::shared_ptr<const Node>(std::move(root));
    }

private:
    std::string name_of(const SvgDocument* file, std::string_view id) {
        if (!file) return std::string(id);
        const auto it = std::find(_files.begin(), _files.end(), file);
        const size_t number = static_cast<size_t>(it - _files.begin());
        if (it == _files.end()) _files.push_back(file);
        return '\x01' + std::to_string(number) + '\x01' + std::string(id);
    }

    // The value of a property of a file, with the new names
    std::string renamed(const SvgDocument* file, std::string_view name, const std::string& value) {
        if (name == "id") return name_of(file, value);
        if (is_svg_href(name)) {
            const std::string_view v = trim_view(value);
            return v.size() > 1 && v[0] == '#' ? '#' + name_of(file, v.substr(1)) : value;
        }
        std::string out;
        size_t done = 0;
        for_each_url_id(value, [&](size_t at, size_t len) {
            out.append(value, done, at - done);
            out += name_of(file, std::string_view(value).substr(at, len));
            done = at + len;
        });
        return out.append(value, done, std::string::npos);
    }

    std::unique_ptr<Node> copy(const Node* src, const std::shared_ptr<const Image>& file, const std::string* as) {
        if (!src || stack_low()) return nullptr;
        const SvgDocument* in = file ? file->svg_doc.get() : nullptr;
        if (in && src->is_element() && (src->tag == "style" || src->tag == "script")) return nullptr; // its rules are in svg_css
        auto dst = std::make_unique<Node>();
        dst->type = src->type;
        dst->tag = src->tag;
        dst->text = src->text;
        dst->attrs = src->attrs;
        // Intentionally leave dst->owner_doc == nullptr (zero raw pointers back into live Document!)
        if (src->is_element()) {
            collect_svg_refs(src, file, _refs);
            dst->svg_font = src->svg_font;
            if (src->svg_mask) dst->svg_mask = std::make_shared<SvgMaskPictures>(*src->svg_mask);
            if (takes_svg_picture(src) || src->tag == "foreignobject") dst->media_image = src->media_image;
            if (src->svg_css) dst->svg_css = std::make_unique<std::vector<std::pair<std::string, std::string>>>(*src->svg_css);
            if (src->svg_shown) dst->svg_shown = std::make_unique<std::vector<std::pair<std::string, std::string>>>(*src->svg_shown);
            if (in) {
                if (!dst->svg_css) { // the attributes alone, no rules of the page
                    dst->svg_css = std::make_unique<std::vector<std::pair<std::string, std::string>>>();
                    for (const auto& kv : src->attrs) if (kv.first != "style" && !kv.first.starts_with("transform")) dst->svg_css->emplace_back(kv);
                }
                for (auto* list : {&dst->attrs, dst->svg_css.get()}) for (auto& [name, value] : *list) value = renamed(in, name, value);
            }
            if (const auto other = svg_file_of(src, in)) {
                const std::string_view href = svg_href(src);
                const size_t hash = href.find('#');
                const std::string to = '#' + name_of(other->svg_doc.get(), hash == std::string_view::npos ? std::string() : Url::percent_decode(href.substr(hash + 1)));
                for (auto& [name, value] : dst->attrs) if (is_svg_href(name)) value = to;
            } else if (!in && is_own_page(src)) {
                for (auto& [name, value] : dst->attrs) if (is_svg_href(name)) value = '#' + own_page_id(src);
            }
            if (as) dst->set_attr("id", *as);
            if (const std::string_view id = dst->id_attr(); !id.empty()) _names.emplace(id);
        }
        for (const auto& ch : src->children) {
            if (auto c = copy(ch.get(), file, nullptr)) {
                c->parent = dst.get();
                dst->children.push_back(std::move(c));
            }
        }
        return dst;
    }

    const Document* _page;
    std::unordered_set<std::string> _names; // IDs in the copy
    std::vector<SvgRef> _refs;
    std::vector<const SvgDocument*> _files; // by their number
};

std::shared_ptr<const Node> clone_svg_subtree_detached(const Node* svg_node) {
    return svg_node && svg_node->is_element() ? SvgCloner(svg_node->owner_doc).clone(svg_node) : nullptr;
}

} // namespace

// CSS Content 3, 2: an element with content: url() is the picture
static bool is_img(const Node* n) { return n->shows_image || (n->tag == "img" && !n->shows_alt) || (n->is_transition_part() && (n->tag == "::view-transition-old" || n->tag == "::view-transition-new")); }

std::string apply_text_transform(std::string s, TextTransform tt) {
    switch (tt) {
    case TextTransform::Uppercase: return utf8::to_upper(s);
    case TextTransform::Lowercase: return utf8::to_lower(s);
    case TextTransform::Capitalize: return utf8::capitalized(s);
    default: return s;
    }
}

namespace {

struct FloatRect {
    float x, y, w, h;
    FloatMode side;
    float bottom() const { return y + h; }
};

// The floats of a block formatting context in tree order. What ends above a place is skipped.
class FloatList {
public:
    bool empty() const { return _v.empty(); }
    size_t size() const { return _v.size(); }
    float lowest_top() const { return _v.empty() ? kNone : _reach.back().top; }
    // Of the first `count`
    float lowest_bottom(ClearMode side, size_t count = SIZE_MAX) const {
        count = std::min(count, _v.size());
        if (!count || side == ClearMode::None) return kNone;
        const Reach& r = _reach[count - 1];
        return side == ClearMode::Left ? r.left : side == ClearMode::Right ? r.right : std::max(r.left, r.right);
    }
    void add(const FloatRect& f) {
        _v.push_back(f);
        extend(_v.size() - 1);
    }
    // Moves those from `first` on down
    void shift_from(size_t first, float dy) {
        for (size_t i = first; i < _v.size(); ++i) _v[i].y += dy;
        _reach.resize(std::min(first, _reach.size()));
        for (size_t i = _reach.size(); i < _v.size(); ++i) extend(i);
    }
    // Makes the room from left to right at y, or for a line of the height h there, smaller
    void narrow(float y, float& left, float& right, float h = 0.0f) const {
        below(y, [&](const FloatRect& f) {
            if (!beside(f, y, h)) return;
            if (f.side == FloatMode::Left) left = std::max(left, f.x + f.w);
            else right = std::min(right, f.x);
        });
    }
    // The next end of a float under y, infinite if there is none; `near`: only of those at y
    float next_bottom(float y, bool near, float h = 0.0f) const {
        float next = -kNone;
        below(y, [&](const FloatRect& f) { if (!near || beside(f, y, h)) next = std::min(next, f.bottom()); });
        return next;
    }

private:
    static bool beside(const FloatRect& f, float y, float h) { return f.w > 0.0f && (f.y <= y || f.y < y + h - 0.01f); }

    static constexpr float kNone = -std::numeric_limits<float>::infinity();
    struct Reach { float top, left, right; }; // lowest top, and lowest bottoms by side, up to an index

    void extend(size_t i) {
        Reach r = i ? _reach[i - 1] : Reach{kNone, kNone, kNone};
        r.top = std::max(r.top, _v[i].y);
        float& side = _v[i].side == FloatMode::Left ? r.left : r.right;
        side = std::max(side, _v[i].bottom());
        _reach.push_back(r);
    }
    template <class F>
    void below(float y, F&& f) const {
        for (size_t i = _v.size(); i-- > 0 && std::max(_reach[i].left, _reach[i].right) > y;)
            if (_v[i].bottom() > y) f(_v[i]);
    }

    std::vector<FloatRect> _v;
    std::vector<Reach> _reach;
};

struct DeferredOof {
    const Node* node = nullptr;
    float       static_dx = 0.0f; // static position offset relative to parent's content_box.x
    float       static_dy = 0.0f; // static position offset relative to parent's content_box.y
    bool        right = false;    // static_dx is where its right edge is: the parent goes from right to left
};

struct PendingOof {
    LayoutBox*           parent_box = nullptr;
    const Node*          node = nullptr;
    float                static_dx = 0.0f;
    float                static_dy = 0.0f;
    bool                 right = false; // as in DeferredOof
};

struct SubgridTracks {
    size_t cols = 0, rows = 0; // how many tracks it spans, 0 if the axis is its own; the sizes of rows may come later
    bool has_cols = false;
    std::vector<float> col_w;
    GridLineNameList col_lines;
    float col_gap = 0.0f;
    bool has_rows = false;
    std::vector<float> row_h;
    GridLineNameList row_lines;
    float row_gap = 0.0f;
};

constexpr size_t kMaxBalancedLines = 6; // more are not balanced, as in other browsers
// Float sums of padding and text may exceed a width measured from the same content
constexpr float kFitTolerance = 1.0f / 64.0f;

struct BreakUnit {
    size_t at;    // its first token
    float w, fit; // without the spaces at the end
};

// CSS Text 4 6.2 text-wrap: balance: no more lines than needed, with the least sum of the squares of their free space.
// Returns where the lines after the first one begin; nothing for long or unbreakable text.
std::vector<size_t> balance_lines(const std::vector<BreakUnit>& units, float first_room, float room) {
    const size_t n = units.size();
    const auto room_of = [&](size_t from) { return (from ? room : first_room) + kFitTolerance; };
    size_t need = 1;
    float x = 0.0f;
    for (size_t i = 0, from = 0; i < n; ++i) {
        if (units[i].fit > room_of(1) || units[i].fit > room_of(0)) return {};
        if (x > 0.0f && x + units[i].fit > room_of(from)) {
            if (++need > kMaxBalancedLines) return {};
            x = 0.0f;
            from = i;
        }
        if (x > 0.0f || units[i].fit > 0.0f) x += units[i].w;
    }
    if (need < 2) return {};
    // The best way to end line k before unit i, and the begin of that line
    struct Way { double cost = std::numeric_limits<double>::infinity(); size_t from = 0; };
    std::vector<Way> ways((need + 1) * (n + 1));
    const auto way = [&](size_t k, size_t i) -> Way& { return ways[k * (n + 1) + i]; };
    way(0, 0).cost = 0.0;
    for (size_t end = 1; end <= n; ++end) {
        float w = units[end - 1].fit;
        for (size_t from = end; from-- > 0;) {
            if (from + 1 < end) w += units[from].w;
            if (w > room_of(from)) break;
            const double left = room_of(from) - w;
            for (size_t k = 1; k <= need; ++k) {
                const double cost = way(k - 1, from).cost + left * left;
                if (cost < way(k, end).cost) way(k, end) = {cost, from};
            }
        }
    }
    if (way(need, n).cost == std::numeric_limits<double>::infinity()) return {};
    std::vector<size_t> out;
    for (size_t k = need, i = n; k > 1; --k) out.push_back(units[i = way(k, i).from].at);
    std::reverse(out.begin(), out.end());
    return out;
}

// Keeps the locals of rare branches out of the frame of recursive functions.
#define NOINLINE_LAMBDA __attribute__((noinline))

constexpr float kCheckSize = 13.0f; // of check boxes and radio buttons

SvgColors svg_colors(const ComputedStyle& st) { return {st.color, st.svg_fill, st.svg_fill_current, st.dark, st.svg.drawn(), st.zoom}; }

struct LayoutCtx {
    const StyleMap&   styles;
    FontEngine&       fonts;
    const ImageCache& images;
    float             vw = 1280.0f;
    float             vh = 800.0f;
    float             root_font = 16.0f;
    IdMap<uint32_t> dom_order;
    IdMap<uint32_t> dom_order_end;
    std::vector<PendingOof>* cur_pending_abs = nullptr;
    std::vector<PendingOof>* cur_pending_fixed = nullptr;
    const SubgridTracks* pending_subgrid = nullptr;
    std::vector<float> last_grid_row_h;

    // Per-layout memoization tables (eliminates exponential O(2^D) intrinsic/inline-block walks)
    struct IntrKey {
        const Node* node;
        int max_w_px;
        uint8_t kind; // 0=min_content, 1=intrinsic_constrained, 2=intrinsic_unconstrained; 4 more in a parent
        bool operator==(const IntrKey& o) const { return node == o.node && max_w_px == o.max_w_px && kind == o.kind; }
    };
    struct IntrKeyHash {
        size_t operator()(const IntrKey& k) const noexcept {
            size_t h = reinterpret_cast<uintptr_t>(k.node);
            h ^= static_cast<size_t>(k.max_w_px) * 2654435761u;
            h ^= static_cast<size_t>(k.kind) * 40503u;
            return h;
        }
    };
    struct ColNatHKey {
        const Node* node;
        int max_w_px;
        int max_h_px; // has_pct_height ? round(content_h) : -1
        uint8_t shrink_x;
        bool operator==(const ColNatHKey& o) const {
            return node == o.node && max_w_px == o.max_w_px && max_h_px == o.max_h_px && shrink_x == o.shrink_x;
        }
    };
    struct ColNatHKeyHash {
        size_t operator()(const ColNatHKey& k) const noexcept {
            size_t h = reinterpret_cast<uintptr_t>(k.node);
            h ^= static_cast<size_t>(k.max_w_px) * 2654435761u;
            h ^= static_cast<size_t>(k.max_h_px) * 1140071481u;
            h ^= static_cast<size_t>(k.shrink_x) * 40503u;
            return h;
        }
    };
    mutable std::unordered_map<IntrKey, float, IntrKeyHash> intr_cache;
    mutable std::unordered_map<const Node*, float> intr_unc_indep;
    mutable std::unordered_map<ColNatHKey, float, ColNatHKeyHash> col_nat_h_cache;
    mutable std::unordered_map<const Node*, bool> inline_blk_cache;

    // 8-entry per-LayoutCtx MRU cache mapping (family, families, px_i, weight, italic) -> ASCII advance/kern snapshot.
    // Eliminates 10,000+ FontEngine shared_mutex acquisitions per layout pass.
    struct FontKey {
        FontFamily fam = FontFamily::Sans;
        float size_px = -1.0f;
        int weight = 0;
        bool italic = false;
        const FontFamilyList* families = nullptr;
        bool operator==(const FontKey& o) const {
            return size_px == o.size_px && weight == o.weight && fam == o.fam && italic == o.italic &&
                   (families == o.families || (families && o.families && *families == *o.families));
        }
    };
    struct FontMruEntry {
        FontKey key;
        AsciiMetricsSnapshot snap;
    };
    struct FontKeyHash {
        size_t operator()(const FontKey& k) const noexcept {
            size_t h = std::hash<const void*>{}(k.families);
            for (const size_t v : {std::hash<float>{}(k.size_px), static_cast<size_t>(k.weight) * 2 + k.italic, static_cast<size_t>(k.fam)}) h = h * 1000003u ^ v;
            return h;
        }
    };
    mutable std::array<FontMruEntry, 8> font_mru{};
    mutable uint8_t font_mru_count = 0;
    mutable bool truncated = false; // stack_low() cut off part of the tree
    uint32_t laid_out = 0;
    const Document* doc = nullptr;
    LayoutBox* last = nullptr; // see compute_layout()
    std::unordered_set<const Node*> taken{}; // whose boxes came out of `last` or `spares`
    bool in_taken = false; // one of these is laid out once more: its first box can be in use, with all that is in it
    std::unordered_map<const Node*, std::unique_ptr<LayoutBox::Item>> measured{}; // items without a box yet
    std::unordered_map<const Node*, LayoutBox*> spares{}; // kept boxes in those that were laid out again, which are in `given_up`
    std::vector<std::unique_ptr<LayoutBox>> given_up{};
    bool afresh = false; // without these
    std::unordered_map<const Node*, bool> same_styles{}; // of an element and all around it: as in the last layout
    mutable std::unordered_map<FontKey, FontMetrics, FontKeyHash> font_metrics{};
    mutable const std::pair<const FontKey, FontMetrics>* last_metrics = nullptr;
    float page_x = 0.0f, page_y = 0.0f; // how far the page is scrolled
    bool follows_page = false;          // some box depends on that
    float oof_room = -1.0f; // width between the insets, for the next out-of-flow box
    const Node* oof_node = nullptr; // the one that is laid out, and the height that its insets take
    float oof_taken = 0.0f;
    // The lines that a box with -webkit-line-clamp still shows, also those of blocks inside, and where the last one ends
    struct LineClamp { int left = 0; const LayoutBox* in = nullptr; float bottom = 0.0f; };
    LineClamp* cur_clamp = nullptr;
    const Node* bare = nullptr; // measured without its own width and limits
    const Node* without_ratio = nullptr; // and without its aspect-ratio
    bool notes_lines = false;   // in LayoutBox::line_spans
    const Rect* across = nullptr; // content box around the columns, if its formatting context is the current one

    const AsciiMetricsSnapshot& get_font_snap(FontFamily fam, float size_px, int weight, bool italic,
                                              const FontFamilyList* families = nullptr) const {
        const FontKey key{fam, size_px, weight, italic, families};
        for (uint8_t i = 0; i < font_mru_count; ++i) {
            if (!(font_mru[i].key == key)) continue;
            if (i) std::swap(font_mru[0], font_mru[i]);
            return font_mru[0].snap;
        }
        const uint8_t target = (font_mru_count < 8) ? font_mru_count++ : uint8_t(7);
        for (uint8_t i = target; i > 0; --i) {
            font_mru[i] = std::move(font_mru[i - 1]);
        }
        font_mru[0].key = key;
        fonts.fill_ascii_snapshot(fam, size_px, weight, italic, font_mru[0].snap, families);
        return font_mru[0].snap;
    }

    float measure_text_fast(std::string_view text, FontFamily fam, float size_px, int weight, bool italic,
                            const FontFamilyList* families = nullptr) const {
        const size_t n = text.size();
        if (n == 0 || size_px <= 0.0f) return 0.0f;
        const AsciiMetricsSnapshot& snap = get_font_snap(fam, size_px, weight, italic, families);
        if (snap.has_kern && !snap.fast_kern) {
            return fonts.measure_text(text, fam, size_px, weight, italic, families);
        }
        float w = 0.0f;
        uint8_t prev = 0;
        const int16_t* ktbl = (snap.fast_kern && snap.ascii_kern_fu) ? snap.ascii_kern_fu->data() : nullptr;
        for (size_t i = 0; i < n; ++i) {
            const uint8_t b = static_cast<uint8_t>(text[i]);
            if (b >= 0x80u) {
                return fonts.measure_text(text, fam, size_px, weight, italic, families);
            }
            if (ktbl && i > 0 && prev >= 32u && b >= 32u) {
                int16_t k = ktbl[static_cast<size_t>(prev - 32u) * 96u + static_cast<size_t>(b - 32u)];
                if (k == kMayJoin) return fonts.measure_text(text, fam, size_px, weight, italic, families);
                if (k) w += static_cast<float>(k) * snap.kern_scale;
            }
            w += snap.advance[b];
            prev = b;
        }
        return w;
    }

    static bool is_pct_len(const Length& l) {
        return l.unit == Length::Unit::Percent || l.unit == Length::Unit::Stretch || (l.unit == Length::Unit::Calc && l.calc_pct != 0.0f);
    }
    static bool pct_or_calc(const Length& l) { return is_pct_len(l) || l.unit == Length::Unit::Calc; }

    static bool has_pct_height(const ComputedStyle& s) {
        return is_pct_len(s.height) || is_pct_len(s.min_height) || is_pct_len(s.max_height);
    }

    static bool has_pct_height_descendant(const LayoutBox& b, int depth = 0) {
        if (depth > 8) return false;
        for (const auto& ch : b.children) {
            if (has_pct_height(ch->style) || has_pct_offset(ch->style)) return true;
            if ((ch->style->height.is_auto() || ch->style->display == Display::Flex ||
                 ch->style->display == Display::InlineFlex || ch->style->display == Display::Grid ||
                 ch->style->display == Display::InlineGrid) &&
                has_pct_height_descendant(*ch, depth + 1)) {
                return true;
            }
        }
        return false;
    }

    static bool has_pct_offset(const ComputedStyle& s) {
        return s.position == Position::Relative && (is_pct_len(s.top) || is_pct_len(s.bottom));
    }

    // Percentages that were auto, and are not when b is stretched even if that leaves it as high as it is
    bool awaits_height(const LayoutBox& b) const {
        const bool items = is_flex_or_grid(b.style->display);
        for (const auto& ch : b.children) {
            if (is_out_of_flow(ch->style)) continue;
            if ((!ch->inline_fragment && has_pct_height(ch->style)) || has_pct_offset(ch->style)) return true;
            if ((ch->inline_fragment || (items && ch->style->height.is_auto())) && awaits_height(*ch)) return true;
        }
        return false;
    }

    // A grid lower than its rows, which share another space if the height is a definite one
    static bool rows_overflow(const LayoutBox& b) {
        if (!b.grid_tracks || b.style->max_height.is_auto() || b.grid_tracks->rows.empty()) return false;
        return b.grid_tracks->row_at.back() + b.grid_tracks->rows.back() > b.content_box.h + 0.5f;
    }

    // The item that gets a second layout if it awaits its height; its own items need none in the first one
    const Node* stretched_later = nullptr;
    const Node* high_by_content = nullptr; // LayoutBox::Item::Made::by_content
    bool stretches(const Node* item, const ComputedStyle& parent) const {
        if (!item->is_element() || is_img(item)) return false;
        const ComputedStyle& st = style_of(item);
        return (st.align_self != AlignItems::Auto ? st.align_self : parent.align_items) == AlignItems::Stretch && st.height.is_auto() && st.aspect_ratio <= 0.0f &&
               !st.margin.top.is_auto() && !st.margin.bottom.is_auto();
    }

    bool box_depends_on_forced_h(const LayoutBox& b) const {
        const auto& s = *b.style;
        if (s.display == Display::Flex || s.display == Display::InlineFlex ||
            s.display == Display::Grid || s.display == Display::InlineGrid)
            return true;
        if (b.has_abs_children)
            return true;
        if (has_scroll_overflow(s))
            return true;
        if (b.node && b.node->is_element() &&
            (is_img(b.node) || b.node->tag == "svg" || b.node->tag == "video" ||
             b.node->tag == "canvas" || b.node->tag == "iframe"))
            return true;
        for (const auto& ch : b.children) {
            if (has_pct_height(ch->style) || has_pct_offset(ch->style)) return true;
        }
        return false;
    }

    uint32_t order_of(const Node* n) const {
        if (const StandIn* s = stand_in(n)) return s->which == StandIn::After ? end_order_of(s->owner) : order_of(s->parts.empty() ? s->owner : s->parts.front());
        return n ? dom_order.get(n->id) : 0u;
    }

    uint32_t end_order_of(const Node* n) const {
        uint32_t e = n ? dom_order_end.get(n->id) : 0u;
        return e ? e : (order_of(n) + 1u);
    }

    static bool is_scroll_overflow(Overflow ov) {
        return ov == Overflow::Hidden || ov == Overflow::Scroll || ov == Overflow::Auto;
    }

    static bool has_scroll_overflow(const ComputedStyle& st) {
        return is_scroll_overflow(st.overflow_x) || is_scroll_overflow(st.overflow_y);
    }

    // A box that is placed with the values of @position-try, while it is made
    struct Trying {
        const Node* node;
        StyleRef style;
        const Trying* outer;
    };
    const Trying* trying = nullptr;

    const ComputedStyle& style_of(const Node* n) const { return *shared_style(n); }
    const StyleRef& shared_style(const Node* n) const {
        static const StyleRef kDefault = [] { // of a text that is an item alone
            StyleRef st;
            st.edit().min_width = st.edit().min_height = Length::auto_len();
            return st;
        }();
        for (const Trying* t = trying; t; t = t->outer) if (t->node == n) return t->style;
        auto it = styles.find(n);
        if (it != styles.end()) return it.ref();
        const StandIn* s = stand_in(n);
        return s ? s->style : kDefault;
    }

    // Text has the style of its parent, and in a slot that of the slot
    const ComputedStyle& text_style(const Node* n) const {
        const Node* p = n->parent && n->parent->shadow_root ? flat_parent(n) : n->parent;
        return style_of(p ? p : n);
    }

    // Nodes that stand for the boxes of ::before and ::after during layout
    struct StandIn {
        std::unique_ptr<Node> node{}; // empty if it is inside of another one
        StyleRef style{};
        const Node* owner = nullptr;
        enum Which : uint8_t { Before, After, Letter, Backdrop, Text, Picture, FileButton, FileName, Marker } which = Before;
        std::vector<const Node*> parts{}; // text, and inline elements, of the page that are one item
    };
    mutable std::unordered_map<const Node*, StandIn> stand_ins{};
    mutable std::unordered_map<const Node*, const Node*> stand_in_of[9]{}; // [which]

    const StandIn* stand_in(const Node* n) const {
        if (stand_ins.empty() || !n) return nullptr;
        auto it = stand_ins.find(n->is_text() ? n->parent : n);
        return it != stand_ins.end() ? &it->second : nullptr;
    }

    // `item`: of a flex or grid container
    const Node* stand_in_for(const Node* owner, const ComputedStyle& pst, StandIn::Which which, bool item, std::string_view content) const {
        const Node*& made = stand_in_of[which][owner];
        if (made) return made;
        StandIn s;
        s.node = std::make_unique<Node>();
        s.node->type = NodeType::Element;
        s.node->tag = which == StandIn::After ? "::after" : which == StandIn::Before ? "::before" : which == StandIn::Letter ? "::first-letter" : which == StandIn::Picture ? "::picture" : which == StandIn::Marker ? "::marker" : which == StandIn::FileButton ? "::file-selector-button" : which == StandIn::FileName ? "::file-name" : "::backdrop";
        s.node->parent = const_cast<Node*>(owner);
        auto add = [&](NodeType type) -> Node& {
            auto n = std::make_unique<Node>();
            n->type = type;
            n->parent = s.node.get();
            s.node->children.push_back(std::move(n));
            return *s.node->children.back();
        };
        if (!pst.content_parts || which == StandIn::Letter || which == StandIn::Backdrop) {
            if (!content.empty()) add(NodeType::Text).text = content;
        } else for (const auto& part : *pst.content_parts) {
            if (part.fill) {
                // Without a size of its own it fills the box; an image of a list is half as high as the letters (Chromium)
                Node& area = add(NodeType::Element);
                area.tag = "::gradient";
                StandIn in;
                ComputedStyle& own = in.style.edit();
                own.display = Display::InlineBlock;
                own.visible = pst.visible;
                own.bg = part.fill;
                const ComputedStyle& from = style_of(owner);
                const bool of_list = which == StandIn::Marker && !(from.marker_style && from.marker_style->has_content);
                own.width = own.height = of_list ? Length::px(std::floor(std::round(metrics_of(pst).ascent) / 2.0f)) : Length::pct(100.0f);
                in.owner = owner;
                in.which = which;
                stand_ins.emplace(&area, std::move(in));
            } else if (part.url.empty()) {
                add(NodeType::Text).text = part.list_item ? list_item_text(owner, part) : part.text;
            } else if (has_picture(part.url)) {
                Node& img = add(NodeType::Element);
                img.tag = "img";
                img.set_attr("src", part.url);
                StandIn in;
                ComputedStyle& own = in.style.edit();
                own.display = Display::Inline;
                own.visible = pst.visible;
                own.color = pst.color;
                in.owner = owner;
                in.which = which;
                stand_ins.emplace(&img, std::move(in));
            }
        }
        s.style = pst;
        if (item) s.style.edit().float_mode = FloatMode::None;
        if (item || is_out_of_flow(pst) || pst.float_mode != FloatMode::None) s.style.edit().display = block_display(pst.display);
        s.owner = owner;
        s.which = which;
        made = s.node.get();
        stand_ins.emplace(made, std::move(s));
        return made;
    }
    const Node* stand_in_for(const Node* owner, const ComputedStyle& pst, bool after, bool item) const {
        const auto marker = marker_styles.find(owner);
        const bool is_marker = marker != marker_styles.end() && marker->second.get() == &pst;
        return stand_in_for(owner, pst, is_marker ? StandIn::Marker : after ? StandIn::After : StandIn::Before, item, pst.content);
    }

    bool is_after(const Node* owner, const ComputedStyle& pst) const { return style_of(owner).shown_after().get() == &pst; }

    // What a missing picture shows is one inline element, the icon alone has no line
    const Node* missing_picture(const Node* img) const {
        if (const auto it = stand_in_of[StandIn::Picture].find(img); it != stand_in_of[StandIn::Picture].end()) return it->second;
        const ComputedStyle& own = style_of(img);
        ComputedStyle st;
        inherit_style(st, own);
        st.has_content = true;
        st.content_parts = own.content_parts;
        st.display = Display::Inline;
        if (own.content_image() && !own.shown_before() && !own.shown_after()) {
            st.display = Display::Block;
            st.line_height = 0.0f;
            st.line_height_px = -1.0f;
        }
        return stand_in_for(img, st, StandIn::Picture, false, {});
    }

    static bool is_color_field(const Node* n) { return n->is_element() && n->tag == "input" && ascii_ieq(n->attr("type"), "color"); }
    static bool is_file_field(const Node* n) { return n->is_element() && n->tag == "input" && ascii_ieq(n->attr("type"), "file"); }

    // HTML 15.5.9: a button and the name of the file
    void add_file_parts(const Node* field, std::vector<const Node*>& out) const {
        const ComputedStyle& own = style_of(field);
        const bool item = is_flex_or_grid(own.display), many = field->has_attr("multiple");
        if (own.pseudos->file_button && own.pseudos->file_button->display != Display::None)
            out.push_back(stand_in_for(field, *own.pseudos->file_button, StandIn::FileButton, item, many ? "Choose files" : "Choose file"));
        ComputedStyle st;
        inherit_style(st, own);
        st.display = Display::Inline;
        out.push_back(stand_in_for(field, st, StandIn::FileName, item, field->file_label()));
    }

    // Takes letters out of the middle of the name until it fits
    void fit_file_name(LayoutBox& box) const {
        const float end = box.content_box.x + box.content_box.w;
        for (InlineRun& run : box.inline_runs) {
            const StandIn* s = stand_in(run.node);
            if (!s || s->which != StandIn::FileName || run.rect.x + run.rect.w <= end + 0.5f) continue;
            std::vector<size_t> at; // where the letters begin
            for (size_t i = 0; i < run.text.size(); ++i) if ((static_cast<uint8_t>(run.text[i]) & 0xC0u) != 0x80u) at.push_back(i);
            const std::string whole = std::move(run.text);
            at.push_back(whole.size());
            const auto with = [&](size_t n) { return whole.substr(0, at[(n + 1) / 2]) + "\xE2\x80\xA6" + whole.substr(at[at.size() - 1 - n / 2]); };
            size_t few = 0, many = at.size() - 1;
            while (many - few > 1) {
                const size_t n = (few + many) / 2;
                (measure_text_spaced(with(n), s->style) <= end - run.rect.x ? few : many) = n;
            }
            run.text = with(few);
            run.rect.w = measure_text_spaced(run.text, s->style);
        }
    }

    // ::before and ::after of a slider, whose knob moves between them
    void move_to_ends(LayoutBox& box) const {
        const Rect& c = box.content_box;
        for (const StandIn::Which which : {StandIn::Before, StandIn::After}) {
            const auto moves = [&](const Node* n) { const StandIn* s = stand_in(n); return s && s->which == which; };
            float from = c.x + c.w, to = c.x;
            const auto add = [&](const Rect& r) { from = std::min(from, r.x); to = std::max(to, r.x + r.w); };
            for (const InlineRun& run : box.inline_runs) if (moves(run.node)) add(run.rect);
            for (const auto& ch : box.children) if (moves(ch->node)) add(ch->border_box);
            if (from > to) continue;
            const bool left = (which == StandIn::Before) != (box.style->direction == Direction::Rtl);
            const float dx = left ? c.x - from : c.x + c.w - to;
            for (InlineRun& run : box.inline_runs) if (moves(run.node)) run.rect.x += dx;
            for (const auto& ch : box.children) if (moves(ch->node)) offset_tree(*ch, dx, 0.0f);
        }
    }

    void add_stand_in(const Node* owner, const ComputedStyle* pst, bool after, bool item, std::vector<const Node*>& out) const {
        if (pst && pst->has_content && !(item && is_out_of_flow(*pst))) out.push_back(stand_in_for(owner, *pst, after, item));
    }

    // CSS Flexbox 4: text without a box in between is one anonymous item. In the boxes of 2009 inline elements are in it too
    void join_texts(const Node* owner, std::vector<const Node*>& out, size_t from) const {
        auto blank = [](const Node* n) { return n->is_text() && trim_view(n->text).empty(); };
        const bool old = style_of(owner).is_old_flex_box();
        auto joins = [&](const Node* n, bool first) {
            if (n->is_text() || !old) return n->is_text();
            const ComputedStyle& st = style_of(n);
            if (is_out_of_flow(st)) return !first;
            return st.float_mode == FloatMode::None && block_display(st.display) != st.display;
        };
        size_t to = from;
        for (size_t i = from; i < out.size();) {
            size_t end = i;
            while (end < out.size() && joins(out[end], end == i)) ++end;
            if (std::count_if(out.begin() + static_cast<ptrdiff_t>(i), out.begin() + static_cast<ptrdiff_t>(end), [&](const Node* n) { return !blank(n); }) > (old ? 0 : 1)) {
                const Node*& made = stand_in_of[StandIn::Text][out[i]];
                if (!made) {
                    StandIn s;
                    s.node = std::make_unique<Node>();
                    s.node->type = NodeType::Element;
                    s.node->tag = "::text";
                    s.node->parent = const_cast<Node*>(owner);
                    s.owner = owner;
                    s.which = StandIn::Text;
                    for (size_t k = i; k < end; ++k) if (!old || !blank(out[k])) s.parts.push_back(out[k]);
                    ComputedStyle& st = s.style.edit();
                    inherit_style(st, style_of(owner));
                    st.display = Display::Block;
                    if (old) st.order = 1;
                    made = s.node.get();
                    stand_ins.emplace(made, std::move(s));
                }
                out[to++] = made;
            } else {
                while (i < end) out[to++] = out[i++];
                if (end < out.size()) out[to++] = out[end++];
            }
            i = end;
        }
        out.resize(to);
    }

    static Display block_display(Display d) {
        switch (d) {
        case Display::InlineFlex: return Display::Flex;
        case Display::InlineGrid: return Display::Grid;
        case Display::Inline:
        case Display::InlineBlock: return Display::Block;
        default: return d;
        }
    }

    // Boxes and text of stand-ins belong to the element from here on
    void release_stand_ins(LayoutBox& root) const {
        if (stand_ins.empty()) return;
        std::vector<LayoutBox*> work{&root};
        while (!work.empty()) {
            LayoutBox& b = *work.back();
            work.pop_back();
            if (const StandIn* s = stand_in(b.node)) {
                b.node = s->owner;
                b.generated = s->which == StandIn::Text ? LayoutBox::NotGenerated : s->which == StandIn::Before ? LayoutBox::Before
                            : s->which == StandIn::After ? LayoutBox::After : LayoutBox::OtherPseudo;
            }
            for (auto& run : b.inline_runs)
                if (const StandIn* s = stand_in(run.node)) run.node = s->owner;
            for (auto& ch : b.children) work.push_back(ch.get());
        }
    }

    mutable std::unordered_map<const Node*, int> list_ordinals{};
    std::unordered_map<const Node*, std::unique_ptr<ComputedStyle>> marker_styles{}; // null: no marker
    std::unordered_map<const Node*, ComputedStyle> outside_markers{}; // those with pictures
    std::unordered_map<const Node*, MarginSet> top_margins_of{};
    std::unordered_map<const void*, TextLines> text_lines_of{}; // by node or style of generated content

    // The marker of a list item as generated content at the start of its text
    const TextLines& lines_of(const Node* n, const ComputedStyle* pseudo) {
        const void* key = pseudo ? static_cast<const void*>(pseudo) : n;
        if (auto it = text_lines_of.find(key); it != text_lines_of.end()) return it->second;
        if (const StandIn* s = pseudo ? nullptr : stand_in(n)) return text_lines_of.emplace(key, text_lines(styles, s->owner, &*s->style)).first->second;
        return text_lines_of.emplace(key, text_lines(styles, n, pseudo)).first->second;
    }

    bool has_picture(const std::string& url) const {
        const auto it = images.find(url);
        return it != images.end() && it->second && it->second->has_content();
    }

    // Widths of Chromium: a disc is a third of the ascent wide, with a room of 1em behind it inside, and 8px outside
    const ComputedStyle* marker_of(const Node* item) {
        const auto [it, fresh] = marker_styles.try_emplace(item);
        if (!fresh) return it->second.get();
        const ComputedStyle& st = style_of(item);
        if (!has_marker(st)) return nullptr;
        const ComputedStyle* own = st.marker_style.get();
        auto m = std::make_unique<ComputedStyle>();
        inherit_style(*m, own ? *own : st);
        if (!own) m->white_space = WhiteSpace::Pre, m->text_transform = TextTransform::None;
        m->display = Display::Inline;
        m->has_content = true;
        m->unicode_bidi = UnicodeBidi::Isolate;
        const bool rtl = m->direction == Direction::Rtl;
        Length &before = rtl ? m->margin.right : m->margin.left, &after = rtl ? m->margin.left : m->margin.right;
        if (own && own->has_content) {
            m->content = own->content;
            m->content_parts = own->content_parts;
            // Without pictures it is a text
            if (const auto& parts = own->content_parts; parts && std::all_of(parts->begin(), parts->end(), [](const auto& p) { return !p.picture(); })) {
                m->content.clear();
                for (const auto& p : *parts) m->content += p.list_item ? list_item_text(item, p) : p.text;
                m->content_parts = nullptr;
            }
        } else if (st.list_image && (st.list_image->fill || has_picture(st.list_image->url))) {
            m->content_parts = std::make_shared<const std::vector<ComputedStyle::ContentPart>>(1, *st.list_image);
            after = Length::px(7.0f);
        } else if (st.list_style == ListStyle::None) {
            return nullptr;
        } else {
            m->content = list_marker_text(list_ordinal(item), st);
            if (st.list_style < ListStyle::DisclosureOpen) {
                before = Length::px(-1.0f);
                after = Length::px(std::floor((symbol_offset(*m) + 1.0f) * 0.5f) + 2.0f + m->font_size - measure_text_spaced(m->content, *m));
            } else if (st.list_style < ListStyle::Decimal) {
                after = Length::px(m->font_size * 0.4f);
            }
        }
        text_lines_of.emplace(m.get(), TextLines{}); // markers have none
        return (marker_styles[item] = std::move(m)).get();
    }
    float symbol_offset(const ComputedStyle& st) const { return std::floor(std::round(metrics_of(st).ascent) * 2.0f / 3.0f); }

    // Numbers of the list item that the element is or is in, and of those around it
    std::string list_item_text(const Node* n, const ComputedStyle::ContentPart& part) const {
        std::string out;
        for (; n; n = n->parent) {
            if (!n->is_element() || style_of(n).display != Display::ListItem) continue;
            const std::string one = format_counter(list_ordinal(n), part.number);
            out = out.empty() ? one : one + part.text + out;
            if (!part.nested) break;
        }
        return out.empty() ? format_counter(0, part.number) : out;
    }

    // HTML ordinal value of a list item; the first request numbers its whole list.
    int list_ordinal(const Node* item) const {
        if (auto it = list_ordinals.find(item); it != list_ordinals.end()) return it->second;
        auto is_list = [](const Node* n) { return n->tag == "ol" || n->tag == "ul" || n->tag == "menu"; };
        const Node* owner = item->parent;
        while (owner && !is_list(owner)) owner = owner->parent;
        if (!owner) owner = item->parent;
        std::vector<const Node*> items;
        walk_nodes(owner, false, [&](const Node* n) {
            if (n == owner) return true;
            const Display d = n->is_element() ? style_of(n).display : Display::None;
            if (d == Display::ListItem) items.push_back(n);
            return d != Display::None && !is_list(n);
        });
        const bool ol = owner && owner->tag == "ol";
        const bool reversed = ol && owner->has_attr("reversed");
        int next = reversed ? static_cast<int>(items.size()) : 1;
        if (ol && owner->has_attr("start")) parse_int(owner->attr("start"), next);
        for (const Node* n : items) {
            if (n->tag == "li" && n->has_attr("value")) parse_int(n->attr("value"), next);
            list_ordinals[n] = next;
            next = static_cast<int>(static_cast<unsigned>(next) + (reversed ? -1u : 1u));
        }
        return list_ordinals.emplace(item, 1).first->second;
    }

    float len(const Length& l, float ref_px, float font_px) const {
        return l.resolve(ref_px, font_px, root_font, vw, vh);
    }

    // CSS Sizing 4, 6.1: with `stretch` the margin box is as large as `room`. What is left for width or height
    static float stretched(const ComputedStyle& st, float room, float margins, float sides) {
        return std::max(0.0f, room - margins - (st.box_sizing == BoxSizing::ContentBox ? sides : 0.0f));
    }
    // A size across, or a limit, in a containing block of this width
    float width_of(const ComputedStyle& st, const Length& l, float around) const {
        if (l.unit != Length::Unit::Stretch) return len(l, around, st.font_size);
        return stretched(st, around, used_or_0(st.margin.left, around, st) + used_or_0(st.margin.right, around, st), paddings_w(st, around) + st.border_left + st.border_right);
    }
    // The same when the margins are taken from the room already
    float width_within(const ComputedStyle& st, const Length& l, float room, float sides) const {
        return l.unit == Length::Unit::Stretch ? stretched(st, room, 0.0f, sides) : len(l, room, st.font_size);
    }
    float used_or_0(const Length& l, float ref, const ComputedStyle& st) const { return l.is_auto() ? 0.0f : len(l, ref, st.font_size); }
    // A height in a containing block of the height `ref` (>= 0) and the width `around`; `n` is null where no margins meet
    float height_of(const Node* n, const ComputedStyle& st, const Length& l, float ref, float around) const {
        if (l.unit != Length::Unit::Stretch) return len(l, ref, st.font_size);
        const auto [top, bottom] = meets_parent(n, st);
        const float taken = n && n == oof_node ? oof_taken : 0.0f;
        return stretched(st, ref, taken + (top ? 0.0f : used_or_0(st.margin.top, around, st)) + (bottom ? 0.0f : used_or_0(st.margin.bottom, around, st)),
                         std::max(0.0f, len(st.padding.top, around, st.font_size)) + std::max(0.0f, len(st.padding.bottom, around, st.font_size)) + st.border_top + st.border_bottom);
    }
    float height_of(const LayoutBox& box, const Length& l, float ref) const {
        const ComputedStyle& st = box.style;
        if (l.unit != Length::Unit::Stretch) return len(l, ref, st.font_size);
        const auto [top, bottom] = meets_parent(box.node, st);
        const float taken = box.node && box.node == oof_node ? oof_taken : 0.0f;
        return stretched(st, ref, taken + (top ? 0.0f : box.mar_t) + (bottom ? 0.0f : box.mar_b), box.pad_t + box.pad_b + st.border_top + st.border_bottom);
    }
    // Whether nothing of the parent keeps the margins of a block in its flow inside: then `stretch` takes them as 0
    __attribute__((noinline)) std::pair<bool, bool> meets_parent(const Node* n, const ComputedStyle& st) const {
        if (!n || !n->is_element() || is_out_of_flow(st) || st.float_mode != FloatMode::None || !is_block_level(st.display)) return {false, false};
        const Node* up = flat_parent(n);
        while (up && up->is_element() && style_of(up).display == Display::Contents) up = flat_parent(up);
        if (!up || !up->is_element() || style_of(up).writing_mode != WritingMode::HorizontalTb || is_bfc_root(up, style_of(up))) return {false, false};
        const ComputedStyle& ust = style_of(up);
        const auto none = [](const Length& pad, float border) { return border <= 0.0f && pad.value <= 0.0f && pad.calc_pct <= 0.0f; };
        return {none(ust.padding.top, ust.border_top), none(ust.padding.bottom, ust.border_bottom)};
    }

    void resolve_edges(LayoutBox& box, float containing_w) const {
        const auto& st = *box.style;
        box.pad_t = std::max(0.0f, len(st.padding.top, containing_w, st.font_size));
        box.pad_r = std::max(0.0f, len(st.padding.right, containing_w, st.font_size));
        box.pad_b = std::max(0.0f, len(st.padding.bottom, containing_w, st.font_size));
        box.pad_l = std::max(0.0f, len(st.padding.left, containing_w, st.font_size));
        box.mar_t = st.margin.top.is_auto() ? 0.0f : len(st.margin.top, containing_w, st.font_size);
        box.mar_r = st.margin.right.is_auto() ? 0.0f : len(st.margin.right, containing_w, st.font_size);
        box.mar_b = st.margin.bottom.is_auto() ? 0.0f : len(st.margin.bottom, containing_w, st.font_size);
        box.mar_l = st.margin.left.is_auto() ? 0.0f : len(st.margin.left, containing_w, st.font_size);
        box.top_mar.add(box.mar_t);
        box.bot_mar.add(box.mar_b);
    }

    // With `kept` for boxes of the last layout, whose moves are added up from now on
    static void offset_tree(LayoutBox& box, double by_x, double by_y, bool kept = false) {
        if (by_x == 0.0 && by_y == 0.0) return;
        LayoutBox::Shift& s = box.shift;
        if (kept && !s.on) {
            s = {box.border_box.x, box.border_box.y, box.content_box.x, box.content_box.y, 0.0, 0.0, true};
            for (auto& run : box.inline_runs) run.from_x = run.rect.x, run.from_y = run.rect.y;
        }
        const float dx = static_cast<float>(by_x), dy = static_cast<float>(by_y);
        if (s.on) {
            s.dx += by_x;
            s.dy += by_y;
            const auto x = [&s](float from) { return static_cast<float>(from + s.dx); };
            const auto y = [&s](float from) { return static_cast<float>(from + s.dy); };
            box.border_box.x = x(s.border_x);
            box.border_box.y = y(s.border_y);
            box.content_box.x = x(s.content_x);
            box.content_box.y = y(s.content_y);
            for (auto& run : box.inline_runs) run.rect.x = x(run.from_x), run.rect.y = y(run.from_y);
        } else {
            box.border_box.x += dx;
            box.border_box.y += dy;
            box.content_box.x += dx;
            box.content_box.y += dy;
            for (auto& run : box.inline_runs) {
                run.rect.x += dx;
                run.rect.y += dy;
            }
        }
        for (auto& rule : box.column_rules) {
            rule.x += dx;
            rule.y += dy;
        }
        for (LineSpan& l : box.line_spans) l.top += dy, l.bottom += dy;
        move_marks(box, dx, dy);
        for (auto& ch : box.children) offset_tree(*ch, by_x, by_y, kept);
    }

    // Moves the border box of one of the last layout there
    static void move_kept(LayoutBox& box, double x, double y) {
        const LayoutBox::Shift& s = box.shift;
        offset_tree(box, s.on ? x - s.border_x - s.dx : x - box.border_box.x, s.on ? y - s.border_y - s.dy : y - box.border_box.y, true);
    }

    static void move_marks(LayoutBox& box, float dx, float dy) {
        if (!box.marks) return;
        box.marks->caret.x += dx;
        box.marks->caret.y += dy;
        for (Rect& r : box.marks->selected) r.x += dx, r.y += dy;
    }

    static bool skips_contents(const Node* n, const ComputedStyle& st) {
        if (!st.skips_contents_by_display() || !n->is_element() || replaced(n) || fits_content(n)) return false;
        return st.content_visibility == ContentVisibility::Hidden || (!n->near_view && n->owner_doc && n->owner_doc->skips_far);
    }
    // A script asked for the place of something in it: laid out, but the size stays as it is
    static bool lays_out_far(const Node* n, const ComputedStyle& st) { return n->asked_view && st.content_visibility == ContentVisibility::Auto; }

    // CSS Containment 3: the size does not depend on what is in it; -1 if it does
    static float contained_w(const Node* n, const ComputedStyle& st) {
        if ((!st.contain_w && st.container_type == ContainerType::Normal && !skips_contents(n, st)) || replaced(n) || is_control(n)) return -1.0f;
        return std::max(0.0f, st.intrinsic_w);
    }
    static float contained_h(const Node* n, const ComputedStyle& st) {
        if ((!st.contain_h && st.container_type != ContainerType::Size && !skips_contents(n, st)) || replaced(n) || is_control(n)) return -1.0f;
        return std::max(0.0f, st.intrinsic_h);
    }

    // Controls shrink to their content and keep it in the middle of their height
    static bool is_control(const Node* n) {
        return n && n->is_element() && (n->tag == "button" || n->tag == "input" || n->tag == "select");
    }

    // Without a width as wide as its content, also as a block
    static bool fits_content(const Node* n) { return is_control(n) || (n && n->is_element() && n->tag == "textarea"); }

    static bool is_checkbox(const Node* n) {
        return n && n->is_element() && n->tag == "input" && (ascii_ieq(n->attr("type"), "checkbox") || ascii_ieq(n->attr("type"), "radio"));
    }

    // ::before and ::after are in the content, which these do not have; a picture that failed has (HTML 15.4.2)
    bool has_generated(const Node* n) const {
        if (n->tag == "img") return n->shows_alt || (n->img_failed && (!style_of(n).content_image() || shows_missing_icon(style_of(n))));
        if (n->tag == "textarea" || n->tag == "select" || replaced(n)) return false;
        if (n->tag != "input") return true;
        for (const char* type : {"checkbox", "radio", "range", "file", "color"}) if (ascii_ieq(n->attr("type"), type)) return true;
        return false;
    }

    static bool is_gauge(const Node* n) { return n && n->is_element() && (n->tag == "progress" || n->tag == "meter"); }

    // Room beside the text of a <select>: its inner padding and the arrow, or the scrollbar of a list
    static float select_room(const Node* n, const ComputedStyle& st) {
        return n->list_rows() > 0 ? 19.0f * st.zoom : st.appearance_none ? 0.0f : 20.0f * st.zoom;
    }

    static bool is_flex_or_grid(Display d) {
        return d == Display::Flex || d == Display::InlineFlex || d == Display::Grid || d == Display::InlineGrid;
    }

    void shift_content(LayoutBox& b, float dy) const {
        for (auto& run : b.inline_runs) run.rect.y += dy;
        b.baselines.move(dy);
        move_marks(b, 0.0f, dy);
        for (auto& ch : b.children) offset_tree(*ch, 0.0f, dy);
    }

    // Adds dh to the height of a box that is laid out. False, without a change, when that needs a new layout.
    bool grow_box_h(LayoutBox& b, float dh, bool apply = true) const {
        const auto& s = *b.style;
        const bool flex = s.display == Display::Flex || s.display == Display::InlineFlex;
        const bool row = s.flex_dir == FlexDir::Row || s.flex_dir == FlexDir::RowReverse;
        if (apply && !grow_box_h(b, dh, false)) return false;
        if (!apply) {
            if (b.has_abs_children || has_scroll_overflow(s) || aligns_content(s) || has_pct_height_descendant(b) ||
                s.display == Display::Grid || s.display == Display::InlineGrid) return false;
            if (flex && row && s.flex_wrap != FlexWrap::NoWrap) return false;
            if (flex && !row && (s.flex_dir != FlexDir::Column || s.row_gap.unit != Length::Unit::Px || is_safe_align(s.justify_content) || is_unsafe_align(s.justify_content) || s.justify_content == JustifyContent::SpaceBetween ||
                                 s.justify_content == JustifyContent::SpaceAround || s.justify_content == JustifyContent::SpaceEvenly)) return false;
        }
        for (auto& ch : b.children) {
            if (!flex) break;
            const auto& cs = *ch->style;
            const bool text = ch->node && ch->node->is_text();
            if (is_out_of_flow(cs)) continue;
            if (!apply && !text && (cs.margin.top.is_auto() || cs.margin.bottom.is_auto() || (!row && cs.flex_grow > 0.0f))) return false;
            const AlignItems al = (!text && cs.align_self != AlignItems::Auto) ? cs.align_self : s.align_items;
            float dy = 0.0f;
            if (!row) dy = s.justify_content == JustifyContent::Center ? dh * 0.5f : s.justify_content == JustifyContent::FlexEnd || s.justify_content == JustifyContent::End ? dh : 0.0f;
            else if (is_safe_align(al) || is_unsafe_align(al)) return false;
            else if (al == AlignItems::Center) dy = dh * 0.5f;
            else if (used_align(al, 0.0f) == AlignItems::FlexEnd) dy = dh;
            else if (al == AlignItems::Stretch && !text && cs.height.is_auto() &&
                     (!cs.max_height.is_auto() || !grow_box_h(*ch, dh, apply))) return false;
            if (apply && dy != 0.0f) offset_tree(*ch, 0.0f, dy);
        }
        if (!apply) return true;
        if (is_control(b.node) && !is_flex_or_grid(s.display)) shift_content(b, dh * 0.5f);
        b.border_box.h += dh;
        b.content_box.h += dh;
        return true;
    }

    bool is_block_level(Display d) const {
        return d == Display::Block || d == Display::Flex || d == Display::Grid ||
               d == Display::Table || d == Display::ListItem;
    }

    bool is_out_of_flow(const ComputedStyle& st) const {
        return st.position == Position::Absolute || st.position == Position::Fixed;
    }

    static bool has_renderable_shadow(const Node* n) {
        if (!n || !n->shadow_root) return false;
        for (const auto& ch : n->shadow_root->children) {
            if (ch->is_element() && ch->tag != "style" && ch->tag != "script" && ch->tag != "template")
                return true;
            if (ch->is_text() && !trim_view(ch->text).empty()) return true;
        }
        return false;
    }

    static const Node* enclosing_shadow_host(const Node* n) {
        for (const Node* p = n; p; p = p->parent)
            if (p->shadow_host) return p->shadow_host;
        return nullptr;
    }

    void collect_dom_children(const Node* parent, std::vector<const Node*>& out) const {
        for (const auto& ch : parent->children) {
            if (!ch->is_element() && !ch->is_text()) continue;
            if (ch->is_element()) {
                const auto& cst = style_of(ch.get());
                if (cst.display == Display::None) continue;
                if (ch->tag == "slot" && cst.display == Display::Contents) {
                    expand_slot(ch.get(), out, 0);
                    continue;
                }
                if (cst.display == Display::Contents) {
                    collect_flow_children(ch.get(), out);
                    continue;
                }
            }
            out.push_back(ch.get());
        }
    }

    void expand_slot(const Node* slot_node, std::vector<const Node*>& out, int depth = 0) const {
        if (!slot_node || depth > 8) return;
        if (style_of(slot_node).display == Display::None) return;
        const Node* host = enclosing_shadow_host(slot_node);
        if (!host) {
            collect_dom_children(slot_node, out);
            return;
        }
        std::string_view sname = slot_node->attr("name");
        bool matched_any = false;
        for (const auto& lc : host->children) {
            if (!lc->is_element() && !lc->is_text()) continue;
            if (lc->is_element()) {
                if (lc->attr("slot") != sname) continue;
                matched_any = true;
                const auto& lst = style_of(lc.get());
                if (lst.display == Display::None) continue;
                if (lc->tag == "slot" && lst.display == Display::Contents) {
                    expand_slot(lc.get(), out, depth + 1);
                    continue;
                }
                if (lst.display == Display::Contents) {
                    collect_flow_children(lc.get(), out);
                    continue;
                }
                out.push_back(lc.get());
            } else if (lc->is_text() && sname.empty()) {
                if (!trim_view(lc->text).empty()) matched_any = true;
                out.push_back(lc.get());
            }
        }
        if (!matched_any) collect_dom_children(slot_node, out);
    }

    // Collect children flattening `display: contents` wrappers and Shadow DOM `<slot>` distribution
    void collect_flow_children(const Node* parent, std::vector<const Node*>& out) const {
        if (const StandIn* text = parent->is_element() && parent->tag == "::text" ? stand_in(parent) : nullptr) {
            out.insert(out.end(), text->parts.begin(), text->parts.end());
            return;
        }
        const size_t from = out.size();
        if (parent->is_element() && parent->tag == "slot") {
            expand_slot(parent, out, 0);
            return;
        }
        const ComputedStyle* pst = parent->is_element() ? &style_of(parent) : nullptr;
        const bool items = pst && is_flex_or_grid(pst->display);
        if (pst && !items && pst->display != Display::Table && pst->display != Display::TableRow && pst->display != Display::TableRowGroup) pst = nullptr;
        if (pst) add_stand_in(parent, pst->shown_before().get(), false, items && !pst->is_old_flex_box(), out);
        if (parent->shows_alt && shows_missing_icon(style_of(parent))) out.push_back(missing_picture(parent));
        const auto& children = has_renderable_shadow(parent) ? parent->shadow_root->children : parent->children;
        const bool closed = parent->is_element() && parent->tag == "details" && !parent->has_attr("open"); // shows the summary only
        bool summary = false;
        if (is_file_field(parent)) add_file_parts(parent, out);
        for (const auto& ch : children) {
            if (!ch->is_element() && !ch->is_text()) continue;
            if (closed && (summary || !ch->is_element() || ch->tag != "summary")) continue;
            summary = closed;
            if (ch->is_element()) {
                const auto& cst = style_of(ch.get());
                if (cst.display == Display::None) continue;
                if (ch->tag == "slot" && cst.display == Display::Contents) {
                    expand_slot(ch.get(), out, 0);
                    continue;
                }
                if (cst.display == Display::Contents) {
                    collect_flow_children(ch.get(), out);
                    continue;
                }
            }
            out.push_back(ch.get());
        }
        if (pst) add_stand_in(parent, pst->shown_after().get(), true, items && !pst->is_old_flex_box(), out);
        if (items) join_texts(parent, out, from);
    }

    std::shared_ptr<Image> find_img_for(const Node* node) const {
        auto try_key = [&](std::string_view url, const Node* of = nullptr) -> std::shared_ptr<Image> {
            if (url.empty()) return nullptr;
            auto it = images.find(image_key(url, of ? image_cors_of(*of) : ImageCors::None));
            if (it != images.end() && it->second && it->second->has_content()) return it->second;
            return nullptr;
        };
        if (const std::string* own = is_img(node) ? style_of(node).content_image() : nullptr)
            if (auto p = try_key(*own)) return p;
        if (node->is_element() && is_img(node) && style_of(node).content_gradient()) return nullptr;
        if (node->shows_image) return node->tag == "object" ? try_key(trim_view(node->attr("data"))) : node->tag == "embed" ? try_key(trim_view(node->attr("src"))) : nullptr;
        // Prefer parent <a-img src="..."> over gray SVG data-URI placeholders
        if (node->tag == "img" && node->parent && node->parent->is_element() && node->parent->tag == "a-img") {
            std::string_view own = node->attr("src");
            if (own.empty() || ascii_istarts_with(own, "data:image/svg+xml")) {
                if (auto p = try_key(node->parent->attr("src"), node->parent)) return p;
            }
        }
        if (node->tag == "canvas") {
            if (node->media_image && node->media_image->has_content()) return node->media_image;
            return nullptr;
        }
        if (node->tag == "video") {
            if (node->media_image && node->media_image->has_content()) return node->media_image;
            if (auto p = try_key(node->attr("poster"))) return p;
            return nullptr;
        }
        if (auto p = try_key(node->attr("data-resolved-src"), node)) return p;
        if (auto p = try_key(node->attr("src"), node)) return p;
        if (auto p = try_key(node->attr("data-src"), node)) return p;
        return nullptr;
    }

    bool has_definite_h(const Length& l, float ch) const {
        if (l.is_auto() || l.is_intrinsic()) return false;
        return !is_pct_len(l) || ch >= 0.0f;
    }

    // CSS 2.1 9.2.1.1: an inline element with a block in it, also as generated content
    bool inline_has_block_descendant(const Node* node, bool* hit_limit = nullptr) const {
        if (!node || !node->is_element()) return false;
        if (stack_low()) {
            if (hit_limit) *hit_limit = true;
            return false;
        }
        auto cit = inline_blk_cache.find(node);
        if (cit != inline_blk_cache.end()) return cit->second;
        bool result = false;
        bool local_limit = false;
        const auto& st = style_of(node);
        if (st.display == Display::Inline && !is_atomic_inline(node)) {
            if (is_block_content(st.shown_before()) || is_block_content(st.shown_after())) {
                result = true;
            } else {
                std::vector<const Node*> chs;
                collect_flow_children(node, chs);
                for (const Node* ch : chs) {
                    if (!ch->is_element()) continue;
                    const auto& cst = style_of(ch);
                    if (cst.display == Display::None) continue;
                    if (is_out_of_flow(cst) || cst.float_mode != FloatMode::None) continue;
                    if (is_block_level(cst.display)) {
                        result = true;
                        break;
                    }
                    if (cst.display == Display::Contents || cst.display == Display::Inline) {
                        if (inline_has_block_descendant(ch, &local_limit)) {
                            result = true;
                            break;
                        }
                    }
                }
            }
        }
        if (result || !local_limit) inline_blk_cache.emplace(node, result);
        if (local_limit && hit_limit) *hit_limit = true;
        return result;
    }

    // Returns if it has a ratio
    bool get_svg_intrinsic(const Node* svg, float& out_w, float& out_h, bool* out_ratio_only = nullptr) const {
        out_w = 0; out_h = 0;
        if (out_ratio_only) *out_ratio_only = false;
        // SVG 2 8.7: a percentage is no size of its own
        const auto size = [&](const char* name, float& out) { return svg->has_attr(name) && !svg->attr(name).ends_with("%") && parse_float(svg->attr(name), out) && out > 0; };
        const bool has_w = size("width", out_w), has_h = size("height", out_h);
        if (!has_w) out_w = 0;
        if (!has_h) out_h = 0;
        std::string_view vb = svg->has_attr("viewbox") ? svg->attr("viewbox") : std::string_view{};
        if (vb.empty()) {
            for (const auto& ch : svg->children) {
                if (ch->is_element() && ch->tag == "g" && ch->has_attr("viewbox")) {
                    vb = ch->attr("viewbox");
                    break;
                }
            }
        }
        bool ratio = has_w && has_h;
        if (!ratio && !vb.empty()) {
            float vals[4]{};
            int cnt = 0;
            size_t p = 0;
            while (p < vb.size() && cnt < 4) {
                while (p < vb.size() && (is_ascii_space(vb[p]) || vb[p] == ',')) ++p;
                size_t s = p;
                while (p < vb.size() && !is_ascii_space(vb[p]) && vb[p] != ',') ++p;
                if (p > s && parse_float(vb.substr(s, p - s), vals[cnt])) ++cnt;
            }
            if (cnt == 4 && vals[2] > 0 && vals[3] > 0) {
                ratio = true;
                if (out_w <= 0 && out_h <= 0) {
                    out_w = vals[2]; out_h = vals[3];
                    if (out_ratio_only) *out_ratio_only = true;
                }
                else if (out_w <= 0) out_w = out_h * (vals[2] / vals[3]);
                else if (out_h <= 0) out_h = out_w * (vals[3] / vals[2]);
            }
        }
        if (out_w <= 0) out_w = 300.0f;
        if (out_h <= 0) out_h = 150.0f;
        return ratio;
    }

    // The natural size of a replaced element with the ratio of aspect-ratio, if that is the one to use
    bool natural_size(const Node* n, float& w, float& h, bool& ratio_only) const {
        const bool own = own_size(n, w, h, ratio_only);
        const ComputedStyle& st = style_of(n);
        w *= st.zoom;
        h *= st.zoom;
        if (st.aspect_ratio <= 0.0f || (st.aspect_ratio_auto && own && w > 0.0f && h > 0.0f)) return own;
        if (w <= 0.0f) w = h > 0.0f ? h * st.aspect_ratio : 1e-3f * st.aspect_ratio; // without a size almost none, but the ratio
        h = w / st.aspect_ratio;
        return true;
    }

    // Of a replaced element, by what it shows or its attributes; 0 if unknown. False if the sizes are no ratio.
    bool own_size(const Node* n, float& w, float& h, bool& ratio_only) const {
        w = h = 0.0f;
        ratio_only = false;
        if (n->tag == "svg") return get_svg_intrinsic(n, w, h, &ratio_only);
        if (n->is_transition_part()) {
            const auto& pictures = n->owner_doc->transition->pictures;
            const auto it = pictures.find(n);
            if (it == pictures.end()) return false;
            w = it->second.width / style_of(n).zoom;
            h = it->second.height / style_of(n).zoom;
            return w > 0.0f && h > 0.0f;
        }
        if (const auto img = find_img_for(n)) {
            const float density = is_img(n) ? n->img_density : 1.0f;
            w = static_cast<float>(img->width) / density;
            h = static_cast<float>(img->height) / density;
            ratio_only = img->natural.ratio_only();
            return img->natural.ratio && n->tag != "iframe";
        }
        if (n->shows_image) return false;
        if (n->has_attr("width")) parse_float(n->attr("width"), w);
        if (n->has_attr("height")) parse_float(n->attr("height"), h);
        const bool both = w > 0.0f && h > 0.0f;
        if (is_img(n)) return true;
        if (w <= 0.0f) w = 300.0f; // CSS 2.1 10.3.2
        if (h <= 0.0f) h = 150.0f;
        return n->tag == "canvas" || (n->tag == "video" && both);
    }

    // Without percentages
    float vertical_pb(const ComputedStyle& st) const {
        return len(st.padding.top, 0.0f, st.font_size) + len(st.padding.bottom, 0.0f, st.font_size) + st.border_top + st.border_bottom;
    }

    // CSS Sizing 4, 5: whether a box has its width from its height or the limits of that
    static bool has_ratio_width(const Node* n, const ComputedStyle& st) {
        return st.aspect_ratio > 0.0f && st.width.is_auto() && n->is_element() && !is_img(n) && n->tag != "video" && n->tag != "canvas" && n->tag != "iframe" && n->tag != "svg";
    }
    // The width of its border box for a height of its content
    static float ratio_width(const ComputedStyle& st, float h, float horiz_pb, float vert_pb) {
        const bool whole = st.ratio_of_border_box();
        return (std::max(0.0f, h) + (whole ? vert_pb : 0.0f)) * st.aspect_ratio + (whole ? 0.0f : horiz_pb);
    }
    // 5.1.2: limits of an automatic height are some of the width, too
    float within_ratio_limits(const Node* n, const ComputedStyle& st, float w, float containing_h, float around, float horiz_pb, float vert_pb) const {
        const auto across = [&](const Length& l) {
            return ratio_width(st, height_of(n, st, l, std::max(0.0f, containing_h), around) - (st.box_sizing == BoxSizing::BorderBox ? vert_pb : 0.0f), horiz_pb, vert_pb);
        };
        if (has_definite_h(st.max_height, containing_h)) w = std::min(w, across(st.max_height));
        if (has_definite_h(st.min_height, containing_h)) w = std::max(w, across(st.min_height));
        return w;
    }
    // CSS Grid 6.2: `normal` keeps the ratio
    static bool keeps_grid_ratio(const Node* n, const ComputedStyle& st, const ComputedStyle& grid) {
        return has_ratio_width(n, st) && st.justify_self == AlignItems::Auto && grid.justify_items == AlignItems::Stretch && !(grid.align_words & kJustifyItemsWord);
    }
    static bool has_auto_min_w(const ComputedStyle& st) { return st.min_width.is_auto() && !has_scroll_overflow(st); }

    // CSS 2.1 10.3.2, 10.4: the content width of a picture with width: auto, by its ratio also from the limits of the height.
    // `w` and `h` are its natural size; containing sizes below 0 are not known
    float picture_width(const Node* n, const ComputedStyle& st, float w, float h, float containing_w, float containing_h, float horiz_pb, float vert_pb) const {
        const bool whole = st.box_sizing == BoxSizing::BorderBox;
        const auto limit = [&](const Length& l, bool across, float none) {
            const float base = across ? containing_w : containing_h;
            if (!has_definite_h(l, base) || (across && n == bare)) return none;
            return std::max(0.0f, (across ? width_of(st, l, std::max(0.0f, base)) : height_of(n, st, l, std::max(0.0f, base), std::max(0.0f, containing_w))) - (!whole ? 0.0f : across ? horiz_pb : vert_pb));
        };
        const float ratio = w / h;
        const float min_h = limit(st.min_height, false, 0.0f), max_h = std::max(min_h, limit(st.max_height, false, 1e9f));
        if (has_definite_h(st.height, containing_h)) return std::clamp(limit(st.height, false, 0.0f), min_h, max_h) * ratio;
        const float min_w = limit(st.min_width, true, 0.0f), max_w = std::max(min_w, limit(st.max_width, true, 1e9f));
        if (w > max_w && h > max_h) return max_w / w <= max_h / h ? max_w : std::max(min_w, max_h * ratio);
        if (w < min_w && h < min_h) return min_w / w <= min_h / h ? std::min(max_w, min_h * ratio) : min_w;
        if (w > max_w) return max_w;
        if (w < min_w) return min_w;
        return h > max_h ? std::max(max_h * ratio, min_w) : h < min_h ? std::min(min_h * ratio, max_w) : w;
    }

    // CSS 2.1 10.3.2: a picture that has only a ratio is as wide as there is room
    bool fills_room(const Node* n, const ComputedStyle& st) const {
        if (!n->is_element() || (n->tag != "svg" && !is_img(n)) || !st.width.is_auto() || has_definite_h(st.height, -1.0f)) return false;
        float w = 0.0f, h = 0.0f;
        bool ratio_only = false;
        natural_size(n, w, h, ratio_only);
        return ratio_only;
    }

    // The outer width of such a picture in a flex box, with the limits of its height
    float filled_width(const Node* n, const ComputedStyle& st, float containing_w, float containing_h, float horiz_pb) const {
        float w = 0.0f, h = 0.0f;
        bool ratio_only = false;
        natural_size(n, w, h, ratio_only);
        const float room = std::max(0.0f, containing_w - horiz_pb);
        if (w <= 0.0f || h <= 0.0f || room <= 0.0f) return containing_w;
        return picture_width(n, st, room, room * h / w, containing_w, containing_h, horiz_pb, vertical_pb(st)) + horiz_pb;
    }

    struct DividedInline;

    // A child in an inline formatting context, or generated content of the node
    struct InlineNode {
        enum class Edge : uint8_t { None, Open, Close };
        const Node* node;
        const ComputedStyle* pseudo;
        DividedInline* in; // the innermost one around; itself for its edges
        Edge edge = Edge::None;
        InlineNode(const Node* n, const ComputedStyle* p = nullptr, DividedInline* d = nullptr, Edge e = Edge::None) : node(n), pseudo(p), in(d), edge(e) {}
    };

    // A part of an inline formatting context, in document order
    struct InlinePiece {
        enum class Kind : uint8_t { Text, Box, Br, Wbr, Open, Close, Oof };
        Kind kind = Kind::Text;
        const Node* node = nullptr;
        const ComputedStyle* style = nullptr;
        const ComputedStyle* pseudo = nullptr; // generated content of the node
        std::string text;
        std::unique_ptr<LayoutBox> box;
        float w = 0.0f;       // Open, Close: margin, border and padding of that end
        float shift = 0.0f;   // of the baseline, upwards from that of the block
        VerticalAlign valign = VerticalAlign::Baseline; // Top and Bottom only: aligned to the line
        float opacity = 1.0f;
        bool wrap = true;     // Text, Box: the innermost element around it and the text or box before lets lines wrap
        bool slotted = false; // as in InlineRun
        bool after = false;   // pseudo is ::after
        size_t floats = SIZE_MAX; // Br: those before it
        bool boxes = false;   // Open: with a box on each line
        bool lasting = false; // Open: whatever the style is
        std::shared_ptr<std::vector<PendingOof>> pending; // Open: absolute boxes that the element contains
        DividedInline* divided = nullptr; // Open: blocks interrupt the element
        std::vector<LayoutBox*> parts{}; // Open: its boxes, from left to right as if all lines were one
    };

    // CSS 2.1 9.2.1.1: an inline element with blocks in it. Its lines are above, between and below them, in groups of their own
    struct DividedInline {
        InlinePiece open; // stands for the element in the groups that it goes on in
        DividedInline* outer = nullptr;
        float end = 0.0f, opacity = 1.0f; // the edge at its end; of the text inside
        bool closed = false;
        LayoutBox* part = nullptr;  // around the blocks since the last line
        LayoutBox* last = nullptr;  // of its boxes
        Rect from, to;              // padding boxes of the first and the last one

        void note(LayoutBox& b) {
            const Rect port = b.padding_box();
            if (!last) from = port;
            last = &b;
            to = port;
        }
    };
    // Those of a block
    struct Divided {
        std::vector<std::unique_ptr<DividedInline>> all; // until their absolute boxes are laid out
        std::vector<DividedInline*> open;    // from the outermost one to the innermost one
        std::vector<DividedInline*> carried; // those that were open before the batch
    };

    FontMetrics metrics_of(const ComputedStyle& st) const {
        if (st.font_size <= 0.0f) return {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        return metrics_of(FontKey{st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get()});
    }
    // Width of a character for `size` and `cols`, as in Chromium
    float average_character(const ComputedStyle& st) const {
        const float w = metrics_of(st).average;
        return std::max(w, std::round(w));
    }

    FontMetrics metrics_of(const FontKey& k) const {
        if (!last_metrics || last_metrics->first.families != k.families || !(last_metrics->first == k)) {
            auto it = font_metrics.find(k);
            if (it == font_metrics.end()) it = font_metrics.emplace(k, fonts.metrics(k.fam, k.size_px, k.weight, k.italic, k.families)).first;
            last_metrics = &*it;
        }
        return last_metrics->second;
    }

    float space_width(const ComputedStyle& st) const {
        return st.spacing().after(' ') + (st.font_size > 0.0f ? get_font_snap(st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get()).space_w : 0.0f);
    }
    float line_height_of(const ComputedStyle& st) const {
        return st.line_height_px >= 0.0f || st.line_height >= 0.0f ? used_line_height(st, fonts) : normal_line_height(metrics_of(st));
    }

    static bool collapses_spaces(const ComputedStyle& st) {
        return st.white_space != WhiteSpace::Pre && st.white_space != WhiteSpace::PreWrap;
    }

    // CSS 2.1 9.4.3: percentages of an indefinite height are auto
    void offset_relative(LayoutBox& b, const ComputedStyle& st, float containing_w, float containing_h) const {
        const float dx = !st.left.is_auto() ? len(st.left, containing_w, st.font_size) : !st.right.is_auto() ? -len(st.right, containing_w, st.font_size) : 0.0f;
        const float dy = has_definite_h(st.top, containing_h) ? len(st.top, containing_h, st.font_size)
                       : has_definite_h(st.bottom, containing_h) ? -len(st.bottom, containing_h, st.font_size) : 0.0f;
        b.rel_x = dx;
        b.rel_y = dy;
        offset_tree(b, dx, dy);
    }

    // Puts the border box at a place of the flow; position: relative moves it from there
    void place_at(LayoutBox& b, float x, float y) const { offset_tree(b, x + b.rel_x - b.border_box.x, y + b.rel_y - b.border_box.y); }

    // CSS 2.1 10.8.1: how far vertical-align raises an inline box in its parent
    float baseline_shift(const ComputedStyle& st, const ComputedStyle& parent, float above, float below) const {
        switch (st.vertical_align) {
        case VerticalAlign::Sub: return -(parent.font_size * 0.2f + 1.0f); // as Blink
        case VerticalAlign::Super: return parent.font_size / 3.0f + 1.0f;
        case VerticalAlign::Middle: return metrics_of(parent).ex * 0.5f - (above - below) * 0.5f;
        case VerticalAlign::TextTop: return metrics_of(parent).ascent - above;
        case VerticalAlign::TextBottom: return below - metrics_of(parent).descent;
        case VerticalAlign::Length: return len(st.vertical_align_len, line_height_of(st), st.font_size);
        default: return 0.0f;
        }
    }

    // Heights of a line of text over and under its baseline, with the leading
    void text_extent(const ComputedStyle& st, float& above, float& below) const {
        const FontMetrics m = metrics_of(st);
        const float lh = line_height_of(st);
        above = std::floor((lh - (m.ascent + m.descent)) * 0.5f) + m.ascent;
        below = lh - above;
    }

    // CSS 2.1 10.8.1: with a normal line height, also the fonts that stand in for missing characters make room
    void add_text_extent(std::string_view text, const ComputedStyle& st, float& above, float& below) const {
        if (st.line_height_px >= 0.0f || st.line_height >= 0.0f || st.font_size <= 0.0f || is_ascii(text)) return;
        const TextExtent e = fonts.extent(text, st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get());
        above = std::max(above, e.above);
        below = std::max(below, e.below);
    }

    // CSS Forms: field-sizing: content, with room for the caret
    float field_content_width(const Node* field, const ComputedStyle& st) const {
        ComputedStyle left = st;
        left.text_align = TextAlign::Left;
        return std::max(1.0f, std::ceil(FieldText(*field, left, fonts, 1e6f).widest() * 64.0f) / 64.0f);
    }

    // First or last baseline of the lines in a box
    bool find_baseline(const LayoutBox& b, bool last, float& y) const {
        // CSS Flexbox 8.5, Grid 10.6: there is always one with an item, the same as first and as last one
        if (b.baseline_child < b.children.size()) {
            const LayoutBox& item = *b.children[b.baseline_child];
            y = item.border_box.y - item.rel_y - item.mar_t + item_baseline(item); // CSS 2.1 9.4.3: as if it were not moved
            return true;
        }
        bool found = false;
        auto add = [&](float v) {
            y = !found ? v : last ? std::max(y, v) : std::min(y, v);
            found = true;
        };
        if (b.baselines.any) add(b.content_box.y + (last ? b.baselines.last : b.baselines.first));
        const bool in_lines = b.baselines.any || b.inline_fragment; // whatever is in a line has its baseline
        if (!in_lines) for (const auto& run : b.inline_runs) {
            const FontMetrics m = metrics_of(FontKey{run.font_family, run.font_size, run.font_weight, run.font_italic, run.font_families.get()});
            add(run.rect.y + std::floor((run.rect.h - (m.ascent + m.descent)) * 0.5f) + m.ascent);
        }
        for (const auto& ch : b.children) {
            float v = 0.0f;
            if (is_out_of_flow(ch->style) || ch->style->float_mode != FloatMode::None || (b.baselines.any && ch->inline_fragment && !ch->block_part)) continue;
            const Display d = ch->style->display;
            const bool atomic = d == Display::InlineBlock || d == Display::InlineFlex || d == Display::InlineGrid ||
                                (d == Display::Inline && ch->node && (replaced(ch->node) || is_control(ch->node)));
            if (atomic && in_lines) continue;
            if (atomic && d != Display::Inline && is_flex_or_grid(b.style->display)) add((find_baseline(*ch, last, v) ? v : ch->border_box.y + ch->border_box.h) - ch->rel_y); // blocks there
            else if (atomic) add(ch->border_box.y - ch->rel_y - ch->mar_t + box_baseline(*ch, ch->node == b.node));
            else if (ch->node && ch->node->is_element() && replaced(ch->node)) continue;
            else if (last && d == Display::Table) continue; // as Blink: a table has a first baseline only
            else if (last && has_scroll_overflow(ch->style) && !is_flex_or_grid(d)) add(ch->border_box.y - ch->rel_y + ch->border_box.h + ch->mar_b); // CSS Align 9.1
            else if (find_baseline(*ch, last, v)) add(seen_baseline(*ch, v) - ch->rel_y);
        }
        return found;
    }

    // CSS Align 9.1: the baseline of a box that scrolls is never outside of its border edges
    static float seen_baseline(const LayoutBox& b, float y) {
        return has_scroll_overflow(b.style) ? std::clamp(y, b.border_box.y, b.border_box.y + std::max(0.0f, b.border_box.h)) : y;
    }

    // Baseline of an item of a flex or grid box, from the top of its margin box; the lower edge if it has no text
    float item_baseline(const LayoutBox& b) const {
        float y = 0.0f;
        if (b.node && b.node->is_element() && is_control(b.node) && b.node->tag != "textarea") return box_baseline(b, false);
        return find_baseline(b, false, y) ? seen_baseline(b, y) - b.border_box.y + b.mar_t : b.border_box.h + b.mar_t;
    }

    // Baseline of an atomic inline box, from the top of its margin box
    float box_baseline(const LayoutBox& b, bool pseudo) const {
        const float bottom = b.border_box.h + b.mar_t + b.mar_b;
        const Node* n = pseudo ? nullptr : b.node;
        if (n && n->is_element() && n->tag == "textarea") return bottom; // it scrolls
        const bool control = n && n->is_element() && is_control(n);
        float y = 0.0f;
        const std::string* shown = b.style->svg.find("display");
        const bool flow = !is_flex_or_grid(b.style->display) && b.style->display != Display::Table && !(shown && *shown == "inline-table");
        if (!control && flow && has_scroll_overflow(b.style)) return bottom;
        if (control && ascii_ieq(n->attr("type"), "range") && n->tag == "input") return b.mar_t + b.border_box.h;
        if (control && is_color_field(n)) return color_well(b.content_box).y + color_well(b.content_box).h - b.border_box.y + b.mar_t;
        if (find_baseline(b, flow, y)) return y - b.border_box.y + b.mar_t;
        if (control && n->tag != "button" && !ascii_ieq(n->attr("type"), "checkbox") && !ascii_ieq(n->attr("type"), "radio")) {
            const FontMetrics m = metrics_of(style_of(n));
            return b.content_box.y - b.border_box.y + b.mar_t + (b.content_box.h - m.ascent - m.descent) * 0.5f + m.ascent;
        }
        if (control && n->tag != "button" && !b.style->appearance_none) return b.mar_t + b.border_box.h; // check boxes stand on their edge
        if (n && n->is_element() && n->tag == "button") return b.mar_t + b.border_box.h - b.style->border_bottom - b.pad_b; // one without text stands on the edge of its content
        return bottom;
    }

    // Appends text with its white space collapsed; CSS Text 3 4.1.1: also with that of the pieces before
    static std::string inline_text(std::string_view text, const ComputedStyle& st, const std::vector<InlinePiece>& out) {
        std::string txt = !collapses_spaces(st) ? std::string(text)
                        : st.white_space == WhiteSpace::PreLine ? collapse_spaces_keep_newlines(text) : collapse_whitespace(text);
        if (collapses_spaces(st) && !txt.empty() && txt.front() == ' ') {
            for (size_t i = out.size(); i-- > 0;) {
                const InlinePiece& p = out[i];
                if (p.kind == InlinePiece::Kind::Open || p.kind == InlinePiece::Kind::Close || p.kind == InlinePiece::Kind::Oof) continue;
                if (p.kind == InlinePiece::Kind::Text && p.text.back() == ' ' && collapses_spaces(*p.style)) txt.erase(0, 1);
                break;
            }
        }
        return apply_text_transform(std::move(txt), st.text_transform);
    }

    float inline_edge(const ComputedStyle& st, bool left, float avail_w) const {
        const Length& mar = left ? st.margin.left : st.margin.right;
        return (mar.is_auto() ? 0.0f : len(mar, avail_w, st.font_size)) + (left ? st.border_left : st.border_right) +
               std::max(0.0f, len(left ? st.padding.left : st.padding.right, avail_w, st.font_size));
    }

    float start_edge(const ComputedStyle& st, float avail_w) const { return inline_edge(st, st.direction != Direction::Rtl, avail_w); }
    float end_edge(const ComputedStyle& st, float avail_w) const { return inline_edge(st, st.direction == Direction::Rtl, avail_w); }

    // CSS Sizing 3 5.2.1: the margins of both sides in the width of a parent that depends on its content, where a percentage is of nothing
    float margins_w(const ComputedStyle& st) const {
        return (st.margin.left.is_auto() ? 0.0f : len(st.margin.left, 0.0f, st.font_size)) + (st.margin.right.is_auto() ? 0.0f : len(st.margin.right, 0.0f, st.font_size));
    }
    float paddings_w(const ComputedStyle& st, float avail_w) const {
        return std::max(0.0f, len(st.padding.left, avail_w, st.font_size)) + std::max(0.0f, len(st.padding.right, avail_w, st.font_size));
    }

    bool is_inline_content(const std::shared_ptr<ComputedStyle>& pst) const {
        return pst && pst->has_content && pst->display != Display::None && !is_out_of_flow(*pst) && pst->float_mode == FloatMode::None && !is_block_level(pst->display);
    }

    bool is_block_content(const std::shared_ptr<ComputedStyle>& pst) const {
        return pst && pst->has_content && !is_out_of_flow(*pst) && pst->float_mode == FloatMode::None && is_block_level(pst->display);
    }

    bool is_float_content(const std::shared_ptr<ComputedStyle>& pst) const {
        return pst && pst->has_content && pst->display != Display::None && !is_out_of_flow(*pst) && pst->float_mode != FloatMode::None;
    }

    bool is_oof_content(const std::shared_ptr<ComputedStyle>& pst) const {
        return pst && pst->has_content && pst->display != Display::None && is_out_of_flow(*pst);
    }

    // The innermost element around the last text or box of a line and the next one
    struct Joint { const ComputedStyle* around = nullptr; size_t seen = 0; };
    Joint joint{};

    // At a text or box directly in an element of this style. Returns if lines can wrap before it
    bool join(const ComputedStyle& in) {
        const bool wrap = !joint.around || wraps(*joint.around);
        joint.around = &in;
        ++joint.seen;
        return wrap;
    }
    // Behind an element that had seen that many at its start
    void leave(const ComputedStyle& parent, size_t seen) { if (joint.seen != seen) joint.around = &parent; }

    // ::before or ::after of an element, whose style is `parent`
    void collect_pseudo(const Node* owner, const ComputedStyle& pst, const ComputedStyle& parent, bool after, std::vector<InlinePiece>& out,
                        float avail_w, float containing_h, float shift, VerticalAlign valign, float opacity) {
        if (pst.display == Display::None || !pst.has_content) return;
        auto add = [&](InlinePiece::Kind kind) -> InlinePiece& {
            InlinePiece p;
            p.kind = kind;
            p.node = owner;
            p.style = p.pseudo = &pst;
            p.shift = shift;
            p.valign = valign;
            p.opacity = opacity;
            p.after = after;
            out.push_back(std::move(p));
            return out.back();
        };
        if (is_out_of_flow(pst)) {
            add(InlinePiece::Kind::Oof);
            return;
        }
        if (pst.float_mode != FloatMode::None) {
            if (float_sink && &float_sink->pieces == &out) float_sink->place_float(stand_in_for(owner, pst, after, false));
            return;
        }
        if (pst.vertical_align == VerticalAlign::Top || pst.vertical_align == VerticalAlign::Bottom) valign = pst.vertical_align;
        if (pst.display != Display::Inline) {
            if (auto pb = layout_pseudo_box(owner, pst, avail_w, containing_h, 0.0f, 0.0f)) {
                const float above = box_baseline(*pb, true);
                shift += baseline_shift(pst, parent, above, pb->border_box.h + pb->mar_t + pb->mar_b - above);
                InlinePiece& p = add(InlinePiece::Kind::Box);
                p.wrap = join(parent);
                p.box = std::move(pb);
            }
            return;
        }
        float above = 0.0f, below = 0.0f;
        text_extent(pst, above, below);
        shift += baseline_shift(pst, parent, above, below);
        const size_t seen = joint.seen;
        const float start = start_edge(pst, avail_w), end = end_edge(pst, avail_w);
        const bool boxes = needs_inline_box(pst), edges = boxes || start != 0.0f || end != 0.0f || pst.unicode_bidi != UnicodeBidi::Normal;
        if (edges) {
            InlinePiece& p = add(InlinePiece::Kind::Open);
            p.w = start;
            p.boxes = boxes;
        }
        auto add_text = [&](const std::string& text) {
            std::string txt = inline_text(text, pst, out);
            if (txt.empty()) return;
            InlinePiece& p = add(InlinePiece::Kind::Text);
            p.wrap = join(pst);
            p.text = std::move(txt);
        };
        if (!pst.content_parts) add_text(pst.content);
        else for (const auto& part : stand_in_for(owner, pst, after, false)->children) {
            if (part->is_text()) {
                add_text(part->text);
            } else if (auto img = layout_element(part.get(), avail_w, containing_h, 0.0f, 0.0f, true)) {
                InlinePiece& p = add(InlinePiece::Kind::Box);
                p.wrap = join(pst);
                p.box = std::move(img);
            }
        }
        if (edges) add(InlinePiece::Kind::Close).w = end;
        leave(parent, seen);
    }

    // CSS Pseudo 4 2.2: ::first-letter for the next text, and the element that it belongs to
    const ComputedStyle* first_letter = nullptr;
    const Node* first_letter_of = nullptr;

    // With the punctuation before and after it
    static size_t end_of_first_letter(std::string_view text, size_t at) {
        for (bool found = false; at < text.size();) {
            const auto word = word_at(text, at);
            if (is_ascii_space(text[at]) || (word.letters && found)) break;
            found = found || word.letters;
            at = word.letters ? next_grapheme(text, at) : word.to;
        }
        return at;
    }

    // Places the floats that are found in inline elements while the pieces of their block are collected
    struct BlockFlow;
    BlockFlow* float_sink = nullptr;

    void collect_inline_pieces(const Node* node, std::vector<InlinePiece>& out, float avail_w, float containing_h,
                               float shift = 0.0f, VerticalAlign valign = VerticalAlign::Baseline, float opacity = 1.0f) {
        if (!node) return;
        if (stack_low()) {
            truncated = true;
            return;
        }
        auto add = [&](InlinePiece::Kind kind, const Node* n, const ComputedStyle& st) -> InlinePiece& {
            InlinePiece p;
            p.kind = kind;
            p.node = n;
            p.style = &st;
            p.shift = shift;
            p.valign = valign;
            p.opacity = opacity;
            out.push_back(std::move(p));
            return out.back();
        };
        if (node->is_text()) {
            const Node* pnode = node->parent ? node->parent : node;
            const auto& pst = text_style(node);
            if (pst.display == Display::None || node->text.empty()) return;
            std::string txt = inline_text(node->text, pst, out);
            if (first_letter && !trim_view(txt).empty()) {
                const ComputedStyle& letter = *std::exchange(first_letter, nullptr);
                const size_t from = txt.find_first_not_of(" \t\n\f\r"), to = end_of_first_letter(txt, from);
                if (letter.float_mode != FloatMode::None && float_sink && &float_sink->pieces == &out) {
                    float_sink->place_float(stand_in_for(first_letter_of, letter, StandIn::Letter, false, txt.substr(from, to - from)));
                } else {
                    const float start = start_edge(letter, avail_w), end = end_edge(letter, avail_w);
                    const bool edges = needs_inline_box(letter) || start != 0.0f || end != 0.0f;
                    float up = 0.0f, down = 0.0f;
                    text_extent(letter, up, down);
                    const size_t begin = out.size();
                    if (edges) add(InlinePiece::Kind::Open, pnode, letter).w = start;
                    InlinePiece& p = add(InlinePiece::Kind::Text, pnode, letter);
                    p.wrap = join(pst);
                    p.text = txt.substr(from, to - from);
                    if (edges) add(InlinePiece::Kind::Close, pnode, letter).w = end;
                    for (size_t i = begin; i < out.size(); ++i) out[i].shift += baseline_shift(letter, pst, up, down);
                }
                txt.erase(0, to);
            }
            if (!txt.empty()) {
                InlinePiece& p = add(InlinePiece::Kind::Text, pnode, pst);
                p.wrap = join(pst);
                p.text = std::move(txt);
                p.slotted = pnode->shadow_root != nullptr;
            }
            return;
        }
        if (!node->is_element()) return;
        const auto& st = style_of(node);
        if (st.display == Display::None) return;
        const ComputedStyle& parent = node->parent ? style_of(node->parent) : st;
        if (is_out_of_flow(st)) {
            add(InlinePiece::Kind::Oof, node, st);
            return;
        }
        if (st.float_mode != FloatMode::None && float_sink && &float_sink->pieces == &out) {
            float_sink->place_float(node);
            return;
        }
        if (node->tag == "br" || node->tag == "wbr") {
            const size_t before = float_sink && &float_sink->pieces == &out ? float_sink->floats.size() : SIZE_MAX;
            InlinePiece& p = add(node->tag == "br" ? InlinePiece::Kind::Br : InlinePiece::Kind::Wbr, node, st);
            p.wrap = join(parent);
            p.floats = before;
            return;
        }
        const bool line_aligned = st.vertical_align == VerticalAlign::Top || st.vertical_align == VerticalAlign::Bottom;
        if (line_aligned) valign = st.vertical_align;
        if (st.display != Display::Inline || is_atomic_inline(node)) {
            if (auto ib = layout_element(node, avail_w, containing_h, 0.0f, 0.0f, true)) {
                const float above = box_baseline(*ib, false);
                shift += baseline_shift(st, parent, above, ib->border_box.h + ib->mar_t + ib->mar_b - above);
                InlinePiece& p = add(InlinePiece::Kind::Box, node, st);
                p.wrap = join(parent);
                p.box = std::move(ib);
            }
            return;
        }

        float above = 0.0f, below = 0.0f;
        text_extent(st, above, below);
        shift += baseline_shift(st, parent, above, below);
        const bool boxed = needs_inline_box(st);
        const float start = start_edge(st, avail_w), end = end_edge(st, avail_w);
        std::vector<const Node*> chs;
        collect_flow_children(node, chs);
        // With text alone the places of the runs are enough
        const bool lasting = chs.empty() || !std::all_of(chs.begin(), chs.end(), [](const Node* ch) { return ch->is_text(); }), boxes = boxed || lasting;
        const bool edges = boxes || start != 0.0f || end != 0.0f || st.unicode_bidi != UnicodeBidi::Normal;
        std::shared_ptr<std::vector<PendingOof>> pending;
        if (edges) {
            InlinePiece& p = add(InlinePiece::Kind::Open, node, st);
            p.w = start;
            p.boxes = boxes;
            p.lasting = lasting;
            if (st.position != Position::Static) p.pending = pending = std::make_shared<std::vector<PendingOof>>();
        }
        const size_t seen = joint.seen;
        auto* saved = cur_pending_abs;
        if (pending) cur_pending_abs = pending.get();
        const float inner = boxed ? 1.0f : opacity * st.opacity;
        if (st.shown_before()) collect_pseudo(node, *st.shown_before(), st, false, out, avail_w, containing_h, shift, valign, inner);
        for (const Node* ch : chs) collect_inline_pieces(ch, out, avail_w, containing_h, shift, valign, inner);
        if (st.shown_after()) collect_pseudo(node, *st.shown_after(), st, true, out, avail_w, containing_h, shift, valign, inner);
        cur_pending_abs = saved;
        leave(parent, seen);
        if (edges) add(InlinePiece::Kind::Close, node, st).w = end;
    }

    // Replaced elements and controls are atomic even with display: inline
    static bool is_atomic_inline(const Node* n) {
        return n->is_element() && (is_img(n) || n->tag == "svg" || n->tag == "video" || n->tag == "canvas" || n->tag == "iframe" ||
                                   n->tag == "button" || n->tag == "input" || n->tag == "select" || n->tag == "textarea");
    }

    float measure_text_spaced(std::string_view text, const ComputedStyle& st) const {
        const float w = measure_text_fast(text, st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get());
        return st.spacing().any() ? std::max(0.0f, w + st.spacing().of(text)) : w;
    }
    // In a line with an order
    __attribute__((noinline)) float measure_text_spaced(std::string_view text, const ComputedStyle& st, TextFlow flow) const {
        if (flow.direction != TextDirection::Rtl && !flow.joins_before && !flow.joins_after) return measure_text_spaced(text, st);
        const float w = fonts.measure_text(text, st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get(), flow);
        return st.spacing().any() ? std::max(0.0f, w + st.spacing().of(text)) : w;
    }

    // word-break: keep-all has no break between letters, also not between those of Chinese and Japanese
    static bool between_letters(std::string_view t, size_t pos) {
        const auto letter = [](std::string_view c) {
            return word_at(c, 0).letters;
        };
        return pos > 0 && pos < t.size() && letter(t.substr(previous_grapheme(t, pos), pos - previous_grapheme(t, pos))) &&
               letter(t.substr(pos, next_grapheme(t, pos) - pos));
    }

    static bool breaks_at(const LineBreaks& breaks, size_t at, const ComputedStyle& st) {
        if (st.word_break == WordBreak::BreakAll && between_letters(breaks.text(), at)) return true;
        return breaks.has(at) && !(st.word_break == WordBreak::KeepAll && between_letters(breaks.text(), at)) &&
               !(st.hyphens == Hyphens::None && breaks.text().substr(0, at).ends_with("\xC2\xAD"));
    }

    // End of the token at i: a space, a preserved newline, or text without a break opportunity. t is at `base` in the text of the breaks.
    // `break_after`: there is one behind it, whether `st` lets lines wrap or not
    static size_t next_token(std::string_view t, size_t i, const ComputedStyle& st, bool& break_after, const LineBreaks& breaks, size_t base = 0) {
        const bool keep_nl = st.white_space != WhiteSpace::Normal && st.white_space != WhiteSpace::NoWrap, tabs = !collapses_spaces(st);
        size_t end = i + 1;
        if (st.white_space == WhiteSpace::Pre) {
            if (t[i] != '\n' && t[i] != '\t') end = std::min(t.find_first_of("\n\t", i), t.size());
        } else if (t[i] != ' ' && !(keep_nl && t[i] == '\n') && !(tabs && t[i] == '\t')) {
            if (st.white_space == WhiteSpace::NoWrap) {
                end = t.find_last_not_of(' ') + 1; // spaces at its ends can be at those of a line
            } else {
                const size_t space = base + std::min(t.find_first_of(tabs ? " \n\t" : keep_nl ? " \n" : " ", i), t.size());
                end = breaks.behind(base + i, space);
                while (end < space && !breaks_at(breaks, end, st)) end = breaks.behind(end, space);
                end -= base;
            }
        }
        break_after = (t[i] == '\t' && st.white_space == WhiteSpace::PreWrap) || breaks_at(breaks, base + end, st);
        return end;
    }

    static bool wraps(const ComputedStyle& st) { return st.white_space != WhiteSpace::NoWrap && st.white_space != WhiteSpace::Pre; }

    // CSS Text 3 5.1: can a line end between two texts where the characters allow it? A space follows the element that it is in, others
    // the innermost one around both. `inside`: behind the control character that isolates the next text (CSS Writing Modes 3 2.4.2)
    static bool wraps_between(const LineBreaks& breaks, size_t at, const ComputedStyle& before, bool around, bool inside) {
        const char c = breaks.text()[at - 1];
        return c == ' ' || c == '\t' ? wraps(before) : around && !inside;
    }

    float tab_width(const ComputedStyle& st, float from) const { return brwsr::tab_width(st, space_width(st), from); }

    // Kerning of the space and the letter that meet at `at`, which the widths of the tokens lack
    float space_kern(std::string_view text, size_t at, const ComputedStyle& st, TextDirection dir = TextDirection::Auto) const {
        if (at == 0 || at >= text.size() || st.font_size <= 0.0f) return 0.0f;
        const AsciiMetricsSnapshot& snap = get_font_snap(st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get());
        if (!snap.has_kern) return 0.0f;
        size_t from = at - 1;
        while (from > 0 && (static_cast<uint8_t>(text[from]) & 0xC0u) == 0x80u) --from;
        const char *p = text.data() + from, *q = text.data() + at, *const end = text.data() + text.size();
        const uint32_t a = utf8::take_wtf(p, end), b = utf8::take_wtf(q, end);
        if (a < 32u || b < 32u) return 0.0f;
        if (dir != TextDirection::Rtl && snap.fast_kern && snap.ascii_kern_fu && a < 128u && b < 128u) {
            const int16_t k = (*snap.ascii_kern_fu)[static_cast<size_t>(a - 32u) * 96u + static_cast<size_t>(b - 32u)];
            if (k != kMayJoin) return static_cast<float>(k) * snap.kern_scale;
        }
        return fonts.kerning(a, b, st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get(), {dir});
    }

    // Width of a line of text that begins `from` the edge, as the sum of the tokens that the line builder places
    float measure_words(std::string_view text, const ComputedStyle& st, float from = 0.0f) const {
        const float space_w = space_width(st);
        const LineBreaks breaks(text);
        float w = 0.0f;
        for (size_t i = 0; i < text.size();) {
            bool brk = false;
            const size_t end = next_token(text, i, st, brk, breaks);
            const std::string_view tok = text.substr(i, end - i);
            w += tok == " " ? space_w : tok == "\t" ? tab_width(st, from + w) : measure_text_spaced(tok, st);
            if (i > 0 && (tok == " ") != (text[i - 1] == ' ')) w += space_kern(text, i, st);
            i = end;
        }
        return w;
    }

    // Width of a text item, broken at preserved newlines only
    float text_item_width(const Node* n) const {
        const ComputedStyle& st = text_style(n); // not of the container when an element without a box is around it
        std::string t = !collapses_spaces(st) ? n->text : st.white_space == WhiteSpace::PreLine ? collapse_spaces_keep_newlines(n->text)
                                                                                               : trim(collapse_whitespace(n->text));
        t = apply_text_transform(std::move(t), st.text_transform);
        float w = 0.0f;
        for (size_t i = 0; i <= t.size();) {
            const size_t end = std::min(t.find('\n', i), t.size());
            w = std::max(w, measure_words(std::string_view(t).substr(i, end - i), st));
            i = end + 1;
        }
        return w;
    }

    // CSS Text 3 8.1: the indent counts in the width by content, its percentages are 0 there
    float content_indent(const Node* node) {
        const ComputedStyle& st = node->is_text() ? text_style(node) : style_of(node);
        return len(st.text_indent, 0.0f, st.font_size);
    }

    static bool is_input_button(const Node* node) {
        const std::string_view type = node->attr("type");
        return node->tag == "input" && (ascii_ieq(type, "submit") || ascii_ieq(type, "button") || ascii_ieq(type, "reset"));
    }

    static std::string button_label(const Node* node) {
        std::string label = node->get_control_value();
        if (label.empty() && !node->has_attr("value")) {
            if (ascii_ieq(node->attr("type"), "submit")) label = "Submit";
            else if (ascii_ieq(node->attr("type"), "reset")) label = "Reset";
        }
        return label;
    }

    // The label of an input button, on one line
    void layout_button_text(LayoutBox& box, const Node* node, float x, float y, float w) {
        LayoutBox block;
        ComputedStyle inner;
        for (ComputedStyle* to : {&block.style.edit(), &inner}) {
            inherit_style(*to, box.style);
            to->white_space = WhiteSpace::Pre;
        }
        block.style.edit().display = Display::Block;
        inner.content = button_label(node);
        inner.has_content = true;
        if (!inner.content.empty()) layout_inline_group(block, {{node, &inner}}, x, y, std::max(1.0f, w));
        for (InlineRun& run : block.inline_runs) {
            run.node = node;
            box.inline_runs.push_back(std::move(run));
        }
        box.content_box.h = line_height_of(box.style);
    }


    struct LineItem {
        InlinePiece::Kind kind = InlinePiece::Kind::Text;
        InlinePiece* piece = nullptr;
        InlineRun run;
        float w = 0.0f;
        float above = 0.0f, below = 0.0f; // the baseline of the item
        float space_w = 0.0f;
        bool dropped = false;
        bool tab = false;
        bool edge = true;     // Open, Close: the element begins or ends on this side, and does not go on elsewhere
        bool hanging = false; // spaces at the end of the line
        size_t at = 0;        // of the text in LineOrder::text
        size_t seq = 0;       // its place in the text of the line, if that has an order
        size_t added = 0;     // bytes of a hyphen or an ellipsis, which are not in the text
        bool cut = false;     // those of an ellipsis
        bool behind = false;  // an absolute box after content of its line
        bool right = false;   // or one between text from right to left
        bool is_text() const { return kind == InlinePiece::Kind::Text; }
        bool is_content() const { return kind == InlinePiece::Kind::Text || kind == InlinePiece::Kind::Box; }
    };
    struct BuiltLine {
        float lx = 0.0f, avail = 0.0f;
        float skip = 0.0f; // room above, to get past floats
        float clear = -1e9f; // a <br> ends the line below the floats
        float lead = 0.0f, tail = 0.0f; // edges that box-decoration-break: clone adds
        size_t part = 0;     // of LineOrder::parts
        std::vector<LineItem> items;
        float width() const { float w = 0.0f; for (const auto& it : items) w += it.w; return w; }
        bool has_content() const { return std::any_of(items.begin(), items.end(), [](const LineItem& it) { return it.is_content(); }); }
    };

    // How UAX 9 orders the lines of a group. Only for groups with something that goes from right to left
    struct LineOrder {
        struct Part { size_t from; utf8::Paragraph text; };     // up to a forced break
        struct Stretch { const InlinePiece* piece; size_t from, at; }; // where the text of a piece is from `from` on
        std::string text;            // with the control characters that unicode-bidi means (CSS Writing Modes 3 2.4.2)
        std::vector<Stretch> stretches;
        std::vector<Part> parts;
        std::vector<InlinePiece*> open; // elements that go on in the next line
        struct Word { size_t from, to; double before, after; }; // before, after: the widths of all words up to here
        std::vector<Word> words; // and other tokens, without a size

        void add_word(size_t from, size_t size, float w) {
            const double before = words.empty() ? 0.0 : words.back().after;
            words.push_back({from, from + size, before, before + w});
        }
        // Of whole words, below 0 for other parts
        float width(size_t from, size_t to) const {
            const auto last = std::lower_bound(words.begin(), words.end(), to, [](const Word& w, size_t at) { return w.to < at; });
            const auto first = std::lower_bound(words.begin(), words.end(), from, [](const Word& w, size_t at) { return w.from < at; });
            return first == words.end() || last == words.end() || first->from != from || last->to != to || last < first ? -1.0f : static_cast<float>(last->after - first->before);
        }
        TextFlow flow(size_t at, size_t size) const {
            const Part& p = *std::prev(std::upper_bound(parts.begin() + 1, parts.end(), at, [](size_t a, const Part& b) { return a < b.from; }));
            return text_flow(std::string_view(text).substr(p.from), at - p.from, at - p.from + size, (p.text.level(at - p.from) & 1u) != 0);
        }
        bool right(size_t part) const { return parts[std::min(part, parts.size() - 1)].text.base() != 0; }
    };

    static bool clones_edges(const InlinePiece& p) {
        const std::string* v = (p.boxes || p.kind == InlinePiece::Kind::Close) && !p.divided && p.style ? p.style->svg.find("box-decoration-break") : nullptr;
        return v && *v == "clone";
    }

    // Dashes, quotes, symbols and CJK do not change the order, all_left() is only the fast answer
    static bool may_turn(std::string_view text) {
        using utf8::Bidi;
        constexpr uint32_t kTurns = utf8::data::classes(Bidi::R, Bidi::AL, Bidi::AN, Bidi::RLE, Bidi::RLO, Bidi::RLI);
        if (utf8::data::all_left(text.data(), text.size())) return false;
        for (const char *p = text.data(), *const end = p + text.size(); p < end;) {
            if (static_cast<uint8_t>(*p) < 0xD6u) ++p;
            else if (kTurns >> static_cast<unsigned>(utf8::bidi(utf8::take_wtf(p, end))) & 1u) return true;
        }
        return false;
    }

    // Null if all of it goes from left to right. `plain`: the text is ASCII
    __attribute__((noinline)) static std::unique_ptr<LineOrder> line_order(const ComputedStyle& ps, const std::vector<InlinePiece>& pieces, const Divided* carried, bool plain) {
        using Kind = InlinePiece::Kind;
        const auto turned = [](const ComputedStyle& st) { return st.direction == Direction::Rtl; };
        if (!turned(ps) && !(carried && std::any_of(carried->carried.begin(), carried->carried.end(), [&](const DividedInline* d) { return turned(*d->open.style); })) &&
            std::none_of(pieces.begin(), pieces.end(), [&](const InlinePiece& p) { return turned(*p.style) || (!plain && p.kind == Kind::Text && may_turn(p.text)); }))
            return nullptr;
        struct Marks { std::string_view ltr, rtl, end; };
        static constexpr Marks kMarks[] = {{"", "", ""}, {"\u202A", "\u202B", "\u202C"}, {"\u2066", "\u2067", "\u2069"}, {"\u202D", "\u202E", "\u202C"},
                                           {"\u2066\u202D", "\u2067\u202E", "\u202C\u2069"}, {"\u2068", "\u2068", "\u2069"}};
        auto made = std::make_unique<LineOrder>();
        LineOrder& o = *made;
        std::vector<const ComputedStyle*> in; // the elements that are open
        if (ps.unicode_bidi == UnicodeBidi::Override || ps.unicode_bidi == UnicodeBidi::IsolateOverride) in.push_back(&ps);
        if (carried) for (DividedInline* d : carried->carried) {
            in.push_back(d->open.style);
            o.open.push_back(&d->open);
        }
        const auto marks = [](const ComputedStyle& st) -> const Marks& { return kMarks[static_cast<size_t>(st.unicode_bidi)]; };
        const auto begin = [&](const ComputedStyle& st) { o.text += turned(st) ? marks(st).rtl : marks(st).ltr; };
        std::vector<size_t> starts{0};
        for (const ComputedStyle* st : in) begin(*st);
        const auto forced_break = [&] {
            for (size_t i = in.size(); i-- > 0;) o.text += marks(*in[i]).end;
            o.text += '\n';
            starts.push_back(o.text.size());
            for (const ComputedStyle* st : in) begin(*st);
        };
        for (const InlinePiece& p : pieces) {
            if (p.kind == Kind::Close && !in.empty()) {
                o.stretches.push_back({&p, 0, o.text.size()});
                o.text += marks(*in.back()).end;
                in.pop_back();
                continue;
            }
            if (p.kind == Kind::Open) {
                in.push_back(p.style);
                begin(*p.style);
            }
            o.stretches.push_back({&p, 0, o.text.size()});
            if (p.kind == Kind::Box || p.kind == Kind::Oof) o.text += "\uFFFC";
            else if (p.kind == Kind::Br) forced_break();
            if (p.kind != Kind::Text) continue;
            const bool breaks = p.style->white_space != WhiteSpace::Normal && p.style->white_space != WhiteSpace::NoWrap;
            for (size_t i = 0; i < p.text.size();) {
                const size_t nl = breaks ? p.text.find('\n', i) : std::string::npos;
                o.text.append(p.text, i, nl == std::string::npos ? nl : nl - i);
                if (nl == std::string::npos) break;
                forced_break();
                i = nl + 1;
                o.stretches.push_back({&p, i, o.text.size()});
            }
        }
        const utf8::Direction base = ps.unicode_bidi == UnicodeBidi::Plaintext ? utf8::Direction::Auto : turned(ps) ? utf8::Direction::Right : utf8::Direction::Left;
        o.parts.reserve(starts.size());
        for (size_t i = 0; i < starts.size(); ++i) {
            const size_t to = i + 1 < starts.size() ? starts[i + 1] : o.text.size();
            o.parts.push_back({starts[i], utf8::Paragraph(std::string_view(o.text).substr(starts[i], to - starts[i]), base)});
        }
        return made;
    }

    // Puts the items of a line in the order in which they are seen. An element has several parts if other text is between them
    __attribute__((noinline)) void order_line(BuiltLine& bl, LineOrder& o, float containing_w) const {
        using Kind = InlinePiece::Kind;
        constexpr size_t kNone = SIZE_MAX;
        const LineOrder::Part& part = o.parts[std::min(bl.part, o.parts.size() - 1)];
        const bool base = part.text.base() != 0;
        struct Scope { InlinePiece* piece; size_t outer; bool starts, ends, used; size_t first, last; }; // an element on this line; first, last: in `seen`
        struct Seg { LineItem* item; size_t from, to, scope, run; bool hangs, end; };
        std::vector<Scope> scopes;
        std::vector<Seg> segs;
        size_t cur = kNone;
        for (InlinePiece* p : o.open) {
            scopes.push_back({p, cur, false, false, false, kNone, 0});
            cur = scopes.size() - 1;
        }
        const auto add = [&](LineItem* it, size_t from, size_t to, bool hangs = false, bool end = true) {
            segs.push_back({it, from, to, cur, 0, hangs, end});
            for (size_t s = cur; s != kNone && !scopes[s].used; s = scopes[s].outer) scopes[s].used = true;
        };
        LineItem* br = nullptr;
        for (LineItem& it : bl.items) {
            if (it.kind == Kind::Open) {
                scopes.push_back({it.piece, cur, true, false, false, kNone, 0});
                cur = scopes.size() - 1;
            } else if (it.kind == Kind::Close) {
                if (cur == kNone) continue;
                if (!scopes[cur].used) add(nullptr, 0, 0);
                scopes[cur].ends = true;
                cur = scopes[cur].outer;
            } else if (it.kind == Kind::Box || it.kind == Kind::Oof) {
                add(&it, it.at, it.at + 3);
            } else if (it.kind == Kind::Br) {
                br = &it;
            } else if (it.is_text()) {
                const size_t to = it.at + it.run.text.size() - it.added, n = it.run.hang > 0.0f ? hanging_spaces(it) : 0;
                if (to - n > it.at || n == 0) add(&it, it.at, to - n, false, n == 0);
                if (n > 0) add(&it, to - n, to, true);
            }
        }
        o.open.clear();
        if (cur != kNone && !scopes[cur].used) add(nullptr, 0, 0);
        for (size_t s = cur; s != kNone; s = scopes[s].outer) o.open.insert(o.open.begin(), scopes[s].piece);

        // The runs of the line, and the segments cut where the direction changes
        size_t lo = kNone, hi = 0;
        for (const Seg& g : segs) if (g.to > g.from) lo = std::min(lo, g.from), hi = std::max(hi, g.to);
        std::vector<utf8::Paragraph::Run> runs;
        if (lo < hi) part.text.line(lo - part.from, hi - part.from, [&](const utf8::Paragraph::Run& r) { runs.push_back(r); });
        if (runs.empty()) runs.push_back({0, 0, part.text.base()});
        std::vector<size_t> by_text(runs.size());
        for (size_t i = 0; i < runs.size(); ++i) by_text[i] = i;
        std::sort(by_text.begin(), by_text.end(), [&](size_t a, size_t b) { return runs[a].from < runs[b].from; });
        std::vector<Seg> cut;
        std::vector<std::pair<size_t, size_t>> of_run(runs.size()); // range of `cut`
        size_t k = 0;
        const auto push = [&](Seg g) {
            g.run = by_text[k];
            auto& range = of_run[g.run];
            if (range.first == range.second) range.first = cut.size();
            cut.push_back(g);
            range.second = cut.size();
        };
        for (Seg g : segs) {
            while (g.to > g.from) {
                while (k + 1 < by_text.size() && g.from - part.from >= runs[by_text[k]].to) ++k;
                const size_t end = k + 1 < by_text.size() ? std::min(g.to, runs[by_text[k]].to + part.from) : g.to;
                if (end == g.to) break;
                Seg first = g;
                first.to = end;
                first.end = false;
                push(first);
                g.from = end;
            }
            push(g);
        }
        std::vector<const Seg*> seen;
        seen.reserve(cut.size());
        for (size_t i = 0; i < runs.size(); ++i) {
            const auto [a, b] = of_run[i];
            for (size_t j = a; j < b; ++j) seen.push_back(&cut[runs[i].right() ? b - 1 - (j - a) : j]);
        }
        for (size_t i = 0; i < seen.size(); ++i)
            for (size_t s = seen[i]->scope; s != kNone; s = scopes[s].outer) {
                if (scopes[s].first == kNone) scopes[s].first = i;
                scopes[s].last = i;
            }

        std::vector<LineItem> out;
        std::vector<size_t> open, path;
        const auto edge = [&](size_t s, size_t i, bool left) {
            const Scope& e = scopes[s];
            const bool at_start = left == (e.piece->style->direction != Direction::Rtl);
            LineItem it;
            it.kind = left ? Kind::Open : Kind::Close;
            it.piece = e.piece;
            it.edge = i == (left ? e.first : e.last) && ((at_start ? e.starts : e.ends) || clones_edges(*e.piece));
            it.w = it.edge ? inline_edge(*e.piece->style, left, containing_w) : 0.0f;
            it.seq = kNone;
            const auto inside = [&](size_t at) {
                while (at != kNone && at != s) at = scopes[at].outer;
                return at == s;
            };
            for (size_t j = i; left && j < seen.size() && inside(seen[j]->scope); ++j) it.seq = std::min(it.seq, static_cast<size_t>(seen[j] - cut.data()));
            out.push_back(std::move(it));
        };
        LineItem dots;
        for (size_t i = 0; i < seen.size(); ++i) {
            const Seg& g = *seen[i];
            path.clear();
            for (size_t s = g.scope; s != kNone; s = scopes[s].outer) path.push_back(s);
            std::reverse(path.begin(), path.end());
            size_t same = 0;
            while (same < open.size() && same < path.size() && open[same] == path[same]) ++same;
            for (; open.size() > same; open.pop_back()) edge(open.back(), i - 1, false);
            for (; open.size() < path.size(); open.push_back(path[open.size()])) edge(path[open.size()], i, true);
            if (!g.item) continue;
            const LineItem& from = *g.item;
            if (!from.is_text()) {
                out.push_back(std::move(*g.item));
                out.back().seq = static_cast<size_t>(seen[i] - cut.data());
                out.back().right = runs[g.run].right();
                continue;
            }
            const bool right = runs[g.run].right(), apart = g.end && from.cut && right != base;
            const size_t added = g.end && !apart ? from.added : 0, whole = from.at + from.run.text.size() - from.added;
            LineItem it = from;
            it.hanging = g.hangs;
            it.seq = static_cast<size_t>(seen[i] - cut.data());
            if (!g.hangs) it.run.hang = 0.0f;
            it.run.text = from.run.text.substr(g.from - from.at, g.to - g.from);
            if (added) it.run.text.append(from.run.text, from.run.text.size() - added);
            it.run.flow = text_flow(std::string_view(o.text).substr(part.from), g.from - part.from, g.to - part.from, right);
            if (apart) {
                dots = it;
                dots.run.text = from.run.text.substr(from.run.text.size() - from.added);
                dots.run.flow = text_flow(dots.run.text, 0, dots.run.text.size(), base);
                dots.w = measure_run(dots.run.text, dots.run);
            }
            if (g.from != from.at || g.to != whole || apart) {
                const float known = from.added ? -1.0f : o.width(g.from, g.to), all = known < 0.0f ? -1.0f : o.width(from.at, whole);
                // The first word of a line has no kerning with the space before it
                it.w = known < 0.0f ? measure_run(it.run.text, it.run) : g.from == from.at && all >= 0.0f ? known + from.w - all : known;
            }
            out.push_back(std::move(it));
        }
        while (!open.empty()) {
            edge(open.back(), seen.size() - 1, false);
            open.pop_back();
        }
        if (dots.piece) out.insert(base ? out.begin() : out.end(), std::move(dots));
        if (br) out.insert(base ? out.begin() : out.end(), std::move(*br));
        bl.items = std::move(out);
        bl.lead = bl.tail = 0.0f;
    }

    // Text of one line that is not in a paragraph; from right to left it begins on the right side of its rectangle
    void set_line(InlineRun& run, Direction dir) const {
        run.flow = {dir == Direction::Rtl ? TextDirection::FromRight : TextDirection::FromLeft};
        if (dir != Direction::Rtl) return;
        const float w = measure_run(run.text, run);
        run.rect.x += run.rect.w - w;
        run.rect.w = w;
    }

    float measure_run(std::string_view text, const InlineRun& run) const { return brwsr::measure_run(text, run, fonts); }

    // Spaces that hang at the end of the text with white-space: pre-wrap
    static size_t hanging_spaces(const LineItem& it) {
        if (it.piece->style->white_space != WhiteSpace::PreWrap) return 0;
        const size_t last = it.run.text.find_last_not_of(' ');
        return it.run.text.size() - (last == std::string::npos ? 0 : last + 1);
    }

    // CSS Text 3 6.4: a run for each word with the space behind it, `left` spaces get more. Returns the width of them all
    float push_justified(const InlineRun& all, float more_space, std::ptrdiff_t& left, std::vector<InlineRun>& out) const {
        const std::string_view text = all.text;
        const size_t first = out.size();
        float x = all.rect.x, spaces = 0.0f;
        for (size_t i = 0; i < text.size();) {
            const size_t space = left > 0 ? text.find(' ', i) : std::string_view::npos, end = space == std::string_view::npos ? text.size() : space + 1;
            InlineRun run = all;
            run.text = text.substr(i, end - i);
            run.rect.x = x;
            if (space != std::string_view::npos) {
                const size_t letter = end < text.size() ? next_grapheme(text, end) - end : 0; // for the kerning with the space
                run.rect.w = measure_run(text.substr(i, end - i + letter), all) - (letter ? measure_run(text.substr(end, letter), all) : 0.0f) + more_space;
                spaces += more_space;
                --left;
            } else {
                run.rect.w = std::max(0.0f, all.rect.x + all.rect.w + spaces - x);
            }
            run.flow.joins_before = i == 0 && all.flow.joins_before;
            run.flow.joins_after = end == text.size() && all.flow.joins_after;
            x += run.rect.w;
            out.push_back(std::move(run));
            i = end;
        }
        if (all.flow.direction == TextDirection::Rtl) // the first word is on the right
            for (size_t i = first; i < out.size(); ++i) out[i].rect.x = 2.0f * all.rect.x + all.rect.w + spaces - out[i].rect.x - out[i].rect.w;
        return all.rect.w + spaces;
    }

    // Cuts a line that is too wide, or any line with `always`, and ends it with an ellipsis
    void ellipsize_line(BuiltLine& bl, bool always) const {
        auto& line = bl.items;
        if (!always && bl.width() <= bl.avail + kFitTolerance) return;
        const std::string ell = "\xE2\x80\xA6";
        std::vector<LineItem*> left; // content, from the end
        for (size_t i = line.size(); i-- > 0;) if (line[i].is_content()) left.push_back(&line[i]);
        for (size_t k = 0; k < left.size(); ++k) {
            LineItem& it = *left[k];
            const bool first = k + 1 == left.size();
            if (it.is_text()) {
                const float budget = bl.avail - (bl.width() - it.w) - measure_run(ell, it.run);
                std::vector<size_t> bounds;
                collect_clusters(it.run.text, bounds);
                size_t lo = 0, hi = bounds.empty() ? 0 : bounds.size() - 1;
                if (measure_run(it.run.text, it.run) <= budget) lo = hi;
                while (lo < hi) {
                    const size_t mid = lo + (hi - lo + 1) / 2;
                    if (measure_run(std::string_view(it.run.text.data(), bounds[mid]), it.run) <= budget) lo = mid;
                    else hi = mid - 1;
                }
                if (lo > 0 || first) {
                    it.run.text.resize(bounds.empty() ? 0 : bounds[lo]);
                    while (!it.run.text.empty() && it.run.text.back() == ' ') it.run.text.pop_back();
                    it.run.text += ell;
                    it.added = ell.size();
                    it.cut = true;
                    it.w = measure_run(it.run.text, it.run);
                    break;
                }
            } else if (first) {
                break;
            }
            it.dropped = true;
            it.w = 0.0f;
            for (LineItem* e = &it + 1; e <= &line.back() && !e->is_content(); ++e) e->w = 0.0f;
        }
        line.erase(std::remove_if(line.begin(), line.end(), [](const LineItem& it) { return it.dropped; }), line.end());
    }

    // Forgets the absolute boxes in a box that is not shown
    static void drop_pending(const LayoutBox& b, std::vector<PendingOof>& list) {
        list.erase(std::remove_if(list.begin(), list.end(), [&](const PendingOof& o) { return o.parent_box == &b; }), list.end());
        for (const auto& ch : b.children) if (ch) drop_pending(*ch, list);
    }

    // Where the last line of a group begins, and how much of it is taken
    struct LineEnd {
        float y = 0.0f, h = 0.0f, used = 0.0f;
        bool content = false;
    };

    uint8_t line_trim = 0; // for the next block or group of lines: text-box-trim of the boxes around it

    // What text-box-edge takes off a line above or below its baseline
    float trimmed(const ComputedStyle& st, float extent, bool over) const {
        using Line = TextBoxEdge::Line;
        const FontMetrics m = metrics_of(st);
        if (!over) return extent - (st.text_box_edge.under == Line::Alphabetic ? 0.0f : m.descent);
        return extent - (st.text_box_edge.over == Line::Cap ? m.cap : st.text_box_edge.over == Line::Ex ? m.ex : m.ascent);
    }

    struct Put { LayoutBox* into; bool box; size_t seq, at, n; }; // runs or boxes of a line: where they are, and where in the text

    // Lines are laid out as they are seen, boxes keep their content as it is read
    __attribute__((noinline)) static void restore_text_order(std::vector<Put>& puts) {
        const auto in_text_order = [&](auto& list, auto from, auto to) { // offsets in the text are found by going through it
            std::remove_reference_t<decltype(list)> sorted;
            const size_t begin = from->at;
            std::sort(from, to, [](const Put& a, const Put& b) { return a.seq < b.seq; });
            for (auto p = from; p != to; ++p) for (size_t i = 0; i < p->n; ++i) sorted.push_back(std::move(list[p->at + i]));
            std::move(sorted.begin(), sorted.end(), list.begin() + static_cast<std::ptrdiff_t>(begin));
        };
        std::sort(puts.begin(), puts.end(), [](const Put& a, const Put& b) {
            return a.into != b.into ? std::less<LayoutBox*>()(a.into, b.into) : a.box != b.box ? b.box : a.at < b.at;
        });
        for (auto a = puts.begin(); a != puts.end();) {
            const auto b = std::find_if(a, puts.end(), [&](const Put& p) { return p.into != a->into || p.box != a->box; });
            if (b - a > 1) {
                if (a->box) in_text_order(a->into->children, a, b);
                else in_text_order(a->into->inline_runs, a, b);
            }
            a = b;
        }
    }

    // `earlier` keeps what calls with `end_of` have collected; those lay out nothing yet
    float layout_inline_group(LayoutBox& parent, const std::vector<InlineNode>& nodes,
                              float start_x, float start_y, float avail_w, float containing_h = -1.0f,
                              const FloatList* floats = nullptr,
                              float box_left = 0.0f, float box_right = 0.0f,
                              std::vector<InlinePiece>* earlier = nullptr, LineEnd* end_of = nullptr,
                              const Divided* carried = nullptr) {
        using Kind = InlinePiece::Kind;
        const uint8_t trim = std::exchange(line_trim, 0);
        const ComputedStyle& ps = parent.style;
        const float containing_w = box_right > box_left ? box_right - box_left : avail_w; // floats make only the lines shorter
        std::vector<InlinePiece> own;
        std::vector<InlinePiece>& pieces = earlier ? *earlier : own;
        const InlineNode* const head = nodes.empty() ? nullptr : &nodes.front();
        const Joint outside = std::exchange(joint, {head && head->in && head->edge != InlineNode::Edge::Open ? head->in->open.style : &ps});
        for (const InlineNode& n : nodes) {
            const DividedInline* d = n.in;
            if (n.edge != InlineNode::Edge::None) {
                if (n.edge == InlineNode::Edge::Close && joint.around == d->open.style) joint.around = d->outer ? d->outer->open.style : &ps;
                InlinePiece e;
                const bool opens = n.edge == InlineNode::Edge::Open;
                e.kind = opens ? Kind::Open : Kind::Close;
                e.node = d->open.node;
                e.style = d->open.style;
                e.shift = d->open.shift;
                e.valign = d->open.valign;
                e.w = opens ? d->open.w : d->end;
                if (opens) e.pending = d->open.pending, e.divided = n.in, e.boxes = e.lasting = true;
                pieces.push_back(std::move(e));
                continue;
            }
            const float shift = d ? d->open.shift : 0.0f, opacity = d ? d->opacity : 1.0f;
            const VerticalAlign valign = d ? d->open.valign : VerticalAlign::Baseline;
            const ComputedStyle& around = d ? *d->open.style : ps;
            auto* const saved = cur_pending_abs;
            while (d && !d->open.pending) d = d->outer;
            if (d) cur_pending_abs = d->open.pending.get();
            if (n.pseudo) collect_pseudo(n.node, *n.pseudo, around, n.pseudo == around.shown_after().get(), pieces, containing_w, containing_h, shift, valign, opacity);
            else collect_inline_pieces(n.node, pieces, containing_w, containing_h, shift, valign, opacity);
            cur_pending_abs = saved;
        }
        joint = outside;
        const bool visible = std::any_of(pieces.begin(), pieces.end(), [&](const InlinePiece& p) {
            return p.kind == Kind::Box || p.kind == Kind::Br || (p.kind == Kind::Open && p.w != 0.0f) || (p.kind == Kind::Close && p.w != 0.0f) ||
                   (p.kind == Kind::Text && (!collapses_spaces(*p.style) || !trim_view(p.text).empty()));
        });
        if (visible && !end_of && carried) for (size_t i = carried->open.size(); i-- > 0;) end_block_part(*carried->open[i], containing_w, containing_h);

        const bool use_floats = floats && !floats->empty() && box_right > box_left;
        auto line_bounds_at = [&](float y, float& lx, float& lw, float h = 0.0f) {
            float l = start_x, r = start_x + avail_w;
            if (use_floats) {
                l = box_left;
                r = box_right;
                floats->narrow(y, l, r, h);
            }
            lx = l;
            lw = std::max(0.0f, r - l);
        };

        const bool plain = std::all_of(pieces.begin(), pieces.end(), [](const InlinePiece& p) { return p.kind != Kind::Text || is_ascii(p.text); });
        const std::unique_ptr<LineOrder> order = end_of ? nullptr : line_order(ps, pieces, carried, plain);
        const float indent = len(ps.text_indent, containing_w, ps.font_size);
        const float strut_h = line_height_of(ps);
        float strut_up = 0.0f, strut_down = 0.0f;
        text_extent(ps, strut_up, strut_down);
        const bool quirks = parent.node && parent.node->owner_doc && parent.node->owner_doc->quirks && ps.display != Display::ListItem;
        float cur_y = start_y, cur_x = 0.0f;
        std::vector<BuiltLine> lines(1);
        line_bounds_at(cur_y, lines[0].lx, lines[0].avail);
        const float indent_left = order && order->right(0) ? 0.0f : indent;
        if (indent > -500.0f) {
            lines[0].lx += indent_left;
            lines[0].avail -= indent;
        }
        bool content = false; // on the line so far
        auto line_height = [&]() {
            float h = strut_h, up = -1e9f, down = -1e9f;
            bool text = !quirks;
            for (const auto& it : lines.back().items) {
                if (!it.is_content()) continue;
                text = text || it.is_text();
                h = std::max(h, it.above + it.below);
                if (it.piece->valign != VerticalAlign::Baseline) continue;
                up = std::max(up, it.above + it.piece->shift);
                down = std::max(down, it.below - it.piece->shift);
            }
            return std::max(h, text ? std::max(up, strut_up) + std::max(down, strut_down) : up + down);
        };
        // box-decoration-break: clone: the open elements with edges of their own on each line, and the room for their ends
        struct Clone { const InlinePiece* piece; float left, right; };
        std::vector<Clone> clones;
        float kept = 0.0f;
        auto flush_line = [&]() {
            cur_y += line_height();
            BuiltLine nl;
            lines.back().tail = kept;
            nl.part = lines.back().part;
            for (const Clone& c : clones) nl.lead += c.left;
            line_bounds_at(cur_y, nl.lx, nl.avail);
            lines.push_back(std::move(nl));
            cur_x = lines.back().lead;
            content = false;
        };
        auto place = [&](InlinePiece& p, float w) -> LineItem& {
            LineItem it;
            it.kind = p.kind;
            it.piece = &p;
            it.w = w;
            lines.back().items.push_back(std::move(it));
            cur_x += w;
            if (p.kind == Kind::Open && clones_edges(p)) {
                clones.push_back({&p, p.w, end_edge(*p.style, containing_w)});
                kept += clones.back().right;
            } else if (p.kind == Kind::Close && !clones.empty() && clones.back().piece->node == p.node && clones.back().piece->style == p.style) {
                kept -= clones.back().right;
                clones.pop_back();
            }
            return lines.back().items.back();
        };
        auto place_text = [&](InlinePiece& p, std::string_view word, float w, float space_w, size_t at, bool tab = false) {
            const ComputedStyle& st = *p.style;
            content = true;
            if (!lines.back().items.empty()) {
                LineItem& prev = lines.back().items.back();
                if (!tab && !prev.tab && prev.is_text() && (!order || prev.at + prev.run.text.size() == at) && prev.piece->style == p.style && prev.piece->shift == p.shift && prev.piece->valign == p.valign && prev.piece->opacity == p.opacity) {
                    prev.run.text.append(word);
                    add_text_extent(word, st, prev.above, prev.below);
                    prev.w += w;
                    prev.space_w = space_w;
                    cur_x += w;
                    return;
                }
            }
            LineItem& it = place(p, w);
            it.space_w = space_w;
            it.tab = tab;
            it.at = at;
            text_extent(st, it.above, it.below);
            add_text_extent(word, st, it.above, it.below);
            InlineRun& run = it.run;
            const FontMetrics m = metrics_of(st);
            run.node = p.node;
            run.slotted = p.slotted;
            run.text.assign(word);
            run.text_h = std::round(m.ascent) + std::round(m.descent);
            run.color = st.color;
            run.ink = st.text_ink;
            run.opacity = p.opacity;
            run.font_size = st.font_size;
            run.font_weight = st.font_weight;
            run.font_italic = st.font_italic;
            run.font_family = st.font_family;
            run.font_families = st.font_families;
            run.letter_spacing = st.letter_spacing;
            run.word_spacing = st.word_spacing;
            run.lines = lines_of(p.node, p.pseudo);
            run.visible = st.visible;
        };

        const auto soft_hyphen = [](std::string_view word) { return word.ends_with("\xC2\xAD"); };
        // A line that ends at a soft hyphen shows it
        const auto wrap_line = [&]() {
            auto& items = lines.back().items;
            const auto last = std::find_if(items.rbegin(), items.rend(), [](const LineItem& it) { return it.is_content(); });
            if (last != items.rend() && last->is_text() && soft_hyphen(last->run.text)) {
                last->run.text += last->piece->style->shown_hyphen();
                last->added = last->piece->style->shown_hyphen().size();
                last->w += measure_text_spaced(last->piece->style->shown_hyphen(), *last->piece->style);
            }
            flush_line();
        };

        struct Tok {
            InlinePiece* piece;
            std::string_view word;
            float w = 0.0f, space_w = 0.0f, lead = 0.0f; // lead: of w, the kerning with the space before
            bool break_before = false, space = false, newline = false, tab = false;
            bool free = false; // an absolute box where the line can end
        };
        std::vector<Tok> toks;
        // Words go on through inline elements, so the breaks are those of the whole text. A box is a control character there
        const auto text_of = [](const InlinePiece& p) {
            return p.kind == Kind::Text ? std::string_view(p.text) : std::string_view(p.kind == Kind::Box ? "\x01" : p.kind == Kind::Br ? "\n" : "");
        };
        std::string_view whole;
        std::string joined;
        for (const InlinePiece& p : pieces) {
            const std::string_view text = text_of(p);
            if (text.empty()) continue;
            if (!whole.empty() && joined.empty()) joined = whole;
            if (whole.empty()) whole = text;
            else joined += text;
        }
        const LineBreaks breaks(joined.empty() ? whole : std::string_view(joined));
        // Between two texts or boxes the line can end before the first element that only the next one is in
        const ComputedStyle* text_before = nullptr; // of the last text
        bool after = false, at_box = false, must = false, inside = false; // a break is there; a box is there; whatever is around; as in wraps_between()
        std::vector<size_t> opened;
        const auto put = [&](Tok t, bool can) {
            (opened.empty() ? t : toks[opened.front()]).break_before = can;
            opened.clear();
            toks.push_back(t);
        };
        size_t base = 0, stretch = 0;
        const auto place_in_order = [&](const InlinePiece& p, size_t i) {
            const auto& all = order->stretches;
            while (stretch < all.size() && all[stretch].piece != &p) ++stretch;
            while (stretch + 1 < all.size() && all[stretch + 1].piece == &p && all[stretch + 1].from <= i) ++stretch;
            return stretch < all.size() ? all[stretch].at + (i - all[stretch].from) : order->text.size();
        };
        for (InlinePiece& p : pieces) {
            if (p.kind == Kind::Text) {
                const ComputedStyle& st = *p.style;
                const float space_w = space_width(st);
                for (size_t i = 0; i < p.text.size();) {
                    const bool can = must || (i > 0 ? after && wraps(st) : at_box ? p.wrap : text_before && after && wraps_between(breaks, base, *text_before, p.wrap, inside));
                    const size_t end = next_token(p.text, i, st, after, breaks, base);
                    Tok t{&p, std::string_view(p.text).substr(i, end - i)};
                    const size_t at = order ? place_in_order(p, i) : 0;
                    t.tab = t.word == "\t" && !collapses_spaces(st);
                    t.space = t.word == " " || t.tab;
                    t.newline = t.word == "\n" && st.white_space != WhiteSpace::Normal && st.white_space != WhiteSpace::NoWrap;
                    t.space_w = space_w;
                    const TextFlow flow = order ? order->flow(at, t.word.size()) : TextFlow{};
                    t.w = t.newline || t.tab ? 0.0f : t.space ? space_w : order ? measure_text_spaced(t.word, st, flow) : measure_text_spaced(t.word, st);
                    if (i > 0 && !t.newline && !t.tab && t.space != (p.text[i - 1] == ' ')) {
                        t.lead = space_kern(p.text, i, st, flow.direction);
                        t.w += t.lead;
                        if (t.space) t.space_w = t.w, t.lead = 0.0f;
                    }
                    if (order) order->add_word(at, t.word.size(), t.w);
                    must = t.newline;
                    put(t, can || t.newline);
                    i = end;
                }
                text_before = &st;
                at_box = inside = false;
                base += p.text.size();
                continue;
            }
            base += text_of(p).size();
            Tok t{&p, {}};
            if (order) order->add_word(p.kind == Kind::Box || p.kind == Kind::Oof ? place_in_order(p, 0) : order->words.empty() ? 0 : order->words.back().to, 0, 0.0f);
            t.newline = p.kind == Kind::Br;
            t.w = p.kind == Kind::Box ? p.box->border_box.w + p.box->mar_l + p.box->mar_r : p.w;
            if (p.kind == Kind::Box || t.newline) {
                put(t, must || t.newline || p.wrap);
                at_box = !t.newline;
                must = t.newline;
                inside = false;
                continue;
            }
            if (p.kind == Kind::Open) {
                opened.push_back(toks.size());
                inside = inside || p.style->unicode_bidi != UnicodeBidi::Normal;
            } else if (p.kind == Kind::Close) {
                if (!opened.empty()) opened.pop_back();
                inside = false;
            } else if (p.kind == Kind::Wbr) {
                opened.clear();
                must = true;
            } else if (p.kind == Kind::Oof && opened.empty()) {
                t.free = must || (at_box ? wraps(ps) : text_before && (after || (!toks.empty() && toks.back().space)) && wraps(*text_before)); // the end of all text is no break
            }
            toks.push_back(t);
        }

        // Tokens up to the next break opportunity stay together
        struct Unit { size_t end; float w, fit_w; }; // spaces at the end hang
        const auto more_follows = [&](size_t at) {
            while (at < toks.size() && !toks[at].newline && (toks[at].space || (toks[at].piece->kind != Kind::Text && toks[at].piece->kind != Kind::Box))) ++at;
            return at < toks.size() && !toks[at].newline;
        };
        const auto newline_follows = [&](size_t at) { // and nothing else before it
            while (at < toks.size() && !toks[at].newline && toks[at].piece->kind != Kind::Text && toks[at].piece->kind != Kind::Box) ++at;
            return at < toks.size() && toks[at].newline;
        };
        const auto unit_at = [&](size_t at) {
            Unit u{at, 0.0f, 0.0f};
            float ends = 0.0f; // of clones that go on behind it, less those that end in it
            float hang = 0.0f, words = 0.0f; // of spaces in front of ends of elements, and of what is before them
            do {
                const Tok& t = toks[u.end];
                if (t.space && hang == 0.0f) words = u.fit_w;
                if (t.piece->kind == Kind::Open && clones_edges(*t.piece)) ends += end_edge(*t.piece->style, containing_w);
                else if (t.piece->kind == Kind::Close && clones_edges(*t.piece)) ends -= t.w;
                u.w += t.w;
                if (t.space) hang += t.w;
                else if (t.piece->kind != Kind::Close) hang = 0.0f;
                if (!t.space && t.w != 0.0f) u.fit_w = u.w - hang;
                ++u.end;
            } while (u.end < toks.size() && !toks[u.end].break_before);
            // The line may end at the space if more comes, the ends of the elements behind it go with it
            if (hang > 0.0f && more_follows(u.end)) u.fit_w = words;
            if (const Tok& last = toks[u.end - 1]; u.end < toks.size() && soft_hyphen(last.word)) u.fit_w += measure_text_spaced(last.piece->style->shown_hyphen(), *last.piece->style);
            if (u.fit_w > 0.0f) u.fit_w += ends;
            return u;
        };

        // What a line with these tokens has at least
        const auto unit_height = [&](size_t from, size_t to) {
            float h = strut_h;
            for (const Tok* t = &toks[from]; t != toks.data() + to; ++t) {
                if (t->piece->kind == Kind::Box) h = std::max(h, t->piece->box->border_box.h + t->piece->box->mar_t + t->piece->box->mar_b);
                else if (t->piece->kind == Kind::Text) h = std::max(h, line_height_of(*t->piece->style));
            }
            return h;
        };
        const auto bounds_of_line = [&](float h, float& lx, float& lw) {
            line_bounds_at(cur_y, lx, lw, h);
            if (lines.size() > 1 || indent <= -500.0f) return;
            lx += indent_left;
            lw -= indent;
        };

        std::vector<size_t> balanced; // the tokens that begin a line
        size_t text_end = toks.size();
        while (text_end > 0 && (toks[text_end - 1].newline || toks[text_end - 1].space || toks[text_end - 1].piece->kind == Kind::Close)) --text_end;
        if (ps.text_balance && visible && !end_of && !use_floats && ps.used_line_clamp() <= 0 && std::none_of(toks.begin(), toks.begin() + static_cast<std::ptrdiff_t>(text_end), [](const Tok& t) { return t.newline; })) {
            std::vector<BreakUnit> units;
            for (size_t at = 0; at < text_end;) {
                const Unit u = unit_at(at);
                units.push_back({at, u.w, u.fit_w});
                at = u.end;
            }
            balanced = balance_lines(units, lines[0].avail, avail_w);
        }

        for (size_t ti = 0; visible && ti < toks.size();) {
            if (toks[ti].newline) {
                place(*toks[ti].piece, 0.0f).kind = Kind::Br;
                if (floats) lines.back().clear = floats->lowest_bottom(toks[ti].piece->style->clear_mode, toks[ti].piece->floats);
                const float clear = lines.back().clear;
                flush_line();
                ++lines.back().part;
                if (clear > cur_y) {
                    cur_y = clear;
                    bounds_of_line(line_height(), lines.back().lx, lines.back().avail);
                }
                ++ti;
                continue;
            }
            const Unit unit = unit_at(ti);
            const Tok& first = toks[ti];
            const bool collapsible = first.space && collapses_spaces(*first.piece->style);
            const bool breaks_all = first.piece->kind == Kind::Text && !first.space && first.piece->style->word_break == WordBreak::BreakAll;
            const bool begins = std::binary_search(balanced.begin(), balanced.end(), ti);
            const float unit_h = use_floats && !collapsible ? unit_height(ti, unit.end) : 0.0f;
            bool fits = cur_x + unit.fit_w <= lines.back().avail - kept + kFitTolerance;
            if (fits && content && unit_h > 0.0f) { // a higher line may be beside more floats
                float lx = 0.0f, lw = 0.0f;
                bounds_of_line(std::max(unit_h, line_height()), lx, lw);
                fits = cur_x + unit.fit_w <= lw - kept + kFitTolerance;
                if (fits || breaks_all) lines.back().lx = lx, lines.back().avail = lw;
            }
            if (content && !collapsible && !breaks_all && (begins || (unit.fit_w > 0.0f && !fits))) wrap_line();
            // CSS 2.1 9.5: a line that is too short beside a float moves down
            while (unit_h > 0.0f && !content) {
                bounds_of_line(unit_h, lines.back().lx, lines.back().avail);
                if (unit.fit_w <= lines.back().avail + kFitTolerance) break;
                const float next = floats->next_bottom(cur_y, true, unit_h);
                if (next >= 1e9f) break;
                lines.back().skip += next - cur_y;
                cur_y = next;
            }
            for (; ti < unit.end; ++ti) {
                const Tok& t = toks[ti];
                InlinePiece& p = *t.piece;
                if (p.kind == Kind::Box) {
                    LineItem& it = place(p, t.w);
                    if (order) it.at = order->words[ti].from;
                    it.above = box_baseline(*p.box, p.pseudo != nullptr);
                    it.below = p.box->border_box.h + p.box->mar_t + p.box->mar_b - it.above;
                    content = true;
                    continue;
                }
                if (p.kind != Kind::Text) {
                    // A line that is too long already ends before an absolute box, if it can
                    if (t.free && content && cur_x > lines.back().avail - kept + kFitTolerance && !(toks[ti - 1].space && newline_follows(ti))) wrap_line();
                    LineItem& it = place(p, t.w);
                    it.behind = content;
                    if (order) it.at = order->words[ti].from;
                    continue;
                }
                const ComputedStyle& st = *p.style;
                const size_t at = order ? order->words[ti].from : 0;
                if (t.tab) { // drawn as a space, so that nothing of it is seen
                    const BuiltLine& l = lines.back();
                    const bool right = order && order->right(l.part);
                    const float w = tab_width(st, cur_x + (right ? parent.content_box.x + parent.content_box.w - l.lx - l.avail : l.lx - parent.content_box.x));
                    place_text(p, " ", w, w, at, true);
                    continue;
                }
                if (!content && t.space && collapses_spaces(st)) continue;
                const bool wrap = st.white_space != WhiteSpace::NoWrap && st.white_space != WhiteSpace::Pre;
                const float full = lines.back().avail - kept + kFitTolerance;
                if (!wrap || t.space || (st.word_break < WordBreak::BreakAll && st.overflow_wrap == OverflowWrap::Normal) ||
                    (st.word_break == WordBreak::BreakAll ? cur_x + t.w <= full : t.w <= full)) {
                    place_text(p, t.word, content ? t.w : t.w - t.lead, t.space_w, at);
                    continue;
                }
                // word-break: break-all, overflow-wrap: as many characters as fit
                std::vector<size_t> bounds;
                collect_clusters(t.word, bounds);
                const auto measure = [&](size_t from, size_t to) { return measure_text_spaced(t.word.substr(from, to - from), st, order ? order->flow(at + from, to - from) : TextFlow{}); };
                for (size_t i = 0; i + 1 < bounds.size();) {
                    const float room = lines.back().avail - kept - cur_x + kFitTolerance;
                    size_t lo = i, hi = bounds.size() - 1;
                    while (lo < hi) {
                        const size_t mid = lo + (hi - lo + 1) / 2;
                        if (measure(bounds[i], bounds[mid]) <= room) lo = mid;
                        else hi = mid - 1;
                    }
                    if (lo == i) {
                        if (content) { flush_line(); continue; }
                        lo = i + 1;
                    }
                    const std::string_view part = t.word.substr(bounds[i], bounds[lo] - bounds[i]);
                    place_text(p, part, measure(bounds[i], bounds[lo]), t.space_w, at + bounds[i]);
                    i = lo;
                    if (i + 1 < bounds.size()) flush_line();
                }
            }
        }
        if (end_of) {
            *end_of = {cur_y, line_height(), cur_x, content};
            const auto& items = lines.back().items;
            const auto text = std::find_if(items.rbegin(), items.rend(), [](const LineItem& it) { return it.is_content(); });
            if (text != items.rend() && text->is_text() && text->run.text.back() == ' ' && collapses_spaces(*text->piece->style)) end_of->used -= text->space_w;
            return 0.0f;
        }
        if (!visible) for (Tok& t : toks) if (t.piece->kind != Kind::Text) place(*t.piece, 0.0f);

        // A space at the end of a line hangs
        for (BuiltLine& bl : lines) {
            for (size_t i = bl.items.size(); i-- > 0;) {
                LineItem& it = bl.items[i];
                if (it.kind == Kind::Box) break;
                if (!it.is_text()) continue;
                if (it.run.text.back() == ' ' && collapses_spaces(*it.piece->style)) {
                    it.w = std::max(0.0f, it.w - it.space_w);
                    it.run.text.pop_back();
                    if (it.run.text.empty()) bl.items.erase(bl.items.begin() + static_cast<std::ptrdiff_t>(i));
                }
                break;
            }
        }
        if (lines.size() > 1 && !lines.back().has_content() && lines[lines.size() - 2].items.size() && lines[lines.size() - 2].items.back().kind == Kind::Br) {
            auto& rest = lines.back().items; // a <br> at the end makes no line of its own
            auto& prev = lines[lines.size() - 2].items;
            std::move(rest.begin(), rest.end(), std::back_inserter(prev));
            lines.pop_back();
        }
        LineClamp* const clamp = cur_clamp && cur_clamp->left > 0 && visible ? cur_clamp : nullptr;
        const size_t clamp_line = clamp ? static_cast<size_t>(clamp->left) : 0;
        if (clamp) {
            if (lines.size() > clamp_line) ellipsize_line(lines[clamp_line - 1], true);
            clamp->left = std::max(0, clamp->left - static_cast<int>(lines.size()));
        } else if (ps.used_line_clamp() > 0 && lines.size() > static_cast<size_t>(ps.line_clamp)) {
            lines.resize(static_cast<size_t>(ps.line_clamp));
            ellipsize_line(lines.back(), true);
        }

        // Inline elements that are open, with their box on the current line; none goes on between lines with an order
        struct OpenBox { InlinePiece* piece; LayoutBox* box; float x; };
        std::vector<OpenBox> open;
        if (carried && !order) for (DividedInline* d : carried->carried) open.push_back({&d->open, nullptr, 0.0f});
        struct Contained { InlinePiece* piece; LayoutBox* last; Rect from, to; bool many; }; // padding boxes on the first and the last line
        std::vector<Contained> contained;
        float y = start_y;
        for (BuiltLine& bl : lines) {
            auto& line = bl.items;
            y += bl.skip;
            if (ps.text_ellipsis && ps.overflow_x != Overflow::Visible) ellipsize_line(bl, false);
            const bool rtl = order && order->right(bl.part);
            float hang = 0.0f;
            size_t hanging = 0;
            for (size_t i = line.size(); i-- > 0;) {
                if (line[i].kind == Kind::Box) break;
                if (!line[i].is_text()) continue;
                const size_t n = hanging_spaces(line[i]);
                hang += line[i].run.hang = static_cast<float>(n) * line[i].space_w;
                hanging += n;
                if (n < line[i].run.text.size()) break;
            }
            if (order) order_line(bl, *order, containing_w);

            float above = 0.0f, below = 0.0f, line_w = bl.lead + bl.tail;
            const bool any = visible && (bl.has_content() || std::any_of(line.begin(), line.end(), [](const LineItem& it) { return it.kind == Kind::Br || it.w != 0.0f; }));
            const bool text = std::any_of(line.begin(), line.end(), [](const LineItem& it) { return it.is_text() || it.kind == Kind::Br; });
            if (any && (!quirks || text)) text_extent(ps, above, below);
            bool measured = any && (!quirks || text);
            for (const auto& it : line) {
                line_w += it.w;
                if (!it.is_content() || it.piece->valign != VerticalAlign::Baseline) continue;
                above = measured ? std::max(above, it.above + it.piece->shift) : it.above + it.piece->shift;
                below = measured ? std::max(below, it.below - it.piece->shift) : it.below - it.piece->shift;
                measured = true;
            }
            for (const auto& it : line) {
                if (!it.is_content() || it.piece->valign == VerticalAlign::Baseline) continue;
                const float more = it.above + it.below - (above + below);
                if (more > 0.0f) (it.piece->valign == VerticalAlign::Top ? below : above) += more;
            }
            const float line_h = std::max(0.0f, above + below);
            if (!any) text_extent(ps, above, below); // for empty boxes
            if (any && (trim & kTrimStart) && &bl == &lines.front()) y -= trimmed(ps, above, true);
            const float base = y + above;
            if (any) parent.baselines.add(base - parent.content_box.y);

            float x = bl.lx, more_space = 0.0f; // for each space of justified text
            const bool last = &bl == &lines.back() || std::any_of(line.begin(), line.end(), [](const LineItem& it) { return it.kind == Kind::Br; });
            TextAlign align = last && ps.text_align_last != TextAlign::Auto ? ps.text_align_last : ps.text_align;
            if (last && align == TextAlign::Justify && ps.text_align_last == TextAlign::Auto) align = TextAlign::Start;
            const Direction dir = ps.unicode_bidi != UnicodeBidi::Plaintext ? ps.direction : rtl ? Direction::Rtl : Direction::Ltr;
            align = used_text_align(align, dir);
            std::ptrdiff_t spaces = 0;
            const float hung = last ? std::clamp(line_w - bl.avail, 0.0f, hang) : hang; // before a forced break only what does not fit
            line_w -= hung;
            if (align == TextAlign::Justify && line_w < bl.avail) {
                for (const auto& it : line) if (it.is_text() && !it.hanging && it.piece->style->white_space != WhiteSpace::Pre) spaces += std::count(it.run.text.begin(), it.run.text.end(), ' ');
                if (!order) spaces -= static_cast<std::ptrdiff_t>(hanging);
                if (spaces > 0) more_space = (bl.avail - line_w) / static_cast<float>(spaces);
                else align = used_text_align(TextAlign::Start, dir);
            }
            if (align == TextAlign::Center && line_w < bl.avail) x += (bl.avail - line_w) * 0.5f;
            else if ((align == TextAlign::Right && line_w < bl.avail) || (rtl && line_w > bl.avail)) x += bl.avail - line_w; // CSS Text 3 6.1: it overflows at its end
            if (rtl) x -= hung;

            std::vector<std::pair<InlinePiece*, LayoutBox*>> placed; // the boxes of this line, if it has an order
            std::vector<Put> puts; // and what came into its boxes
            auto open_box = [&](OpenBox& o, bool first, size_t seq = 0) {
                const ComputedStyle& st = *o.piece->style;
                LayoutBox& into = open_parent(open, &o, parent);
                auto b = std::make_unique<LayoutBox>();
                const FontMetrics m = metrics_of(st);
                b->node = o.piece->node;
                b->style = st;
                ComputedStyle& own = b->style.edit();
                own.margin = {};
                b->dom_order = o.piece->after ? end_order_of(o.piece->node) : order_of(o.piece->node);
                b->inline_fragment = true;
                b->lasting = o.piece->lasting;
                own.overflow = own.overflow_x = own.overflow_y = Overflow::Visible;
                own.clear_transform();
                resolve_edges(*b, containing_w);
                b->mar_l = b->mar_r = b->mar_t = b->mar_b = 0.0f;
                if (!first) {
                    b->pad_l = 0.0f;
                    own.border_left = 0.0f;
                    cut_corners(own, false, false, false, true);
                }
                const float top = base - o.piece->shift - m.ascent;
                b->content_box = {x, top, 0.0f, m.ascent + m.descent};
                b->border_box = {x, top - b->pad_t - st.border_top, 0.0f, b->content_box.h + b->pad_t + b->pad_b + st.border_top + st.border_bottom};
                o.box = b.get();
                if (order) puts.push_back({&into, true, seq, into.children.size(), 1});
                into.children.push_back(std::move(b));
            };
            auto close_box = [&](OpenBox& o, bool last, float right) {
                if (!o.box) return;
                LayoutBox& b = *o.box;
                if (!last) {
                    b.pad_r = 0.0f;
                    b.style.edit().border_right = 0.0f;
                    cut_corners(b.style.edit(), false, true, false, false);
                }
                b.border_box.w = std::max(0.0f, right - b.border_box.x);
                b.content_box.x = b.border_box.x + b.pad_l + b.style->border_left;
                b.content_box.w = std::max(0.0f, b.border_box.w - b.pad_l - b.pad_r - b.style->border_left - b.style->border_right);
                if (b.style->position == Position::Relative) {
                    const ComputedStyle& st = b.style;
                    offset_relative(b, st, containing_w, containing_h);
                }
                if (o.piece->divided) {
                    o.piece->divided->note(b);
                } else if (o.piece->pending) {
                    const Rect r{b.border_box.x + b.style->border_left, b.border_box.y + b.style->border_top,
                                 std::max(0.0f, b.border_box.w - b.style->border_left - b.style->border_right), std::max(0.0f, b.border_box.h - b.style->border_top - b.style->border_bottom)};
                    auto c = std::find_if(contained.begin(), contained.end(), [&](const Contained& v) { return v.piece == o.piece; });
                    if (c == contained.end()) {
                        contained.push_back({o.piece, &b, r, r, false});
                    } else {
                        const bool same_line = std::any_of(placed.begin(), placed.end(), [&](const auto& p) { return p.first == o.piece; });
                        c->to = same_line ? Rect{c->to.x, c->to.y, r.x + r.w - c->to.x, c->to.h} : r;
                        c->many = c->many || !same_line;
                        if (!c->many) c->from = c->to;
                        c->last = &b;
                    }
                }
                if (order) placed.push_back({o.piece, &b});
                else if (!clones_edges(*o.piece) && !o.piece->divided) o.piece->parts.push_back(&b);
                o.box = nullptr;
            };
            const auto margin_of = [&](const Length& m, const ComputedStyle& st) { return m.is_auto() ? 0.0f : len(m, containing_w, st.font_size); };
            // Blocks may interrupt an element before or after all of its text
            const auto shows = [&](const InlinePiece& p) { return p.boxes && (any || !p.divided); };
            for (OpenBox& o : open) {
                const bool clone = clones_edges(*o.piece);
                const float margin = clone ? margin_of(o.piece->style->margin.left, *o.piece->style) : 0.0f;
                x += margin;
                if (shows(*o.piece)) open_box(o, clone);
                if (clone) x += o.piece->w - margin;
            }
            for (auto& it : line) {
                InlinePiece& p = *it.piece;
                LayoutBox& into = open_parent<OpenBox>(open, nullptr, parent);
                // An element without content has a place, too
                const bool empty = it.kind == Kind::Open && &it != &line.back() && (&it + 1)->kind == Kind::Close && (&it + 1)->piece->node == p.node;
                const float top = p.valign == VerticalAlign::Top ? y : p.valign == VerticalAlign::Bottom ? y + line_h - it.above - it.below : base - p.shift - it.above;
                if (it.kind == Kind::Open) {
                    open.push_back({&p, nullptr, x});
                    if (empty || shows(p)) {
                        const float margin = it.edge ? margin_of(p.style->margin.left, *p.style) : 0.0f;
                        x += margin;
                        open_box(open.back(), it.edge, it.seq);
                        x -= margin;
                        if (!any && !needs_inline_box(*p.style)) {
                            LayoutBox& b = *open.back().box;
                            b.border_box.y = b.content_box.y = y;
                            b.border_box.h = b.content_box.h = 0.0f;
                        }
                    }
                } else if (it.kind == Kind::Close) {
                    if (!open.empty()) {
                        const float margin = it.edge ? margin_of(p.style->margin.right, *p.style) : 0.0f;
                        close_box(open.back(), it.edge, x + it.w - margin);
                        open.pop_back();
                    }
                } else if (it.kind == Kind::Box) {
                    place_at(*p.box, x + p.box->mar_l, top + p.box->mar_t);
                    if (order) puts.push_back({&into, true, it.seq, into.children.size(), 1});
                    into.children.push_back(std::move(p.box));
                } else if (it.kind == Kind::Oof) {
                    auto* list = p.style->position == Position::Fixed ? cur_pending_fixed : cur_pending_abs;
                    if (p.style->position == Position::Absolute)
                        for (size_t i = open.size(); i-- > 0;) if (open[i].piece->pending) { list = open[i].piece->pending.get(); break; }
                    // A block starts below the line that it interrupts
                    const bool block = is_block_level(p.style->display), below = block && it.behind;
                    const bool right = block ? ps.direction == Direction::Rtl : it.right;
                    if (list) list->push_back({&into, p.pseudo ? stand_in_for(p.node, *p.pseudo, p.after, false) : p.node,
                                               (!block ? x : right ? bl.lx + bl.avail : bl.lx) - into.content_box.x, (below ? y + line_h : y) - into.content_box.y, right});
                } else if (it.is_text() && indent > -500.0f) {
                    float up = 0.0f, down = 0.0f; // of its own font, in the middle of which it is drawn
                    text_extent(*p.style, up, down);
                    it.run.rect = {x, top + it.above - up, it.w, up + down};
                    const size_t at = into.inline_runs.size();
                    if (more_space > 0.0f && !it.hanging && p.style->white_space != WhiteSpace::Pre) it.w = push_justified(it.run, more_space, spaces, into.inline_runs);
                    else into.inline_runs.push_back(std::move(it.run));
                    if (order) puts.push_back({&into, false, it.seq, at, into.inline_runs.size() - at});
                }
                x += it.w;
            }
            for (size_t i = open.size(); i-- > 0;) {
                const ComputedStyle& st = *open[i].piece->style;
                const bool clone = clones_edges(*open[i].piece);
                const float right = clone ? inline_edge(st, false, containing_w) : 0.0f, margin = clone ? margin_of(st.margin.right, st) : 0.0f;
                x += right - margin;
                close_box(open[i], clone, x);
                x += margin;
            }
            if (puts.size() > 1) restore_text_order(puts);
            for (size_t i = placed.size(); i-- > 0;) { // those of an element from right to left come before the ones of earlier lines
                auto& [piece, box] = placed[i];
                if (piece->style->direction == Direction::Rtl && !clones_edges(*piece) && !piece->divided) piece->parts.insert(piece->parts.begin(), box);
            }
            for (auto& [piece, box] : placed)
                if (piece->style->direction != Direction::Rtl && !clones_edges(*piece) && !piece->divided) piece->parts.push_back(box);
            if (notes_lines && any) parent.line_spans.push_back({y, y + line_h});
            y = std::max(y + line_h, bl.clear);
            if (any && (trim & kTrimEnd) && &bl == &lines.back()) y -= trimmed(ps, below, false);
            if (clamp && clamp->left == 0 && &bl == &lines[clamp_line - 1]) {
                clamp->in = &parent;
                clamp->bottom = y - parent.content_box.y;
            }
        }
        for (InlinePiece& p : pieces) join_parts(p.parts, false);
        for (InlinePiece& p : pieces) {
            if (!p.box) continue;
            if (cur_pending_abs) drop_pending(*p.box, *cur_pending_abs);
            if (cur_pending_fixed) drop_pending(*p.box, *cur_pending_fixed);
            for (Contained& c : contained) drop_pending(*p.box, *c.piece->pending);
            if (carried) for (DividedInline* d : carried->carried) if (d->open.pending) drop_pending(*p.box, *d->open.pending);
        }
        for (Contained& c : contained) {
            if (c.piece->pending->empty()) continue;
            move_to_last(*c.piece->pending, c.piece->node, *c.last, nullptr);
            const bool right = c.piece->style->direction == Direction::Rtl; // CSS 2.2 10.1: from the start of the first line to the end of the last one
            const Rect &a = right ? c.to : c.from, &b = right ? c.from : c.to;
            resolve_pending_oof(*c.piece->pending, {a.x, c.from.y, std::max(0.0f, b.x + b.w - a.x), std::max(0.0f, c.to.y + c.to.h - c.from.y)}, false);
        }
        return y - start_y;
    }

    // CSS 2.1 E.2: what is absolute in an element is drawn after all of its lines. Those found before its first box are in `block`
    static void move_to_last(std::vector<PendingOof>& pending, const Node* n, LayoutBox& last, const LayoutBox* block) {
        for (PendingOof& o : pending) {
            LayoutBox& from = *o.parent_box;
            if (&from == &last || (&from != block && !(from.inline_fragment && from.node == n))) continue;
            o.parent_box = &last;
            o.static_dx += from.content_box.x - last.content_box.x;
            o.static_dy += from.content_box.y - last.content_box.y;
        }
        last.has_abs_children = true;
    }

    // A line or the end of the element follows the blocks in it
    void end_block_part(DividedInline& d, float containing_w, float containing_h) const {
        LayoutBox* const b = std::exchange(d.part, nullptr);
        if (!b) return;
        if (b->style->position == Position::Relative) {
            const ComputedStyle& st = b->style;
            offset_relative(*b, st, containing_w, containing_h);
        }
        d.note(*b);
    }

    // The innermost box of the open inline elements, up to `end`
    template <class Open>
    static LayoutBox& open_parent(std::vector<Open>& open, const Open* end, LayoutBox& parent) {
        LayoutBox* into = &parent;
        for (Open& o : open) {
            if (&o == end) break;
            if (o.box) into = o.box;
        }
        return *into;
    }

    // `inner`: the width is for the parent. CSS Sizing 3, 5.2.1: a percentage is no maximum then, and nothing in a minimum
    float clamp_intrinsic_w(const Node* node, const ComputedStyle& st, float w, float pad, float max_w, bool unconstrained, bool inner) {
        w = styled_ratio_limits(node, st, w, pad);
        if (node == bare) return std::max(0.0f, w);
        const bool of_nothing = unconstrained || inner;
        const float sides = st.box_sizing == BoxSizing::ContentBox ? pad : 0.0f;
        if (!st.max_width.is_auto() && !st.max_width.is_intrinsic() && !(of_nothing && is_pct_len(st.max_width))) w = std::min(w, width_within(st, st.max_width, max_w, pad) + sides);
        else if (st.max_width.is_intrinsic()) w = std::min(w, width_by_content(node, st.max_width, max_w));
        if (!st.min_width.is_auto() && !st.min_width.is_intrinsic()) w = std::max(w, width_within(st, st.min_width, of_nothing && is_pct_len(st.min_width) ? 0.0f : max_w, pad) + sides);
        else if (st.min_width.is_intrinsic()) w = std::max(w, width_by_content(node, st.min_width, max_w));
        return std::max(pad, unconstrained ? w : std::min(w, max_w));
    }

    // CSS Sizing 3 5: what min-content, max-content and fit-content are as a limit, for the border box: the width by the
    // content whatever the sizes of the element itself say
    __attribute__((noinline)) float width_by_content(const Node* node, const Length& l, float room) {
        room = std::max(0.0f, room);
        const auto measure = [&](bool widest) {
            const IntrKey key{node, static_cast<int>(std::round(room)), static_cast<uint8_t>(widest ? 9 : 8)};
            if (const auto it = intr_cache.find(key); it != intr_cache.end()) return it->second;
            const Node* const around = std::exchange(bare, node);
            bool indep = true;
            const float w = widest ? compute_intrinsic_width_uncached(node, room, 0, true, indep) : compute_min_content_width_uncached(node, room, 0, true);
            bare = around;
            intr_cache.emplace(key, w);
            return w;
        };
        if (l.unit == Length::Unit::MinContent) return measure(false);
        const float widest = measure(true);
        return l.unit == Length::Unit::MaxContent || widest <= room ? widest : std::max(room, measure(false));
    }

    // CSS Sizing 4, 5.1.1: the least width of a box whose width is from its height
    __attribute__((noinline)) float ratio_floor(const Node* node, float room) {
        room = std::max(0.0f, room);
        const IntrKey key{node, static_cast<int>(std::round(room)), 10};
        if (const auto it = intr_cache.find(key); it != intr_cache.end()) return it->second;
        const Node* const around = std::exchange(bare, node), * const other = std::exchange(without_ratio, node);
        const float w = compute_min_content_width_uncached(node, room, 0, true);
        bare = around;
        without_ratio = other;
        intr_cache.emplace(key, w);
        return w;
    }
    // Its width as far as the styles alone tell the height; < 0 if they do not. Else `limits` are those by the ratio
    __attribute__((noinline)) float styled_ratio_width(const Node* node, const ComputedStyle& st, float room, float pad) {
        if (node == without_ratio || !(st.aspect_ratio > 0.0f) || (!st.width.is_auto() && !st.width.is_intrinsic() && node != bare) || replaced(node)) return -1.0f;
        const float h = known_height(node);
        if (h < 0.0f) return -1.0f;
        const float w = ratio_width(st, h, pad, vertical_pb(st));
        return has_auto_min_w(st) ? std::max(w, ratio_floor(node, room)) : w;
    }
    float styled_ratio_limits(const Node* node, const ComputedStyle& st, float w, float pad) const {
        if (node == without_ratio || !has_ratio_width(node, st) || (st.max_height.is_auto() && st.min_height.is_auto())) return w;
        const float around = is_pct_len(st.max_height) || is_pct_len(st.min_height) ? known_height(flat_parent(node)) : -1.0f;
        return within_ratio_limits(node, st, w, around, 0.0f, pad, vertical_pb(st));
    }

    // CSS Flexbox 9.9.3: what a flex item adds to the width of its row by the content. `w` is its own contribution; a length
    // as flex basis is the most if it cannot grow, and the least if it cannot shrink
    __attribute__((noinline)) float flex_contribution(const Node* k, const ComputedStyle& st, float w, float room, int depth) {
        const Length& basis = st.flex_basis;
        if ((st.flex_grow > 0.0f && st.flex_shrink > 0.0f) || basis.is_auto() || basis.is_intrinsic() || is_pct_len(basis)) return w;
        const float pad = paddings_w(st, 0.0f) + st.border_left + st.border_right, own = w;
        const auto px = [&](const Length& l) { return std::max(0.0f, len(l, room, st.font_size)) + (st.box_sizing == BoxSizing::ContentBox ? pad : 0.0f); };
        if (st.flex_grow <= 0.0f) w = std::min(w, px(basis));
        if (st.flex_shrink <= 0.0f) w = std::max(w, px(basis));
        const auto scrolls = [](Overflow o) { return o != Overflow::Visible && o != Overflow::Clip; };
        if (w < own && st.min_width.is_auto() && !scrolls(st.overflow_x) && !scrolls(st.overflow_y)) { // 4.5: the automatic minimum
            float least = st.width.is_auto() ? compute_min_content_width(k, room, depth) : width_by_content(k, {0.0f, 0.0f, Length::Unit::MinContent}, room);
            if (!st.width.is_auto() && !st.width.is_intrinsic() && !is_pct_len(st.width)) least = std::min(least, px(st.width));
            w = std::max(w, std::min(least, own));
        }
        return clamp_intrinsic_w(k, st, w, pad, room, true, true);
    }

    // CSS Grid L1 §7.3 & §8.3: axis line-name lookup combining explicit `[line-name]` tracks
    // and implicit `<area-name>-start` / `<area-name>-end` lines from `grid-template-areas`.
    struct GridAxisLines {
        const GridLineNameList* explicit_lines = nullptr;
        const GridAreas* areas = nullptr;
        bool is_col = true;
        int explicit_tracks = 0;

        bool line_has_name(int line_1based, std::string_view target) const {
            if (line_1based < 1 || line_1based > explicit_tracks + 1) return false;
            if (explicit_lines) {
                const size_t idx = static_cast<size_t>(line_1based - 1);
                if (idx < explicit_lines->size()) {
                    for (const std::string& nm : (*explicit_lines)[idx]) {
                        if (nm == target) return true;
                    }
                }
            }
            if (areas && !areas->empty()) {
                if (target.size() > 6 && target.ends_with("-start")) {
                    std::string base(target.substr(0, target.size() - 6));
                    auto it = areas->find(base);
                    if (it != areas->end()) {
                        const int s = is_col ? it->second.col_start : it->second.row_start;
                        if (s == line_1based) return true;
                    }
                }
                if (target.size() > 4 && target.ends_with("-end")) {
                    std::string base(target.substr(0, target.size() - 4));
                    auto it = areas->find(base);
                    if (it != areas->end()) {
                        const int e = is_col ? (it->second.col_start + it->second.col_span)
                                             : (it->second.row_start + it->second.row_span);
                        if (e == line_1based) return true;
                    }
                }
            }
            return false;
        }

        void collect_matches(std::string_view target, std::vector<int>& out) const {
            out.clear();
            const int max_line = explicit_tracks + 1;
            for (int l = 1; l <= max_line; ++l) {
                if (line_has_name(l, target)) out.push_back(l);
            }
        }

        static constexpr int kMaxGridLine = 10000;

        static int clamp_grid_line(int64_t v) {
            return static_cast<int>(std::clamp<int64_t>(v, 1, kMaxGridLine));
        }

        int resolve_line(const GridLine& gl, bool is_end) const {
            if (gl.name.empty()) {
                if (gl.line > 0) return clamp_grid_line(gl.line);
                if (gl.line < 0) return clamp_grid_line(static_cast<int64_t>(explicit_tracks) + 2 + static_cast<int64_t>(gl.line));
                return 0;
            }
            std::vector<int> matches;
            if (gl.line == 0) {
                std::string edge = gl.name + (is_end ? "-end" : "-start");
                collect_matches(edge, matches);
                if (!matches.empty()) return matches.front();
                collect_matches(gl.name, matches);
                return matches.empty() ? clamp_grid_line(static_cast<int64_t>(explicit_tracks) + 2) : matches.front(); // every implicit line has the name
            }
            collect_matches(gl.name, matches);
            if (gl.line > 0) {
                const size_t idx = static_cast<size_t>(gl.line - 1);
                if (idx < matches.size()) return matches[idx];
                return clamp_grid_line(static_cast<int64_t>(explicit_tracks) + 1 +
                                       (static_cast<int64_t>(gl.line) - static_cast<int64_t>(matches.size())));
            }
            const uint64_t k = static_cast<uint64_t>(-static_cast<int64_t>(gl.line));
            if (k <= matches.size()) return matches[matches.size() - static_cast<size_t>(k)];
            return 1;
        }

        int span_forward(int start_line, int count, std::string_view name) const {
            const int64_t cnt = std::clamp<int64_t>(count, 1, kMaxGridLine);
            const int64_t start64 = std::clamp<int64_t>(start_line, 1, kMaxGridLine);
            if (name.empty()) return clamp_grid_line(start64 + cnt);
            int64_t found = 0;
            const int max_line = std::min(explicit_tracks + 1, kMaxGridLine);
            for (int l = static_cast<int>(start64) + 1; l <= max_line; ++l) {
                if (line_has_name(l, name)) {
                    ++found;
                    if (found == cnt) return l;
                }
            }
            return clamp_grid_line(std::max<int64_t>(start64, max_line) + (cnt - found));
        }

        int span_backward(int end_line, int count, std::string_view name) const {
            const int64_t cnt = std::clamp<int64_t>(count, 1, kMaxGridLine);
            const int64_t end64 = std::clamp<int64_t>(end_line, 1, kMaxGridLine);
            if (name.empty()) {
                return static_cast<int>(std::clamp<int64_t>(end64 - cnt, -kMaxGridLine, kMaxGridLine));
            }
            int64_t found = 0;
            for (int l = static_cast<int>(end64) - 1; l >= 1; --l) {
                if (line_has_name(l, name)) {
                    ++found;
                    if (found == cnt) return l;
                }
            }
            return 1;
        }
    };

    // CSS Grid L1 §8.3: resolve start/end grid lines (including named lines, negative lines, and `span [N] [name]`)
    static void resolve_grid_axis(const GridLine& gs, const GridLine& ge, const GridAxisLines& axis,
                                  int& out_start, int& out_span) {
        out_start = 0;
        out_span = 1;
        if (gs.is_line() && ge.is_line()) {
            int s = axis.resolve_line(gs, false);
            int e = axis.resolve_line(ge, true);
            if (s > 0 && e > 0) {
                if (e < s) std::swap(s, e);
                out_start = s;
                out_span = std::max(1, e - s);
            } else if (s > 0) {
                out_start = s;
                out_span = 1;
            } else if (e > 0) {
                out_start = std::max(1, e - 1);
                out_span = 1;
            }
        } else if (gs.is_line() && ge.is_span()) {
            int s = axis.resolve_line(gs, false);
            if (s > 0) {
                int e = axis.span_forward(s, ge.span, ge.name);
                out_start = s;
                out_span = std::max(1, e - s);
            } else {
                out_start = 0;
                out_span = ge.name.empty() ? std::max(1, ge.span) : 1;
            }
        } else if (gs.is_line()) {
            int s = axis.resolve_line(gs, false);
            out_start = s;
            out_span = 1;
        } else if (gs.is_span() && ge.is_line()) {
            int e = axis.resolve_line(ge, true);
            if (e > 0) {
                int s = axis.span_backward(e, gs.span, gs.name);
                if (s < 1) {
                    out_start = 1;
                    out_span = std::max(1, e - 1);
                } else {
                    out_start = s;
                    out_span = std::max(1, e - s);
                }
            } else {
                out_start = 0;
                out_span = gs.name.empty() ? std::max(1, gs.span) : 1;
            }
        } else if (ge.is_line()) {
            int e = axis.resolve_line(ge, true);
            out_start = e > 0 ? std::max(1, e - 1) : 0;
            out_span = 1;
        } else if (gs.is_span()) {
            out_start = 0;
            out_span = gs.name.empty() ? std::max(1, gs.span) : 1;
        } else if (ge.is_span()) {
            out_start = 0;
            out_span = ge.name.empty() ? std::max(1, ge.span) : 1;
        }
    }

    float widest_character(std::string_view word, const ComputedStyle& st) const {
        std::vector<size_t> bounds;
        collect_clusters(word, bounds);
        float w = 0.0f;
        for (size_t i = 0; i + 1 < bounds.size(); ++i) w = std::max(w, measure_text_spaced(word.substr(bounds[i], bounds[i + 1] - bounds[i]), st));
        return w;
    }

    // Percentages are of nothing when the width is for the parent: another key than for the box itself
    uint8_t inner_part(const Node* node, int depth) const {
        if (!depth || !node->is_element()) return 0;
        const ComputedStyle& st = style_of(node);
        return pct_or_calc(st.padding.left) || pct_or_calc(st.padding.right) || pct_or_calc(st.width) || is_pct_len(st.min_width) || is_pct_len(st.max_width) ? 4 : 0;
    }

    float compute_min_content_width(const Node* node, float max_w, int depth = 0) {
        if (!node || depth > 32) return 0.0f;
        max_w = std::max(0.0f, max_w);
        const IntrKey ikey{node, static_cast<int>(std::round(max_w)), inner_part(node, depth)};
        if (auto it = intr_cache.find(ikey); it != intr_cache.end()) return it->second;
        float out_w = compute_min_content_width_uncached(node, max_w, depth, false);
        intr_cache.emplace(ikey, out_w);
        return out_w;
    }

    // Height of the content of `n` that follows from the styles of what is around it alone; -1 without one
    float known_height(const Node* n, int depth = 0) const {
        if (!n || !n->is_element() || depth > 32) return -1.0f;
        const auto& st = style_of(n);
        const Node* up = flat_parent(n);
        const bool in = up && up->is_element() && !is_out_of_flow(st), fixed = has_definite_h(st.height, -1.0f);
        const bool flex = in && (style_of(up).display == Display::Flex || style_of(up).display == Display::InlineFlex);
        if (st.display == Display::Contents || (in && !flex && st.display == Display::Inline && !replaced(n))) return in ? known_height(up, depth + 1) : -1.0f;
        if (is_pct_len(st.padding.top) || is_pct_len(st.padding.bottom) || is_pct_len(st.margin.top) || is_pct_len(st.margin.bottom)) return -1.0f;
        const float vpb = len(st.padding.top, 0.0f, st.font_size) + len(st.padding.bottom, 0.0f, st.font_size) + st.border_top + st.border_bottom;
        float around = -1.0f, h = 0.0f;
        if (!fixed && !in && (is_out_of_flow(st) || !has_definite_h(st.height, vh))) return -1.0f;
        if (!in) around = is_out_of_flow(st) ? -1.0f : vh;
        else if (!fixed || is_pct_len(st.max_height) || is_pct_len(st.min_height)) around = known_height(up, depth + 1);
        if (fixed || (around >= 0.0f && has_definite_h(st.height, around))) {
            h = height_of(n, st, st.height, std::max(0.0f, around), 0.0f) - (st.box_sizing == BoxSizing::BorderBox ? vpb : 0.0f);
        } else { // stretched in a row
            const auto& ust = style_of(up);
            const AlignItems al = st.align_self != AlignItems::Auto ? st.align_self : ust.align_items;
            if (around < 0.0f || !flex || !st.height.is_auto() || (ust.flex_dir != FlexDir::Row && ust.flex_dir != FlexDir::RowReverse) || ust.flex_wrap != FlexWrap::NoWrap ||
                al != AlignItems::Stretch || st.margin.top.is_auto() || st.margin.bottom.is_auto()) return -1.0f;
            h = around - len(st.margin.top, 0.0f, st.font_size) - len(st.margin.bottom, 0.0f, st.font_size) - vpb;
        }
        return std::max(0.0f, within_min_max_h(st, h, around, st.box_sizing == BoxSizing::BorderBox ? vpb : 0.0f, [&](const Length& l, float ref) { return height_of(n, st, l, ref, 0.0f); }));
    }

    // Width of a picture, with its padding and borders, that has this height and a ratio; -1 without one
    float width_by_ratio(const Node* n, const ComputedStyle& st, float h, float around) const {
        float w = 0.0f, own_h = 0.0f;
        bool ratio_only = false;
        if (h < 0.0f || !n->is_element() || (n->tag != "svg" && (!is_img(n) || !find_img_for(n))) || !natural_size(n, w, own_h, ratio_only) || w <= 0.0f || own_h <= 0.0f) return -1.0f;
        const float vpb = std::max(0.0f, len(st.padding.top, around, st.font_size)) + std::max(0.0f, len(st.padding.bottom, around, st.font_size)) + st.border_top + st.border_bottom;
        return paddings_w(st, around) + st.border_left + st.border_right + std::max(0.0f, h - vpb) * w / own_h;
    }

    // The same for an image with a size of its own: a side by the ratio from the other one, or as it is in the file
    float picture_side(const Node* n, const ComputedStyle& st, bool height) {
        float w = 0.0f, h = 0.0f;
        bool ratio_only = false;
        const bool ratio = natural_size(n, w, h, ratio_only);
        if (!(w > 0.0f) || !(h > 0.0f)) return 0.0f;
        const Length& other = height ? st.width : st.height;
        if (ratio && other.unit == Length::Unit::Px) return std::max(0.0f, other.value) * (height ? h / w : w / h);
        return ratio_only ? 1e9f : height ? h : w;
    }

    // Content size suggestion for CSS Flexbox L1 §4.5: min-content size of the item's contents
    // (ignoring the item's own explicit `width` on non-replaced elements, while preserving its padding/border).
    float compute_content_min_width(const Node* node, float max_w) {
        if (!node) return 0.0f;
        max_w = std::max(0.0f, max_w);
        return compute_min_content_width_uncached(node, max_w, 0, true);
    }

    float compute_min_content_width_uncached(const Node* node, float max_w, int depth, bool ignore_own_width) {
        const auto& st = style_of(node);
        if (st.display == Display::None) return 0.0f;
        const float pad = paddings_w(st, depth ? 0.0f : max_w) + st.border_left + st.border_right;
        // CSS Sizing 3 5.2.2: a replaced element gives way when its width depends on the container
        const bool field = node->is_element() && (node->tag == "input" || node->tag == "select" || node->tag == "textarea");
        const bool atomic = field || replaced(node);
        if (atomic && !ignore_own_width && (pct_or_calc(st.width) || pct_or_calc(st.max_width))) return clamp_intrinsic_w(node, st, pad, pad, max_w, true, depth > 0);
        if (field && pct_or_calc(st.width)) return pad;
        // CSS Sizing L3 §5.2.1: percentage widths behave as `auto` for min-content contributions.
        if (!ignore_own_width && node != bare && !st.width.is_auto() && !st.width.is_intrinsic() && !pct_or_calc(st.width)) {
            float w = len(st.width, max_w, st.font_size);
            if (st.box_sizing == BoxSizing::ContentBox) w += pad;
            return clamp_intrinsic_w(node, st, w, pad, max_w, true, depth > 0);
        }
        if (atomic) return compute_intrinsic_width(node, max_w, depth, true);
        if (!ignore_own_width && node != bare && st.width.unit == Length::Unit::MaxContent) return clamp_intrinsic_w(node, st, width_by_content(node, st.width, max_w), pad, max_w, true, depth > 0);
        if (const float w = styled_ratio_width(node, st, max_w, pad); w >= 0.0f) return clamp_intrinsic_w(node, st, w, pad, max_w, true, depth > 0);
        if (const float w = contained_w(node, st); w >= 0.0f) return clamp_intrinsic_w(node, st, w + pad, pad, max_w, true, depth > 0);
        float inner_max = std::max(0.0f, max_w - pad);
        if (st.display == Display::Table) return measure_table(build_table(node), st, inner_max).min_sum + pad;
        if (st.display == Display::Grid || st.display == Display::InlineGrid)
            return clamp_intrinsic_w(node, st, pad + grid_content_width(st, node, inner_max, true, depth + 1), pad, max_w, true, depth > 0);
        if (st.display == Display::Flex || st.display == Display::InlineFlex) {
            std::vector<const Node*> kids;
            collect_flow_children(node, kids);
            bool is_row = (st.flex_dir == FlexDir::Row || st.flex_dir == FlexDir::RowReverse);
            bool nowrap = (st.flex_wrap == FlexWrap::NoWrap);
            float res = 0.0f;
            size_t cnt = 0;
            for (const Node* k : kids) {
                if (k->is_element() && is_out_of_flow(style_of(k))) continue;
                float kw = 0.0f;
                if (k->is_text()) {
                    if (trim_view(k->text).empty()) continue;
                    kw = compute_min_content_width(k, inner_max, depth + 1);
                } else {
                    const auto& kst = style_of(k);
                    if (kst.display == Display::None) continue;
                    float kmar = margins_w(kst);
                    kw = compute_min_content_width(k, inner_max, depth + 1);
                    if (is_row && nowrap) kw = flex_contribution(k, kst, kw, inner_max, depth + 1);
                    kw += kmar;
                }
                if (is_row && nowrap) {
                    if (cnt > 0) res += gap_of(st.col_gap, 0.0f, st);
                    res += kw;
                } else {
                    res = std::max(res, kw);
                }
                ++cnt;
            }
            return clamp_intrinsic_w(node, st, std::max(0.0f, res) + pad, pad, max_w, true, depth > 0);
        }
        float best = 0.0f, best_across = 0.0f; // the other one of elements across all columns
        float indent = content_indent(node); // of the first line, until something is in it
        // The word so far, as on a line of the line builder. Of it: the spaces that hang at its end; apart: edges of elements that begin behind it, a hyphen
        float word = 0.0f, hang = 0.0f, edges = 0.0f, hyphen = 0.0f;
        size_t opened = 0;
        std::string before; // the end of the last text, as much as decides about a break
        const ComputedStyle* text_before = nullptr;
        bool at_box = false, must = false, inside = false; // as in layout_inline_group()
        auto flush_word = [&]() {
            float w = word - hang + hyphen;
            if (w > 0.0f) w += std::exchange(indent, 0.0f);
            best = std::max(best, w);
            word = hang = hyphen = 0.0f;
        };
        auto put = [&](float w, bool can) {
            if (can) flush_word();
            word += std::exchange(edges, 0.0f) + w;
            hang = hyphen = 0.0f;
            opened = 0;
        };
        auto end_line = [&]() {
            word += std::exchange(edges, 0.0f);
            flush_word();
            opened = 0;
            before.clear();
            text_before = nullptr;
            at_box = must = inside = false;
        };
        auto open = [&](const ComputedStyle& of) {
            ++opened;
            edges += start_edge(of, 0.0f);
            inside = inside || of.unicode_bidi != UnicodeBidi::Normal;
        };
        auto close = [&](const ComputedStyle& of) {
            (opened > 0 ? edges : word) += end_edge(of, 0.0f);
            if (opened > 0 && --opened == 0) word += std::exchange(edges, 0.0f);
            inside = false;
        };
        auto add_text = [&](const std::string& text, const ComputedStyle& pst) {
            const bool collapses = collapses_spaces(pst);
            std::string t = !collapses ? text : pst.white_space == WhiteSpace::PreLine ? collapse_spaces_keep_newlines(text) : collapse_whitespace(text);
            if (collapses && !t.empty() && t.front() == ' ' && (text_before ? before.back() == ' ' && collapses_spaces(*text_before) : !at_box)) t.erase(0, 1);
            if (t.empty()) return;
            t = apply_text_transform(std::move(t), pst.text_transform);
            const bool around = join(pst), any = wraps(pst) && (pst.word_break >= WordBreak::BreakAll || pst.overflow_wrap == OverflowWrap::Anywhere);
            const size_t base = before.size();
            before += t;
            const LineBreaks breaks(before);
            bool can = must || (at_box ? around : text_before && breaks_at(breaks, base, *text_before) && wraps_between(breaks, base, *text_before, around, inside));
            for (size_t pos = 0; pos < t.size();) {
                bool after = false;
                const size_t end = next_token(t, pos, pst, after, breaks, base);
                const std::string_view w = std::string_view(t).substr(pos, end - pos);
                pos = end;
                if (w == "\n" && (!collapses || pst.white_space == WhiteSpace::PreLine)) {
                    put(0.0f, false);
                    flush_word();
                    can = true;
                    continue;
                }
                if (const bool tab = w == "\t" && !collapses; w == " " || tab) {
                    const float spaces = can ? 0.0f : hang, space = tab ? tab_width(pst, can ? 0.0f : word) : space_width(pst);
                    put(space, can);
                    if (wraps(pst) || collapses) hang = spaces + space;
                } else if (const size_t first = any ? next_grapheme(w, 0) : w.size(); first < w.size()) {
                    put(measure_text_spaced(w.substr(0, first), pst), can);
                    best = std::max(best, widest_character(w, pst));
                    flush_word();
                    word = measure_text_spaced(w.substr(previous_grapheme(w, w.size())), pst);
                } else {
                    put(measure_text_spaced(w, pst), can);
                    if (after && w.ends_with("\xC2\xAD")) hyphen = measure_text_spaced(pst.shown_hyphen(), pst);
                }
                can = after && wraps(pst);
            }
            constexpr size_t kDecides = 32;
            if (before.size() > kDecides) {
                size_t from = before.size() - kDecides;
                while ((static_cast<uint8_t>(before[from]) & 0xC0u) == 0x80u) ++from;
                before.erase(0, from);
            }
            text_before = &pst;
            at_box = must = inside = false;
        };
        auto add_box = [&](const Node* n, const ComputedStyle& parent, int d) {
            const ComputedStyle& nst = style_of(n);
            const float w = compute_min_content_width(n, inner_max, d + 1) + margins_w(nst);
            const bool block = is_block_level(nst.display);
            if (block || nst.float_mode != FloatMode::None) {
                if (block && nst.float_mode == FloatMode::None) end_line(), indent = 0.0f;
                float& to = nst.column_span_all && n->parent == node && has_columns(st) ? best_across : best;
                to = std::max(to, w);
                return;
            }
            const bool around = join(parent);
            put(w, must || around || nst.display == Display::TableCell);
            before.clear();
            text_before = nullptr;
            at_box = true;
            must = inside = false;
        };
        auto add_generated = [&](const Node* owner, const std::shared_ptr<ComputedStyle>& pst, const ComputedStyle& parent, int d) {
            if (is_inline_content(pst) && pst->display == Display::Inline && !pst->content_parts) {
                const size_t seen = joint.seen;
                open(*pst);
                add_text(pst->content, *pst);
                close(*pst);
                leave(parent, seen);
            } else if (is_inline_content(pst) || is_block_content(pst) || is_float_content(pst)) {
                add_box(stand_in_for(owner, *pst, is_after(owner, *pst), false), parent, d);
            }
        };
        std::function<void(const Node*, int)> walk = [&](const Node* n, int d) {
            if (!n || d > 32) return;
            if (n->is_text()) return add_text(n->text, text_style(n));
            if (!n->is_element()) return;
            const auto& nst = style_of(n);
            if (nst.display == Display::None || is_out_of_flow(nst)) return;
            if (n->tag == "br") { end_line(); indent = 0.0f; return; }
            if (n->tag == "wbr") {
                word += std::exchange(edges, 0.0f);
                opened = 0;
                must = true;
                return;
            }
            const ComputedStyle& parent = n->parent ? style_of(n->parent) : nst;
            if (n != node && (is_block_level(nst.display) || nst.float_mode != FloatMode::None || nst.display == Display::InlineBlock || nst.display == Display::TableCell ||
                              nst.display == Display::InlineFlex || nst.display == Display::InlineGrid ||
                              is_atomic_inline(n))) {
                return add_box(n, parent, d);
            }
            std::vector<const Node*> chs;
            collect_flow_children(n, chs);
            const size_t seen = joint.seen;
            open(nst);
            add_generated(n, nst.shown_before(), nst, d);
            for (const Node* ch : chs) walk(ch, d + 1);
            add_generated(n, nst.shown_after(), nst, d);
            close(nst);
            leave(parent, seen);
        };
        const Joint outside = std::exchange(joint, {node->is_text() ? &text_style(node) : &st});
        if (node->is_text()) {
            walk(node, depth);
            end_line();
            joint = outside;
            return best;
        }
        std::vector<const Node*> root_chs;
        collect_flow_children(node, root_chs);
        add_generated(node, st.shown_before(), st, depth);
        for (const Node* ch : root_chs) walk(ch, depth + 1);
        add_generated(node, st.shown_after(), st, depth);
        end_line();
        joint = outside;
        return clamp_intrinsic_w(node, st, std::max(columns_width(st, best, true), best_across) + pad, pad, max_w, true, depth > 0);
    }

    float compute_intrinsic_width(const Node* node, float max_w, int depth = 0, bool unconstrained = false,
                                  bool* out_indep = nullptr) {
        if (!node || depth > 32) {
            if (out_indep) *out_indep = true;
            return 0.0f;
        }
        max_w = std::max(0.0f, max_w);
        if (auto uit = intr_unc_indep.find(node); uit != intr_unc_indep.end()) {
            if (unconstrained || max_w >= uit->second) {
                if (out_indep) *out_indep = true;
                return uit->second;
            }
        }
        const int key_w = unconstrained ? -1 : static_cast<int>(std::round(max_w));
        const IntrKey ikey{node, key_w, static_cast<uint8_t>((unconstrained ? 2 : 1) + inner_part(node, depth))};
        if (auto it = intr_cache.find(ikey); it != intr_cache.end()) {
            if (out_indep) *out_indep = (intr_unc_indep.find(node) != intr_unc_indep.end());
            return it->second;
        }
        bool indep = true;
        float out_w = compute_intrinsic_width_uncached(node, max_w, depth, unconstrained, indep);
        intr_cache.emplace(ikey, out_w);
        if (indep && (unconstrained || out_w < max_w - 0.5f)) {
            intr_unc_indep.emplace(node, out_w);
            if (out_indep) *out_indep = true;
        } else if (out_indep) {
            *out_indep = false;
        }
        return out_w;
    }

    float compute_intrinsic_width_uncached(const Node* node, float max_w, int depth, bool unconstrained, bool& indep) {
        if (node->is_text()) return text_item_width(node);
        const auto& st = style_of(node);
        if (st.display == Display::None) return 0.0f;
        if (is_pct_len(st.padding.left) || is_pct_len(st.padding.right) ||
            is_pct_len(st.width) || is_pct_len(st.min_width) || is_pct_len(st.max_width)) {
            indep = false;
        }
        const float pad = paddings_w(st, depth ? 0.0f : max_w) + st.border_left + st.border_right;
        if (node != bare && !st.width.is_auto() && !st.width.is_intrinsic()) {
            // CSS Sizing L3 §5.2: percentage/calc widths on descendants (depth > 0) of an
            // intrinsically sized (auto-width) ancestor resolve against an indefinite containing
            // block and behave as auto rather than inflating the ancestor to 100% of max_w.
            if ((!unconstrained && depth == 0) || !pct_or_calc(st.width)) {
                float w = width_within(st, st.width, max_w, pad);
                if (st.box_sizing == BoxSizing::ContentBox) w += pad;
                return clamp_intrinsic_w(node, st, w, pad, max_w, unconstrained, depth > 0);
            }
        }
        if (node != bare && st.width.unit == Length::Unit::MinContent && !replaced(node) && !is_control(node))
            return clamp_intrinsic_w(node, st, width_by_content(node, st.width, max_w), pad, max_w, unconstrained, depth > 0);
        if (const float w = styled_ratio_width(node, st, max_w, pad); w >= 0.0f) return clamp_intrinsic_w(node, st, w, pad, max_w, unconstrained, depth > 0);
        if (const float w = contained_w(node, st); w >= 0.0f) return clamp_intrinsic_w(node, st, w + pad, pad, max_w, unconstrained, depth > 0);
        if (node->is_element() && (is_img(node) || node->tag == "svg" || node->tag == "video" || node->tag == "canvas" || node->tag == "iframe")) {
            float sw = 0, sh = 0;
            bool ratio_only = false;
            const bool ratio = natural_size(node, sw, sh, ratio_only);
            const float own = !ratio || sw <= 0.0f || sh <= 0.0f || has_definite_h(st.height, -1.0f) ? -1.0f : known_height(node);
            const float base_h = own < 0.0f && (is_pct_len(st.min_height) || is_pct_len(st.max_height)) ? known_height(flat_parent(node)) : -1.0f;
            if (own >= 0.0f) {
                sw = own * (sw / sh);
            } else if (ratio && sw > 0.0f && sh > 0.0f && (!ratio_only || has_definite_h(st.height, -1.0f))) {
                sw = picture_width(node, st, sw, sh, -1.0f, base_h, pad, vertical_pb(st));
            } else if (ratio_only) {
                // CSS Images L3 §5.3: an SVG with only a viewBox has a ratio, but no size
                indep = false;
                const float k = sh > 0.0f ? sw / sh : 0.0f, pb = st.box_sizing == BoxSizing::BorderBox ? vertical_pb(st) : 0.0f;
                const auto by_height = [&](const Length& l, float none) {
                    return has_definite_h(l, base_h) ? std::max(0.0f, height_of(node, st, l, std::max(0.0f, base_h), 0.0f) - pb) * k : none;
                };
                sw = st.width.is_auto() ? 0.0f : std::min(max_w, 300.0f);
                sw = std::max(std::min(sw, by_height(st.max_height, sw)), by_height(st.min_height, 0.0f));
            }
            return clamp_intrinsic_w(node, st, sw + pad, pad, max_w, unconstrained, depth > 0);
        }
        if (node->is_element() && (node->tag == "input" || node->tag == "select") && !(is_checkbox(node) && st.appearance_none)) {
            std::string_view type = node->attr("type");
            if (is_checkbox(node) && !st.appearance_none) return clamp_intrinsic_w(node, st, kCheckSize * st.zoom, pad, max_w, unconstrained, depth > 0);
            if (is_file_field(node)) return clamp_intrinsic_w(node, st, std::ceil(34.0f * measure_text_spaced("0", st)) + pad, pad, max_w, unconstrained, depth > 0); // as in other browsers
            if (is_input_button(node)) {
                return clamp_intrinsic_w(node, st, measure_text_spaced(apply_text_transform(button_label(node), st.text_transform), st) + len(st.text_indent, 0.0f, st.font_size) + pad, pad, max_w, unconstrained, depth > 0);
            }
            if (node->tag == "select") {
                float w = 0.0f;
                const std::vector<std::string> labels = st.field_by_content && node->list_rows() == 0 ? std::vector{node->selected_option_label()} : node->option_labels();
                for (const std::string& label : labels) w = std::max(w, measure_text_spaced(label, st));
                w = std::ceil(w);
                return clamp_intrinsic_w(node, st, w + select_room(node, st) + pad, pad, max_w, unconstrained, depth > 0);
            }
            if (st.field_by_content) return clamp_intrinsic_w(node, st, field_content_width(node, st) + pad, pad, max_w, unconstrained, depth > 0);
            float cols = 20.0f;
            const bool sized = !(ascii_ieq(type, "number") || ascii_ieq(type, "date") || ascii_ieq(type, "time") || ascii_ieq(type, "month") || ascii_ieq(type, "week") || ascii_ieq(type, "datetime-local"));
            if (sized && (!parse_float(node->attr("size"), cols) || cols < 1.0f)) cols = 20.0f;
            // HTML 15.5.1: one character of the largest width, the others of the average width
            const float most = std::round(metrics_of(st).most);
            return clamp_intrinsic_w(node, st, std::ceil((std::floor(cols) - 1.0f) * average_character(st) + most) + pad, pad, max_w, unconstrained, depth > 0);
        }
        if (node->is_element() && node->tag == "textarea") {
            if (st.field_by_content) return clamp_intrinsic_w(node, st, field_content_width(node, st) + pad, pad, max_w, unconstrained, depth > 0);
            float cols = 20.0f;
            if (!parse_float(node->attr("cols"), cols) || cols < 1.0f) cols = 20.0f;
            return clamp_intrinsic_w(node, st, std::ceil(std::floor(cols) * average_character(st)) + pad, pad, max_w, unconstrained, depth > 0);
        }

        const float inner_max = std::max(0.0f, max_w - pad);

        // For flex / inline-flex containers, sum children's intrinsic widths + gaps (row) or take max (column)
        if (st.display == Display::Flex || st.display == Display::InlineFlex) {
            std::vector<const Node*> kids;
            collect_flow_children(node, kids);
            float content_sum = 0.0f, widest = 0.0f;
            bool is_row = (st.flex_dir == FlexDir::Row || st.flex_dir == FlexDir::RowReverse);
            size_t cnt = 0;
            for (const Node* k : kids) {
                if (k->is_element() && is_out_of_flow(style_of(k))) continue;
                float kw = 0.0f;
                if (k->is_text()) {
                    if (trim_view(k->text).empty()) continue;
                    kw = text_item_width(k);
                } else {
                    const auto& kst = style_of(k);
                    if (kst.display == Display::None) continue;
                    if (is_pct_len(kst.margin.left) || is_pct_len(kst.margin.right) ||
                        is_pct_len(kst.padding.left) || is_pct_len(kst.padding.right)) {
                        indep = false;
                    }
                    float kmar = margins_w(kst);
                    bool child_unc = unconstrained || (is_row && kst.flex_shrink <= 0.0f);
                    bool c_indep = true;
                    const float own = compute_intrinsic_width(k, inner_max, depth + 1, child_unc, &c_indep);
                    if (!c_indep) indep = false;
                    const float kiw = is_row ? flex_contribution(k, kst, own, inner_max, depth + 1) : own;
                    // More than one line is never narrower than the widest item
                    if (kiw < own && st.flex_wrap != FlexWrap::NoWrap) widest = std::max(widest, compute_min_content_width(k, inner_max, depth + 1) + kmar);
                    kw = kiw + kmar;
                }
                if (is_row) {
                    if (cnt > 0) content_sum += gap_of(st.col_gap, 0.0f, st);
                    content_sum += kw;
                } else {
                    content_sum = std::max(content_sum, kw);
                }
                ++cnt;
            }
            return clamp_intrinsic_w(node, st, pad + std::max(widest, content_sum), pad, max_w, unconstrained, depth > 0);
        }

        // For grid / inline-grid containers, estimate shrink-to-fit width from column tracks & children
        if (st.display == Display::Grid || st.display == Display::InlineGrid) {
            indep = false;
            return clamp_intrinsic_w(node, st, pad + grid_content_width(st, node, inner_max, false, depth + 1), pad, max_w, unconstrained, depth > 0);
        }

        if (st.display == Display::Table) {
            indep = false;
            const TableColumns t = measure_table(build_table(node), st, inner_max);
            const float w = clamp_intrinsic_w(node, st, t.max_sum + pad, pad, max_w, unconstrained, depth > 0);
            return std::max(w, t.min_sum + pad);
        }

        // General block / inline-block / table-cell / inline intrinsic max-content width:
        // stack block children vertically (max) and accumulate inline siblings horizontally (sum), breaking on <br> / '\n'.
        float max_line_w = 0.0f, across_w = 0.0f; // the other one of elements across all columns
        float cur_line_w = 0.0f;
        float end_space_w = -1.0f; // of a collapsible space at the end of the line so far
        bool line_begins = true;    // nothing is in the line that keeps a space, not even without a width
        float indent = content_indent(node); // of the first line
        float beside[2] = {}; // of cur_line_w: the floats at the left and the right
        auto flush_line = [&](bool ends = true) {
            beside[0] = beside[1] = 0.0f;
            if (!line_begins) cur_line_w += indent;
            if (ends || !line_begins) indent = 0.0f;
            max_line_w = std::max(max_line_w, cur_line_w - std::max(0.0f, end_space_w));
            cur_line_w = 0.0f;
            end_space_w = -1.0f;
            line_begins = true;
        };
        auto measure_pseudo = [&](const Node* owner, const ComputedStyle& pst) {
            if (pst.display == Display::Inline) {
                cur_line_w += inline_edge(pst, true, 0.0f) + inline_edge(pst, false, 0.0f) + measure_words(pst.content, pst);
                if (pst.content_parts) for (const auto& part : stand_in_for(owner, pst, is_after(owner, pst), false)->children)
                    if (!part->is_text()) cur_line_w += compute_intrinsic_width(part.get(), inner_max);
            } else if (auto pb = layout_pseudo_box(owner, pst, inner_max, -1.0f, 0.0f, 0.0f)) {
                cur_line_w += pb->border_box.w + pb->mar_l + pb->mar_r;
            }
            end_space_w = -1.0f;
            line_begins = false;
        };
        std::function<void(const Node*, int)> measure_rec;
        auto measure_generated = [&](const Node* owner, const std::shared_ptr<ComputedStyle>& pst) {
            if (is_inline_content(pst)) measure_pseudo(owner, *pst);
            else if (pst && pst->has_content && (is_block_content(pst) || is_float_content(pst))) measure_rec(stand_in_for(owner, *pst, is_after(owner, *pst), false), 1);
        };
        measure_rec = [&](const Node* n, int d) {
            if (!n || d > 32) return;
            if (n->is_text()) {
                const auto& pst = text_style(n);
                bool preserve_nl = (pst.white_space == WhiteSpace::Pre || pst.white_space == WhiteSpace::PreWrap ||
                                    pst.white_space == WhiteSpace::PreLine);
                if (preserve_nl) {
                    std::string t = (pst.white_space == WhiteSpace::PreLine)
                        ? collapse_spaces_keep_newlines(n->text) : n->text;
                    t = apply_text_transform(std::move(t), pst.text_transform);
                    size_t pos = 0;
                    while (pos <= t.size()) {
                        size_t nl = t.find('\n', pos);
                        std::string_view seg(t.data() + pos, (nl == std::string::npos ? t.size() : nl) - pos);
                        if (!seg.empty()) {
                            cur_line_w += measure_words(seg, pst, cur_line_w + indent);
                            end_space_w = -1.0f;
                            line_begins = false;
                        }
                        if (nl == std::string::npos) break;
                        flush_line();
                        pos = nl + 1;
                    }
                    return;
                }
                std::string t = apply_text_transform(collapse_whitespace(n->text), pst.text_transform);
                std::string_view tv = t;
                if ((line_begins || end_space_w >= 0.0f) && !tv.empty() && tv.front() == ' ') tv.remove_prefix(1);
                if (!tv.empty()) {
                    cur_line_w += measure_words(tv, pst);
                    end_space_w = tv.back() == ' ' ? measure_words(" ", pst) + space_kern(tv, tv.size() - 1, pst) : -1.0f;
                    line_begins = false;
                }
                return;
            }
            if (!n->is_element()) return;
            const auto& nst = style_of(n);
            if (nst.display == Display::None || is_out_of_flow(nst)) return;
            if (n->tag == "br") { flush_line(); return; }

            if (is_pct_len(nst.margin.left) || is_pct_len(nst.margin.right) ||
                is_pct_len(nst.padding.left) || is_pct_len(nst.padding.right)) {
                indep = false;
            }
            float nmar = margins_w(nst);
            const float npad = paddings_w(nst, 0.0f) + nst.border_left + nst.border_right;

            if (is_table_part(nst.display) && nst.display != Display::TableCell) { // of an anonymous table
                if (nst.display == Display::TableColumn) return;
                std::vector<const Node*> parts;
                collect_flow_children(n, parts);
                flush_line();
                for (const Node* ch : parts) measure_rec(ch, d + 1);
                flush_line();
                return;
            }

            if (nst.float_mode != FloatMode::None) {
                // CSS 2.1 §10.3.5 / CSS Sizing L3 §5.2: adjacent floats without clear sit side-by-side in max-content width
                if (nst.clear_mode != ClearMode::None) flush_line(false);
                float avail_c = std::max(0.0f, inner_max - nmar);
                float cw = 0.0f;
                if (!nst.width.is_auto() && !nst.width.is_intrinsic() && !pct_or_calc(nst.width)) {
                    if (is_pct_len(nst.min_width) || is_pct_len(nst.max_width)) indep = false;
                    cw = len(nst.width, avail_c, nst.font_size);
                    if (nst.box_sizing == BoxSizing::ContentBox) cw += npad;
                    cw = clamp_intrinsic_w(n, nst, cw, npad, avail_c, unconstrained, true);
                    if (!unconstrained && cw >= avail_c - 0.5f) indep = false;
                } else {
                    bool c_indep = true;
                    cw = compute_intrinsic_width(n, avail_c, d + 1, unconstrained, &c_indep);
                    if (!c_indep) indep = false;
                }
                cur_line_w += cw + nmar;
                beside[nst.float_mode == FloatMode::Right] += cw + nmar;
                return;
            }

            if (is_block_level(nst.display)) {
                // CSS 2.1 9.5: one with a context of its own stands beside the floats, over which its margins may reach
                float floats_w = 0.0f;
                if (line_begins && cur_line_w > 0.0f && is_bfc_root(n, nst)) {
                    const auto add = [&](float w, const Length& margin, bool cleared) {
                        const float m = margin.is_auto() ? 0.0f : len(margin, 0.0f, nst.font_size);
                        if (!cleared && w > 0.0f) floats_w += w - std::max(0.0f, std::min(w, m));
                    };
                    add(beside[0], nst.margin.left, nst.clear_mode == ClearMode::Left || nst.clear_mode == ClearMode::Both);
                    add(beside[1], nst.margin.right, nst.clear_mode == ClearMode::Right || nst.clear_mode == ClearMode::Both);
                }
                flush_line();
                float avail_c = std::max(0.0f, inner_max - nmar);
                float cw = 0.0f;
                if (!nst.width.is_auto() && !nst.width.is_intrinsic() && !pct_or_calc(nst.width)) {
                    if (is_pct_len(nst.min_width) || is_pct_len(nst.max_width)) indep = false;
                    cw = len(nst.width, avail_c, nst.font_size);
                    if (nst.box_sizing == BoxSizing::ContentBox) cw += npad;
                    cw = clamp_intrinsic_w(n, nst, cw, npad, avail_c, unconstrained, true);
                    if (!unconstrained && cw >= avail_c - 0.5f) indep = false;
                } else {
                    bool c_indep = true;
                    cw = compute_intrinsic_width(n, avail_c, d + 1, unconstrained, &c_indep);
                    if (!c_indep) indep = false;
                }
                float& to = nst.column_span_all && n->parent == node && has_columns(st) ? across_w : max_line_w;
                to = std::max(to, cw + nmar + floats_w);
                return;
            }

            if (nst.display == Display::InlineBlock || nst.display == Display::InlineFlex || nst.display == Display::TableCell ||
                nst.display == Display::InlineGrid || is_img(n) || n->tag == "svg" ||
                n->tag == "video" || n->tag == "canvas" || n->tag == "iframe" ||
                n->tag == "input" || n->tag == "select" || n->tag == "textarea" || n->tag == "button") {
                bool c_indep = true;
                float cw = compute_intrinsic_width(n, inner_max, d + 1, unconstrained, &c_indep);
                if (!c_indep) indep = false;
                cur_line_w += cw + nmar;
                end_space_w = -1.0f;
                line_begins = false;
                return;
            }

            cur_line_w += inline_edge(nst, true, 0.0f);
            measure_generated(n, nst.shown_before());
            std::vector<const Node*> chs;
            collect_flow_children(n, chs);
            for (const Node* ch : chs) measure_rec(ch, d + 1);
            measure_generated(n, nst.shown_after());
            cur_line_w += inline_edge(nst, false, 0.0f);
        };
        std::vector<const Node*> root_chs;
        collect_flow_children(node, root_chs);
        if (const ComputedStyle* m = st.list_style_inside ? marker_of(node) : nullptr) measure_pseudo(node, *m);
        measure_generated(node, st.shown_before());
        for (const Node* ch : root_chs) measure_rec(ch, depth + 1);
        measure_generated(node, st.shown_after());
        flush_line();
        float total = std::max(columns_width(st, max_line_w, false), across_w) + pad;
        return clamp_intrinsic_w(node, st, total, pad, max_w, unconstrained, depth > 0);
    }

    // CSS Flexbox L1 §9.7: Resolve flexible lengths along main axis (shared by row & column flex)
    struct FlexSolveItem {
        float raw_basis = 0.0f;
        float min_size = 0.0f;
        float max_size = 1e9f;
        float grow = 0.0f;
        float shrink = 1.0f;
        float outer_margin = 0.0f;
        float sides = 0.0f; // padding and border, which do not shrink

        float weight() const { return shrink * std::max(0.0f, raw_basis - sides); }
    };

    static std::vector<float> resolve_flex_lengths(const std::vector<FlexSolveItem>& items,
                                                   float avail_main, float total_gap) {
        const size_t n = items.size();
        std::vector<float> target(n, 0.0f);
        std::vector<float> hypo(n, 0.0f);
        std::vector<bool> frozen(n, false);
        std::vector<float> eff_max(n, 1e9f);

        float hypo_sum = total_gap;
        for (size_t i = 0; i < n; ++i) {
            eff_max[i] = std::max(items[i].min_size, items[i].max_size);
            float rb = std::max(0.0f, items[i].raw_basis);
            hypo[i] = std::clamp(rb, items[i].min_size, eff_max[i]);
            target[i] = rb;
            hypo_sum += hypo[i] + items[i].outer_margin;
        }

        const bool growing = (hypo_sum < avail_main);
        for (size_t i = 0; i < n; ++i) {
            float rb = std::max(0.0f, items[i].raw_basis);
            if (growing) {
                if (items[i].grow <= 0.0f || rb > hypo[i]) {
                    frozen[i] = true;
                    target[i] = hypo[i];
                }
            } else {
                if (items[i].shrink <= 0.0f || rb < hypo[i]) {
                    frozen[i] = true;
                    target[i] = hypo[i];
                }
            }
        }

        float initial_free = avail_main - total_gap;
        for (size_t i = 0; i < n; ++i) {
            float rb = std::max(0.0f, items[i].raw_basis);
            initial_free -= (frozen[i] ? target[i] : rb) + items[i].outer_margin;
        }

        for (size_t iter = 0; iter <= n; ++iter) {
            size_t unfrozen = 0;
            float rem_free = avail_main - total_gap;
            float flex_sum = 0.0f;
            float shrink_scaled_sum = 0.0f;
            for (size_t i = 0; i < n; ++i) {
                float rb = std::max(0.0f, items[i].raw_basis);
                rem_free -= (frozen[i] ? target[i] : rb) + items[i].outer_margin;
                if (!frozen[i]) {
                    ++unfrozen;
                    flex_sum += growing ? items[i].grow : items[i].shrink;
                    shrink_scaled_sum += items[i].weight();
                }
            }
            if (unfrozen == 0) break;

            if (flex_sum < 1.0f) {
                float scaled = initial_free * flex_sum;
                if (growing) {
                    if (scaled < rem_free) rem_free = scaled;
                } else {
                    if (scaled > rem_free) rem_free = scaled;
                }
            }

            float total_viol = 0.0f;
            std::vector<float> viol(n, 0.0f);
            for (size_t i = 0; i < n; ++i) {
                if (frozen[i]) continue;
                float rb = std::max(0.0f, items[i].raw_basis);
                float nw = rb;
                if (growing && rem_free > 0.0f && flex_sum > 0.0f) {
                    nw = rb + rem_free * (items[i].grow / flex_sum);
                } else if (!growing && rem_free < 0.0f && shrink_scaled_sum > 0.0f) {
                    nw = rb + rem_free * (items[i].weight() / shrink_scaled_sum);
                }
                float clamped = std::clamp(nw, items[i].min_size, eff_max[i]);
                viol[i] = clamped - nw;
                total_viol += viol[i];
                target[i] = clamped;
            }

            if (std::fabs(total_viol) < 0.01f) break;
            bool froze_any = false;
            for (size_t i = 0; i < n; ++i) {
                if (frozen[i]) continue;
                if ((total_viol > 0.0f && viol[i] > 0.01f) || (total_viol < 0.0f && viol[i] < -0.01f)) {
                    frozen[i] = true;
                    froze_any = true;
                }
            }
            if (!froze_any) break;
        }
        return target;
    }

    // CSS Align 8.3: percentages of a size that is not known yet are 0
    float gap_of(const Length& gap, float size, const ComputedStyle& st) const { return std::max(0.0f, len(gap, std::max(0.0f, size), st.font_size)); }

    bool stands_alone() const { return !first_letter && !cur_clamp && !across && !notes_lines && !line_trim; }

    // Out of the last tree. The boxes around it there have a hole then
    std::unique_ptr<LayoutBox> take(LayoutBox& old) {
        for (LayoutBox* p = old.parent; p && !p->robbed; p = p->parent) p->robbed = true;
        taken.insert(old.node);
        auto box = std::make_unique<LayoutBox>(std::move(old));
        old.closed = false;
        return box;
    }

    // The box of an item or cell in the last layout, if neither it nor what is around it up to its flex box, grid or table changed
    LayoutBox* last_item(const Node* n) const {
        if (!last || in_taken || !n->is_element() || doc->layout_changed(n) || !stands_alone()) return nullptr;
        for (const Node* p = n->parent; p;) {
            if (p->shadow_host || p->shadow_root || p->layout_mark == (doc->layout_round | 1u)) return nullptr;
            const Display d = style_of(p).display;
            p = d == Display::TableRow || d == Display::TableRowGroup || d == Display::Contents ? p->parent : nullptr;
        }
        const auto it = last->box_index->find(n);
        if (it == last->box_index->end()) return nullptr;
        LayoutBox& old = const_cast<LayoutBox&>(*it->second);
        return old.item && old.plain && !old.open_items ? &old : nullptr;
    }

    // Widths can depend on all heights around, see known_height()
    bool same_styles_around(const Node* n) {
        if (doc->style_round != doc->layout_round) return true;
        const Node* const up = n->parent;
        bool same = true;
        for (const Node* p = up; p && same; p = p->parent) {
            if (const auto it = same_styles.find(p); it != same_styles.end()) { same = it->second; break; }
            same = !p->shadow_host && !p->shadow_root && p->layout_mark != (doc->layout_round | 1u);
        }
        same_styles[up] = same;
        return same;
    }

    // A box that is made again in another size: what is in it can go into the new one
    __attribute__((noinline)) void give_up(std::unique_ptr<LayoutBox> box) {
        if (!box || afresh) return;
        taken.erase(box->node);
        note_spares(*box);
        given_up.push_back(std::move(box));
    }

    void note_spares(LayoutBox& b) {
        for (auto& ch : b.children) {
            if (!stack_low()) note_spares(*ch);
            ch->parent = &b;
            if (!ch->closed && !(ch->item && ch->item->closed)) continue;
            spares[ch->node] = ch.get();
            taken.erase(ch->node);
        }
        sum_up(b);
    }

    LayoutBox* spare(const Node* n) const {
        const auto it = spares.find(n);
        return !in_taken && it != spares.end() && it->second->plain && !it->second->open_items ? it->second : nullptr;
    }

    enum WidthKind : uint8_t { LeastContent, LeastWidth, WidthInRoom, WidthAlone };
    __attribute__((noinline)) float item_width(WidthKind kind, const Node* n, float room) {
        const auto measure = [&] {
            return kind == LeastContent ? compute_content_min_width(n, room) : kind == LeastWidth ? compute_min_content_width(n, room) : compute_intrinsic_width(n, room, 0, kind == WidthAlone);
        };
        if (!n->is_element()) return measure();
        const auto find = [&](const LayoutBox::Item& i) {
            const auto it = std::find_if(i.widths.begin(), i.widths.end(), [&](const auto& w) { return w.kind == kind && w.room == room; });
            return it == i.widths.end() ? nullptr : &*it;
        };
        auto& item = measured[n];
        if (!item) {
            item = std::make_unique<LayoutBox::Item>();
            item->widths.reserve(2);
        }
        if (const auto* found = find(*item)) return found->width;
        const bool first = std::none_of(item->widths.begin(), item->widths.end(), [room](const auto& w) { return w.room == room; });
        if (const LayoutBox* const old = first && same_styles_around(n) ? last_item(n) : nullptr) {
            for (const auto& w : old->item->widths) if (w.room == room) item->widths.push_back(w);
            if (const auto* found = find(*item)) return found->width;
        }
        item->widths.push_back({kind, room, measure()});
        return item->widths.back().width;
    }

    // The box of an item or cell, from the last layout if it would become the same one. What is out of flow in it goes to `abs` and `fixed`.
    // `before`: the one that it replaces
    __attribute__((noinline)) std::unique_ptr<LayoutBox> layout_item(const Node* n, LayoutBox::Item::Made made, std::vector<PendingOof>& abs, std::vector<PendingOof>& fixed, std::unique_ptr<LayoutBox>&& before = nullptr) {
        if (before) give_up(std::move(before));
        abs.clear();
        fixed.clear();
        const bool alone = !pending_subgrid && stands_alone();
        const auto fits = [&](const LayoutBox* b) { return b && b->item && !b->robbed && b->item->closed && b->item->made == made; };
        LayoutBox* old = alone ? spare(n) : nullptr;
        if (alone && !fits(old)) old = last_item(n);
        if (fits(old)) {
            auto box = take(*old);
            LayoutBox::Item& item = *box->item;
            if (const auto it = measured.find(n); it != measured.end() && it->second) item.widths = std::move(it->second->widths);
            item.kept = true;
            item.settled = false;
            box->border_box.h = item.h;
            box->content_box.h = item.content_h;
            if (const uint32_t order = order_of(n); order != box->dom_order) renumber(*box, order - box->dom_order);
            return box;
        }
        auto* const saved_abs = std::exchange(cur_pending_abs, &abs);
        auto* const saved_fixed = std::exchange(cur_pending_fixed, &fixed);
        if (made.later) stretched_later = n;
        if (made.by_content) high_by_content = n;
        auto box = layout_element_impl(n, made.w, made.h, 0.0f, 0.0f, made.shrink, made.forced_w, made.forced_h);
        stretched_later = high_by_content = nullptr;
        cur_pending_abs = saved_abs;
        cur_pending_fixed = saved_fixed;
        if (!box) return box;
        if (const auto it = measured.find(n); it != measured.end()) box->item = std::move(it->second);
        if (!box->item) box->item = std::make_unique<LayoutBox::Item>();
        LayoutBox::Item& item = *box->item;
        item.made = made;
        item.closed = alone && abs.empty() && fixed.empty();
        item.h = box->border_box.h;
        item.content_h = box->content_box.h;
        return box;
    }

    // CSS Flexbox 4.5: the height of an item if it had no height of its own
    __attribute__((noinline)) float height_by_content(const Node* n, float w, float containing_h, bool shrink, float forced_w) {
        const ColNatHKey key{n, static_cast<int>(std::round(w)), containing_h >= 0.0f ? static_cast<int>(std::round(containing_h)) : -2, static_cast<uint8_t>(shrink ? 3 : 2)};
        if (const auto it = col_nat_h_cache.find(key); it != col_nat_h_cache.end()) return it->second;
        StyleRef st = shared_style(n);
        st.edit().height = Length::auto_len();
        const Trying with{n, st, trying};
        std::vector<PendingOof> abs, fixed;
        auto* const saved_abs = std::exchange(cur_pending_abs, &abs);
        auto* const saved_fixed = std::exchange(cur_pending_fixed, &fixed);
        trying = &with;
        auto box = layout_element_impl(n, w, containing_h, 0.0f, 0.0f, shrink, forced_w);
        trying = with.outer;
        cur_pending_abs = saved_abs;
        cur_pending_fixed = saved_fixed;
        const float h = box ? box->border_box.h : 0.0f;
        if (box) give_up(std::move(box));
        col_nat_h_cache.emplace(key, h);
        return h;
    }

    // Again, as a kept one was fitted in another way
    __attribute__((noinline)) void renew_item(std::unique_ptr<LayoutBox>& box, std::vector<PendingOof>& abs, std::vector<PendingOof>& fixed) {
        auto item = std::move(box->item);
        measured[box->node] = std::make_unique<LayoutBox::Item>();
        measured[box->node]->widths = std::move(item->widths);
        const Node* const n = box->node;
        box = layout_item(n, item->made, abs, fixed, std::move(box)); // not found again without its item
    }

    // See grow_box_h()
    __attribute__((noinline)) bool grow_item(std::unique_ptr<LayoutBox>& box, float dh, std::vector<PendingOof>& abs, std::vector<PendingOof>& fixed) {
        if (box->item && box->item->kept) {
            if (!grow_box_h(*box, dh, false)) return false;
            if (box->item->fitted == dh) {
                box->border_box.h += dh;
                box->content_box.h += dh;
                return box->item->settled = true;
            }
            renew_item(box, abs, fixed);
        }
        if (!grow_box_h(*box, dh)) return false;
        if (box->item) box->item->fitted = dh;
        return true;
    }

    __attribute__((noinline)) void place_item(std::unique_ptr<LayoutBox>& box, float x, float y, std::vector<PendingOof>& abs, std::vector<PendingOof>& fixed) {
        if (box->item && box->item->kept && !box->item->settled && box->item->fitted != 0.0f) {
            const float h = box->border_box.h, content_h = box->content_box.h;
            renew_item(box, abs, fixed);
            box->border_box.h = h;
            box->content_box.h = content_h;
        }
        if (box->item && box->item->kept) move_kept(*box, static_cast<double>(x) + box->rel_x, static_cast<double>(y) + box->rel_y);
        else place_at(*box, x, y);
    }

    __attribute__((noinline)) float natural_baseline(const LayoutBox& b) const {
        if (!b.item) return item_baseline(b);
        if (std::isnan(b.item->baseline)) b.item->baseline = item_baseline(b);
        return b.item->baseline;
    }

    void layout_flex(LayoutBox& box, float content_x, float content_y, float content_w, float content_h,
                     std::vector<DeferredOof>& out_of_flow, float container_containing_h = -1.0f) {
        const auto& st = *box.style;
        const bool later = std::exchange(stretched_later, nullptr) == box.node;
        // Percentages of the items: the height by aspect-ratio is definite, though the box can grow over it
        const float by_ratio = content_h < 0.0f ? ratio_height(box, st) : -1.0f;
        const bool open = std::exchange(high_by_content, nullptr) == box.node;
        const float base_h = open ? -1.0f : by_ratio < 0.0f ? content_h : within_min_max_h(box, by_ratio, container_containing_h);
        const float row_gap = gap_of(st.row_gap, base_h, st), col_gap = gap_of(st.col_gap, content_w, st);
        const bool is_row = (st.flex_dir == FlexDir::Row || st.flex_dir == FlexDir::RowReverse);
        const bool reversed = (st.flex_dir == FlexDir::RowReverse || st.flex_dir == FlexDir::ColumnReverse);

        const bool rtl = st.direction == Direction::Rtl;

        std::vector<const Node*> raw_children;
        collect_flow_children(box.node, raw_children);

        std::vector<const Node*> items;
        for (const Node* ch : raw_children) {
            if (ch->is_text()) {
                if (!trim_view(ch->text).empty()) items.push_back(ch);
                continue;
            }
            if (!ch->is_element()) continue;
            const auto& cst = style_of(ch);
            if (cst.display == Display::None) continue;
            if (is_out_of_flow(cst)) { out_of_flow.push_back({ch, 0.0f, 0.0f}); continue; }
            items.push_back(ch);
        }

        if (items.empty()) {
            box.content_box.h = 0.0f;
            return;
        }

        // Stable sort by CSS `order`
        std::stable_sort(items.begin(), items.end(), [&](const Node* a, const Node* b) {
            return style_of(a).order < style_of(b).order;
        });
        if (reversed && !is_row) std::reverse(items.begin(), items.end());
        const bool mirrored = is_row && reversed != rtl; // rows are laid out from the left and mirrored

        // Column flex layout (CSS Flexbox L1 §9.2-9.7)
        if (!is_row) {
            struct ColItem {
                const Node* node = nullptr;
                float raw_basis = 0.0f, grow = 0.0f, shrink = 1.0f, sides = 0.0f;
                float min_h = 0.0f, max_h = 1e9f;
                float mar_t = 0.0f, mar_b = 0.0f, mar_l = 0.0f, mar_r = 0.0f;
                bool  mar_t_auto = false, mar_b_auto = false;
                bool  mar_l_auto = false, mar_r_auto = false;
                bool  shrink_x = false;
                bool  has_def_basis = false;
                bool  by_content = false; // flex-basis
                float least_of = -1.0f; // its height if the automatic minimum is that of the content at most, which is not measured yet
                float forced_w = -1.0f;
                AlignItems align = AlignItems::Stretch;
                std::unique_ptr<LayoutBox> laid;
                std::vector<PendingOof> pending_abs;
                std::vector<PendingOof> pending_fixed;
            };
            // Several lines need a height at which they end
            float limit_h = content_h >= 0.0f ? content_h : -1.0f;
            if (limit_h < 0.0f && has_definite_h(st.max_height, container_containing_h))
                limit_h = std::max(0.0f, height_of(box, st.max_height, std::max(0.0f, container_containing_h)) -
                                             (st.box_sizing == BoxSizing::BorderBox ? box.pad_t + box.pad_b + st.border_top + st.border_bottom : 0.0f));
            const bool several = st.flex_wrap != FlexWrap::NoWrap && limit_h >= 0.0f;
            std::vector<ColItem> citems;
            citems.reserve(items.size());
            const auto set_least = [&](ColItem& ci) {
                ci.min_h = std::max(ci.min_h, std::min(std::exchange(ci.least_of, -1.0f), height_by_content(ci.node, content_w, base_h, ci.shrink_x, ci.forced_w)));
            };
            std::vector<FlexSolveItem> solve_items;
            solve_items.reserve(items.size());

            for (const Node* n : items) {
                ColItem ci;
                ci.node = n;
                if (n->is_text()) {
                    ci.align = st.align_items;
                    ci.laid = text_item_box(st, n, content_w, false);
                    ci.raw_basis = ci.laid ? ci.laid->border_box.h : 0.0f;
                    ci.min_h = ci.raw_basis;
                    ci.grow = 0.0f;
                    ci.shrink = 0.0f;
                } else {
                    const auto& cst = style_of(n);
                    ci.grow = cst.flex_grow;
                    ci.shrink = cst.flex_shrink;
                    ci.mar_t_auto = cst.margin.top.is_auto();
                    ci.mar_b_auto = cst.margin.bottom.is_auto();
                    ci.mar_l_auto = cst.margin.left.is_auto();
                    ci.mar_r_auto = cst.margin.right.is_auto();
                    ci.mar_t = ci.mar_t_auto ? 0.0f : len(cst.margin.top, content_w, cst.font_size);
                    ci.mar_b = ci.mar_b_auto ? 0.0f : len(cst.margin.bottom, content_w, cst.font_size);
                    ci.mar_l = ci.mar_l_auto ? 0.0f : len(cst.margin.left, content_w, cst.font_size);
                    ci.mar_r = ci.mar_r_auto ? 0.0f : len(cst.margin.right, content_w, cst.font_size);
                    ci.align = (cst.align_self != AlignItems::Auto) ? cst.align_self : st.align_items;
                    ci.shrink_x = ((several || ci.align != AlignItems::Stretch || ci.mar_l_auto || ci.mar_r_auto) && cst.width.is_auto());
                    // Controls, images and tables would take the width of their content
                    if (!ci.shrink_x && cst.width.is_auto() && (replaced(n) || (has_ratio_width(n, cst) && !cst.height.is_auto()) || cst.display == Display::Table || (fits_content(n) && !is_checkbox(n))))
                        ci.forced_w = std::max(0.0f, content_w - ci.mar_l - ci.mar_r);

                    float vpb = std::max(0.0f, len(cst.padding.top, content_w, cst.font_size)) +
                                std::max(0.0f, len(cst.padding.bottom, content_w, cst.font_size)) +
                                cst.border_top + cst.border_bottom;
                    ci.sides = vpb;
                    if (has_definite_h(cst.min_height, base_h)) {
                        ci.min_h = height_of(nullptr, cst, cst.min_height, std::max(0.0f, base_h), content_w);
                        if (cst.box_sizing == BoxSizing::ContentBox) ci.min_h += vpb;
                    }
                    if (has_definite_h(cst.max_height, base_h)) {
                        ci.max_h = height_of(nullptr, cst, cst.max_height, std::max(0.0f, base_h), content_w);
                        if (cst.box_sizing == BoxSizing::ContentBox) ci.max_h += vpb;
                    }
                    ci.min_h = std::max(ci.min_h, vpb);
                    if (ci.max_h < ci.min_h) ci.max_h = ci.min_h;

                    const bool has_explicit_basis = !cst.flex_basis.is_auto() && !cst.flex_basis.is_intrinsic() &&
                                                    has_definite_h(cst.flex_basis, base_h);
                    const bool has_def_height_basis = !has_explicit_basis && cst.flex_basis.is_auto() &&
                                                      has_definite_h(cst.height, base_h) &&
                                                      cst.display != Display::Table && n->tag != "table";
                    const bool definite = has_definite_h(cst.height, base_h);
                    ci.by_content = !has_explicit_basis && !has_def_height_basis;
                    const bool by_content = definite && !has_explicit_basis && !cst.flex_basis.is_auto(); // 7.2.3: also a percentage of no height
                    ci.has_def_basis = has_explicit_basis || has_def_height_basis || by_content;
                    auto natural_h = [&]() {
                        const int h_key = has_pct_height(cst)
                            ? (base_h >= 0.0f ? static_cast<int>(std::round(base_h)) : -2)
                            : -1;
                        const ColNatHKey nat_key{n, static_cast<int>(std::round(content_w)), h_key, ci.shrink_x ? uint8_t(1) : uint8_t(0)};
                        if (content_h >= 0.0f && (ci.grow > 0.0f || ci.shrink > 0.0f))
                            if (auto nit = col_nat_h_cache.find(nat_key); nit != col_nat_h_cache.end()) return nit->second;
                        ci.laid = layout_item(n, {content_w, base_h, ci.shrink_x, ci.forced_w}, ci.pending_abs, ci.pending_fixed);
                        const float h = ci.laid ? ci.laid->border_box.h : 0.0f;
                        col_nat_h_cache.emplace(nat_key, h);
                        return h;
                    };
                    // Automatic minimum size (CSS Flexbox L1 §4.5)
                    const bool auto_min = cst.min_height.is_auto() && !has_scroll_overflow(cst) && !definite;
                    if (definite && is_img(n) && cst.min_height.is_auto())
                        ci.min_h = std::min({picture_side(n, cst, true), height_of(nullptr, cst, cst.height, std::max(0.0f, base_h), content_w), ci.max_h});
                    if (by_content) {
                        ci.raw_basis = height_by_content(n, content_w, base_h, ci.shrink_x, ci.forced_w);
                    } else if (ci.has_def_basis) {
                        const Length& blen = has_explicit_basis ? cst.flex_basis : cst.height;
                        float b = height_of(nullptr, cst, blen, std::max(0.0f, base_h), content_w);
                        if (cst.box_sizing == BoxSizing::ContentBox) b += vpb;
                        ci.raw_basis = std::max(vpb, b);
                    } else {
                        ci.raw_basis = natural_h();
                    }
                    if (definite && cst.min_height.is_auto() && !has_scroll_overflow(cst) && !is_img(n)) {
                        const float own = height_of(nullptr, cst, cst.height, std::max(0.0f, base_h), content_w) + (cst.box_sizing == BoxSizing::ContentBox ? vpb : 0.0f);
                        ci.least_of = std::min(own, ci.max_h);
                        if (ci.raw_basis < ci.least_of - 0.5f) set_least(ci);
                    }
                    if (auto_min) ci.min_h = std::max(ci.min_h, std::min(ci.has_def_basis ? natural_h() : ci.raw_basis, ci.max_h));
                }
                solve_items.push_back({ci.raw_basis, ci.min_h, ci.max_h, ci.grow, ci.shrink, ci.mar_t + ci.mar_b, ci.sides});
                citems.push_back(std::move(ci));
            }

            auto lay_line = [&](std::vector<ColItem>& citems, std::vector<FlexSolveItem>& solve_items, float main_h, float line_x, float line_w) {
                float total_gap = (citems.size() > 1) ? row_gap * static_cast<float>(citems.size() - 1) : 0.0f;
                // CSS Flexbox L1 §9.4 / §9.7: an auto-height column flex container with a definite
                // max-height (or min-height) must still clamp its inner main size and resolve flexible
                // lengths (e.g. shrinking overflow:auto flex items inside a max-height modal dialog).
                float eff_main_h = main_h;
                if (eff_main_h < 0.0f) {
                    float sum_hypo = total_gap;
                    for (const auto& ci : citems) {
                        float h = std::clamp(ci.raw_basis, ci.min_h, std::max(ci.min_h, ci.max_h));
                        sum_hypo += h + ci.mar_t + ci.mar_b;
                    }
                    const float vpb = box.pad_t + box.pad_b + st.border_top + st.border_bottom;
                    float clamped_h = ratio_height(box, st);
                    if (clamped_h <= sum_hypo + 0.5f) clamped_h = -1.0f;
                    if (has_definite_h(st.max_height, container_containing_h)) {
                        float mh = height_of(box, st.max_height, std::max(0.0f, container_containing_h));
                        if (st.box_sizing == BoxSizing::BorderBox) mh = std::max(0.0f, mh - vpb);
                        if (std::max(sum_hypo, clamped_h) > mh + 0.5f) clamped_h = mh;
                    }
                    if (has_definite_h(st.min_height, container_containing_h)) {
                        float minh = height_of(box, st.min_height, std::max(0.0f, container_containing_h));
                        if (st.box_sizing == BoxSizing::BorderBox) minh = std::max(0.0f, minh - vpb);
                        if (clamped_h >= 0.0f) clamped_h = std::max(clamped_h, minh);
                        else if (sum_hypo < minh - 0.5f) clamped_h = minh;
                    }
                    if (clamped_h >= 0.0f) eff_main_h = clamped_h;
                }
                const bool has_main_h = (eff_main_h >= 0.0f);
                std::vector<float> target_h(citems.size(), 0.0f);
                if (has_main_h) {
                    float all = total_gap;
                    for (const auto& ci : citems) all += std::clamp(ci.raw_basis, ci.min_h, std::max(ci.min_h, ci.max_h)) + ci.mar_t + ci.mar_b;
                    if (all > eff_main_h + 0.01f) for (size_t i = 0; i < citems.size(); ++i) { // they shrink down to their content
                        if (citems[i].least_of < 0.0f || citems[i].shrink <= 0.0f) continue;
                        set_least(citems[i]);
                        solve_items[i].min_size = citems[i].min_h;
                    }
                    target_h = resolve_flex_lengths(solve_items, eff_main_h, total_gap);
                } else {
                    for (size_t i = 0; i < citems.size(); ++i) {
                        target_h[i] = std::clamp(citems[i].raw_basis, citems[i].min_h, std::max(citems[i].min_h, citems[i].max_h));
                    }
                }

                for (size_t i = 0; i < citems.size(); ++i) {
                    auto& ci = citems[i];
                    if (ci.node->is_text()) continue;
                    // When inflexible (grow==0 && shrink==0) and already laid out at natural height,
                    // skip any redundant forced-height pass.
                    if (ci.laid && !ci.has_def_basis && ci.grow == 0.0f && ci.shrink == 0.0f && !(base_h >= 0.0f && awaits_height(*ci.laid))) continue;
                    bool needs_forced = (has_main_h || ci.has_def_basis) &&
                                        (!ci.laid || std::fabs(target_h[i] - ci.laid->border_box.h) > 0.5f || (base_h >= 0.0f && awaits_height(*ci.laid)));
                    if (needs_forced) {
                        if (ci.laid && target_h[i] >= ci.laid->border_box.h && !box_depends_on_forced_h(*ci.laid)) {
                            // Growing block/leaf box whose layout does not depend on forced height: stretch in-place
                            float delta = target_h[i] - ci.laid->border_box.h;
                            ci.laid->border_box.h = target_h[i];
                            ci.laid->content_box.h += delta;
                        } else {
                            const float w = ci.forced_w < 0.0f && ci.shrink_x ? width_by_ratio(ci.node, style_of(ci.node), target_h[i], content_w) : ci.forced_w;
                            ci.laid = layout_item(ci.node, {content_w, has_main_h ? eff_main_h : base_h, ci.shrink_x, w, std::max(0.0f, target_h[i]), false, ci.by_content && base_h < 0.0f}, ci.pending_abs, ci.pending_fixed, std::move(ci.laid));
                        }
                    } else if (!ci.laid) {
                        ci.laid = layout_item(ci.node, {content_w, base_h, ci.shrink_x, ci.forced_w}, ci.pending_abs, ci.pending_fixed);
                    }
                }

                float used_h = total_gap;
                int auto_margins = 0;
                for (const auto& ci : citems) {
                    if (ci.laid) used_h += ci.laid->border_box.h + ci.mar_t + ci.mar_b;
                    if (ci.mar_t_auto) ++auto_margins;
                    if (ci.mar_b_auto) ++auto_margins;
                }
                const float rem = (eff_main_h >= 0.0f) ? eff_main_h - used_h : 0.0f;
                const float auto_m_share = (auto_margins > 0) ? std::max(0.0f, rem) / static_cast<float>(auto_margins) : 0.0f;

                float before = 0.0f, extra_gap = 0.0f;
                if (auto_margins == 0 || rem < 0.0f) { // without room automatic margins are 0
                    JustifyContent how = used_content(st.justify_content, rem, citems.size(), reversed, false);
                    if (reversed && how == JustifyContent::FlexStart) how = JustifyContent::FlexEnd; // placed from the top
                    else if (reversed && how == JustifyContent::FlexEnd) how = JustifyContent::FlexStart;
                    share_free_space(how, rem, citems.size(), before, extra_gap);
                }
                float y = content_y + before;

                for (size_t i = 0; i < citems.size(); ++i) {
                    auto& ci = citems[i];
                    if (!ci.laid) continue;
                    float mt = ci.mar_t_auto ? auto_m_share : ci.mar_t;
                    float mb = ci.mar_b_auto ? auto_m_share : ci.mar_b;
                    float item_w = ci.laid->border_box.w + ci.mar_l + ci.mar_r;
                    float ix = line_x + ci.mar_l;
                    ci.laid->auto_y = auto_m_share;
                    if (ci.mar_l_auto || ci.mar_r_auto) {
                        float free_x = std::max(0.0f, line_w - item_w);
                        ci.laid->auto_x = ci.mar_l_auto && ci.mar_r_auto ? free_x * 0.5f : free_x;
                        if (ci.mar_l_auto && ci.mar_r_auto) ix = line_x + free_x * 0.5f;
                        else if (ci.mar_l_auto) ix = line_x + free_x;
                        else ix = line_x + ci.mar_l;
                    } else {
                        // `start` is at the left here, or at the right from right to left
                        const float free_x = line_w - item_w;
                        AlignItems al = used_align(ci.align, free_x, st.flex_wrap == FlexWrap::WrapReverse);
                        if (al == AlignItems::Stretch && st.flex_wrap == FlexWrap::WrapReverse && !ci.node->is_text() && !ci.laid->style->width.is_auto()) al = AlignItems::FlexEnd;
                        const float off = al == AlignItems::Center ? free_x * 0.5f : al == AlignItems::FlexEnd ? free_x : 0.0f;
                        ix = line_x + (rtl ? free_x - off : off) + ci.mar_l;
                    }
                    float iy = y + mt;
                    place_item(ci.laid, ix, iy, ci.pending_abs, ci.pending_fixed);
                    y += mt + ci.laid->border_box.h + mb;
                    if (i + 1 < citems.size()) y += row_gap + extra_gap;
                    if (cur_pending_abs && !ci.pending_abs.empty())
                        cur_pending_abs->insert(cur_pending_abs->end(), ci.pending_abs.begin(), ci.pending_abs.end());
                    if (cur_pending_fixed && !ci.pending_fixed.empty())
                        cur_pending_fixed->insert(cur_pending_fixed->end(), ci.pending_fixed.begin(), ci.pending_fixed.end());
                    box.children.push_back(std::move(ci.laid));
                }
                return std::max(used_h, y - content_y);
            };

            // The highest item of the first line, or of the last one from the other side
            box.baseline_child = box.children.size();
            if (!several) {
                box.content_box.h = lay_line(citems, solve_items, content_h, content_x, content_w);
                return;
            }
            struct Line { std::vector<ColItem> items; std::vector<FlexSolveItem> solve; float w = 0.0f, h = 0.0f; };
            std::vector<Line> lines(1);
            for (size_t i = 0; i < citems.size(); ++i) {
                ColItem& ci = citems[i];
                const float h = std::clamp(ci.raw_basis, ci.min_h, std::max(ci.min_h, ci.max_h)) + ci.mar_t + ci.mar_b;
                if (!lines.back().items.empty() && lines.back().h + row_gap + h > limit_h + 0.5f) lines.emplace_back();
                Line& l = lines.back();
                l.h += h + (l.items.empty() ? 0.0f : row_gap);
                l.w = std::max(l.w, (ci.laid ? ci.laid->border_box.w : compute_intrinsic_width(ci.node, content_w)) + ci.mar_l + ci.mar_r);
                l.items.push_back(std::move(ci));
                l.solve.push_back(solve_items[i]);
            }
            float main_h = content_h, space = content_w - col_gap * static_cast<float>(lines.size() - 1), before = 0.0f, between = 0.0f;
            for (const Line& l : lines) {
                if (content_h < 0.0f) main_h = std::max(main_h, l.h);
                space -= l.w;
            }
            if (st.align_content == JustifyContent::Stretch) {
                for (Line& l : lines) l.w += std::max(0.0f, space) / static_cast<float>(lines.size());
            } else {
                share_free_space(used_content(st.align_content, space, lines.size(), st.flex_wrap == FlexWrap::WrapReverse, rtl), space, lines.size(), before, between);
            }
            float x = before;
            for (Line& l : lines) {
                for (ColItem& ci : l.items) {
                    if (ci.align != AlignItems::Stretch || !ci.shrink_x || ci.mar_l_auto || ci.mar_r_auto || ci.node->is_text()) continue;
                    ci.forced_w = std::max(0.0f, l.w - ci.mar_l - ci.mar_r);
                    ci.shrink_x = false;
                    if (ci.laid && std::fabs(ci.laid->border_box.w - ci.forced_w) > 0.5f) {
                        ci.laid.reset();
                        ci.pending_abs.clear();
                        ci.pending_fixed.clear();
                    }
                }
                const bool back = st.flex_wrap == FlexWrap::WrapReverse;
                if (back) box.baseline_child = box.children.size();
                const float at = back != rtl ? content_w - x - l.w : x;
                box.content_box.h = std::max(box.content_box.h, lay_line(l.items, l.solve, main_h, content_x + at, l.w));
                x += l.w + col_gap + between;
            }
            return;
        }

        // Row flex layout (CSS Flexbox L1 §9.2-9.7)
        struct FlexItem {
            const Node* node;
            float basis = 0, hypo = 0, grow = 0, shrink = 1, sides = 0;
            float min_w = 0, max_w = 1e9f;
            float mar_l = 0, mar_r = 0;
            bool  mar_l_auto = false, mar_r_auto = false;
            std::unique_ptr<LayoutBox> laid;
            std::vector<PendingOof> pending_abs;
            std::vector<PendingOof> pending_fixed;
        };
        // Border box height of an item that is stretched to a height known before, or -1 (CSS Flexbox 9.8)
        auto stretched_h = [&](const ComputedStyle& cst) {
            const AlignItems al = (cst.align_self != AlignItems::Auto) ? cst.align_self : st.align_items;
            if (content_h < 0.0f || al != AlignItems::Stretch || st.flex_wrap != FlexWrap::NoWrap ||
                !cst.height.is_auto() || cst.margin.top.is_auto() || cst.margin.bottom.is_auto()) return -1.0f;
            float h = std::max(0.0f, content_h - len(cst.margin.top, content_w, cst.font_size) - len(cst.margin.bottom, content_w, cst.font_size));
            const float vpb = std::max(0.0f, len(cst.padding.top, content_w, cst.font_size)) +
                              std::max(0.0f, len(cst.padding.bottom, content_w, cst.font_size)) + cst.border_top + cst.border_bottom;
            const float more = cst.box_sizing == BoxSizing::ContentBox ? vpb : 0.0f;
            if (has_definite_h(cst.max_height, base_h)) h = std::min(h, height_of(nullptr, cst, cst.max_height, base_h, content_w) + more);
            if (has_definite_h(cst.min_height, base_h)) h = std::max(h, height_of(nullptr, cst, cst.min_height, base_h, content_w) + more);
            return h;
        };
        std::vector<std::vector<FlexItem>> lines(1);
        float line_used = 0.0f;
        for (const Node* n : items) {
            FlexItem fi;
            fi.node = n;
            if (n->is_text()) {
                fi.min_w = compute_min_content_width(n, content_w);
                fi.basis = std::max(fi.min_w, text_item_width(n));
                fi.hypo = fi.basis;
            } else {
                const auto& cst = style_of(n);
                fi.grow = cst.flex_grow;
                fi.shrink = cst.flex_shrink;
                fi.mar_l_auto = cst.margin.left.is_auto();
                fi.mar_r_auto = cst.margin.right.is_auto();
                fi.mar_l = fi.mar_l_auto ? 0.0f : len(cst.margin.left, content_w, cst.font_size);
                fi.mar_r = fi.mar_r_auto ? 0.0f : len(cst.margin.right, content_w, cst.font_size);
                float hpb = std::max(0.0f, len(cst.padding.left, content_w, cst.font_size)) +
                            std::max(0.0f, len(cst.padding.right, content_w, cst.font_size)) +
                            cst.border_left + cst.border_right;
                fi.sides = hpb;
                if (!cst.max_width.is_auto() && !cst.max_width.is_intrinsic()) {
                    fi.max_w = width_of(cst, cst.max_width, content_w);
                    if (cst.box_sizing == BoxSizing::ContentBox) fi.max_w += hpb;
                } else if (cst.max_width.is_intrinsic()) {
                    fi.max_w = width_by_content(n, cst.max_width, content_w - fi.mar_l - fi.mar_r);
                }
                float by_ratio = -1.0f, ratio_w = -1.0f; // width of a stretched image from its height, and of a box with aspect-ratio
                float vpb = 0.0f;
                const bool ratio = has_ratio_width(n, cst);
                if (ratio) {
                    const bool whole = cst.ratio_of_border_box();
                    const float pb = vpb = std::max(0.0f, len(cst.padding.top, content_w, cst.font_size)) +
                                      std::max(0.0f, len(cst.padding.bottom, content_w, cst.font_size)) + cst.border_top + cst.border_bottom;
                    const float h = base_h >= 0.0f && has_definite_h(cst.height, base_h) ? height_of(nullptr, cst, cst.height, base_h, content_w) - (whole || cst.box_sizing != BoxSizing::BorderBox ? 0.0f : pb)
                                  : st.flex_wrap == FlexWrap::NoWrap ? stretched_h(cst) - (whole ? 0.0f : pb) : -1.0f;
                    if (h >= 0.0f) ratio_w = h * cst.aspect_ratio + (whole ? 0.0f : hpb);
                }
                if ((is_img(n) || n->tag == "svg") && st.flex_wrap == FlexWrap::NoWrap) {
                    float h = stretched_h(cst);
                    if (base_h >= 0.0f && is_pct_len(cst.height) && cst.width.is_auto())
                        h = height_of(nullptr, cst, cst.height, base_h, content_w) + (cst.box_sizing == BoxSizing::BorderBox ? 0.0f : std::max(0.0f, len(cst.padding.top, content_w, cst.font_size)) +
                            std::max(0.0f, len(cst.padding.bottom, content_w, cst.font_size)) + cst.border_top + cst.border_bottom);
                    by_ratio = width_by_ratio(n, cst, h, content_w);
                }
                if (!cst.min_width.is_auto()) {
                    if (cst.min_width.is_intrinsic()) {
                        fi.min_w = width_by_content(n, cst.min_width, content_w - fi.mar_l - fi.mar_r);
                    } else {
                        fi.min_w = width_of(cst, cst.min_width, content_w);
                        if (cst.box_sizing == BoxSizing::ContentBox) fi.min_w += hpb;
                    }
                } else {
                    // CSS Flexbox L1 §4.5: Implied (automatic) minimum size of flex items.
                    // Scroll containers (overflow != visible and != clip) have automatic minimum size 0;
                    // non-scroll containers use the content-based minimum size = min(content, specified).
                    const bool is_scroll_container =
                        (cst.overflow_x != Overflow::Visible && cst.overflow_x != Overflow::Clip) ||
                        (cst.overflow_y != Overflow::Visible && cst.overflow_y != Overflow::Clip);
                    if (!is_scroll_container) {
                        float auto_min = by_ratio >= 0.0f ? by_ratio : std::max(ratio_w, item_width(LeastContent, n, content_w));
                        if (ratio) auto_min = within_ratio_limits(nullptr, cst, auto_min, base_h, content_w, hpb, vpb);
                        if (!cst.width.is_auto() && !cst.width.is_intrinsic()) {
                            float spec_w = width_of(cst, cst.width, content_w);
                            if (cst.box_sizing == BoxSizing::ContentBox) spec_w += hpb;
                            auto_min = std::min(is_img(n) && by_ratio < 0.0f ? picture_side(n, cst, false) + hpb : auto_min, std::max(0.0f, spec_w));
                        }
                        fi.min_w = std::min(std::max(0.0f, auto_min), fi.max_w);
                    }
                }
                fi.min_w = std::max(fi.min_w, hpb);
                if (fi.max_w < fi.min_w) fi.max_w = fi.min_w;

                if (!cst.flex_basis.is_auto() && !cst.flex_basis.is_intrinsic()) {
                    fi.basis = width_of(cst, cst.flex_basis, content_w);
                    if (cst.box_sizing == BoxSizing::ContentBox) fi.basis += hpb;
                } else if (cst.flex_basis.is_intrinsic()) {
                    fi.basis = width_by_content(n, cst.flex_basis, content_w);
                } else if (!cst.width.is_auto() && !cst.width.is_intrinsic()) {
                    fi.basis = width_of(cst, cst.width, content_w);
                    if (cst.box_sizing == BoxSizing::ContentBox) fi.basis += hpb;
                } else if (by_ratio < 0.0f && ratio_w < 0.0f && (!cst.max_width.is_auto() || !cst.min_width.is_auto()) && !fills_room(n, cst)) { // 9.2.3: before its own limits
                    fi.basis = width_by_content(n, cst.width.is_auto() ? Length::max_content() : cst.width, content_w);
                    if (ratio) fi.basis = within_ratio_limits(nullptr, cst, fi.basis, base_h, content_w, hpb, vpb);
                } else if (cst.width.unit == Length::Unit::MinContent) {
                    fi.basis = item_width(LeastWidth, n, content_w);
                } else {
                    fi.basis = by_ratio >= 0.0f ? by_ratio : ratio_w >= 0.0f ? ratio_w : fills_room(n, cst) ? filled_width(n, cst, content_w, base_h, hpb)
                             : item_width(cst.width.unit != Length::Unit::FitContent ? WidthAlone : WidthInRoom, n, content_w); // 9.2.3: also if it does not fit
                    if (ratio) fi.basis = within_ratio_limits(nullptr, cst, fi.basis, base_h, content_w, hpb, vpb);
                }
                fi.basis = std::max(hpb, fi.basis);
                fi.hypo = std::clamp(fi.basis, fi.min_w, fi.max_w);
            }
            float needed = fi.hypo + fi.mar_l + fi.mar_r + (lines.back().empty() ? 0.0f : col_gap);
            if (st.flex_wrap != FlexWrap::NoWrap && !lines.back().empty() && line_used + needed > content_w + 0.5f) {
                lines.emplace_back();
                line_used = 0.0f;
                needed = fi.hypo + fi.mar_l + fi.mar_r;
            }
            line_used += needed;
            lines.back().push_back(std::move(fi));
        }

        struct LineSize { std::vector<float> target_w; float h = 0.0f, y = 0.0f, base = 0.0f; };
        std::vector<LineSize> sizes(lines.size());
        for (size_t li = 0; li < lines.size(); ++li) {
            auto& line = lines[li];
            float total_gap = (line.size() > 1) ? col_gap * static_cast<float>(line.size() - 1) : 0.0f;

            std::vector<FlexSolveItem> solve_items;
            solve_items.reserve(line.size());
            for (const auto& fi : line) {
                solve_items.push_back({fi.basis, fi.min_w, fi.max_w, fi.grow, fi.shrink, fi.mar_l + fi.mar_r, fi.sides});
            }
            std::vector<float> target_w = resolve_flex_lengths(solve_items, content_w, total_gap);

            float max_h = 0.0f, above = 0.0f, below = 0.0f;
            for (size_t i = 0; i < line.size(); ++i) {
                auto& fi = line[i];
                if (fi.node->is_text()) {
                    fi.laid = text_item_box(st, fi.node, std::max(1.0f, target_w[i]), true);
                } else {
                    // CSS Flexbox L1 §9.8: single-line flex container with definite cross size gives
                    // stretched auto-height items a definite cross size before laying out their children.
                    const auto& cst = style_of(fi.node);
                    const float forced_h = stretched_h(cst);
                    fi.laid = layout_item(fi.node, {content_w, base_h, false, std::max(0.0f, target_w[i]), forced_h, forced_h < 0.0f && stretches(fi.node, st)}, fi.pending_abs, fi.pending_fixed);
                }
                if (!fi.laid) continue;
                const float h = fi.laid->border_box.h + fi.laid->mar_t + fi.laid->mar_b;
                max_h = std::max(max_h, h);
                if (by_baseline(fi.node, st)) {
                    const float base = natural_baseline(*fi.laid);
                    above = std::max(above, base);
                    below = std::max(below, h - base);
                }
            }
            sizes[li] = {std::move(target_w), std::max(max_h, above + below), 0.0f, above};
        }

        // CSS Flexbox 9.4 step 8 and 9.6: the heights of the lines and where they are
        const float vpb = st.box_sizing == BoxSizing::BorderBox ? box.pad_t + box.pad_b + st.border_top + st.border_bottom : 0.0f;
        const float ch = std::max(0.0f, container_containing_h);
        const bool known_h = content_h >= 0.0f, back = st.flex_wrap == FlexWrap::WrapReverse;
        float lines_h = row_gap * static_cast<float>(lines.size() - 1);
        if (st.flex_wrap == FlexWrap::NoWrap) {
            float& h = sizes[0].h;
            if (known_h) h = content_h;
            else {
                h = std::max(h, ratio_height(box, st));
                if (has_definite_h(st.max_height, container_containing_h)) h = std::min(h, std::max(0.0f, height_of(box, st.max_height, ch) - vpb));
                if (has_definite_h(st.min_height, container_containing_h)) h = std::max(h, height_of(box, st.min_height, ch) - vpb);
            }
            lines_h = h;
        } else {
            for (const LineSize& l : sizes) lines_h += l.h;
            float inner_h = known_h ? content_h : std::max(lines_h, ratio_height(box, st)), first = 0.0f, between = 0.0f;
            if (!known_h && has_definite_h(st.max_height, container_containing_h)) inner_h = std::min(inner_h, std::max(0.0f, height_of(box, st.max_height, ch) - vpb));
            if (!known_h && has_definite_h(st.min_height, container_containing_h)) inner_h = std::max(inner_h, height_of(box, st.min_height, ch) - vpb);
            const float space = inner_h - lines_h;
            if (st.align_content == JustifyContent::Stretch) {
                for (LineSize& l : sizes) l.h += std::max(0.0f, space) / static_cast<float>(lines.size());
            } else {
                share_free_space(used_content(st.align_content, space, lines.size(), back, rtl), space, lines.size(), first, between);
            }
            float y = first;
            for (LineSize& l : sizes) {
                l.y = back ? inner_h - y - l.h : y;
                y += l.h + row_gap + between;
            }
        }

        box.baseline_child = SIZE_MAX;
        bool by_line = false; // an item with baseline alignment goes before the others
        for (size_t li = 0; li < lines.size(); ++li) {
            auto& line = lines[li];
            const std::vector<float>& target_w = sizes[li].target_w;
            const float line_cross_h = sizes[li].h, cur_y = content_y + sizes[li].y;
            const float total_gap = col_gap * static_cast<float>(line.size() - 1);
            float used_w = total_gap;
            int auto_margins = 0;
            for (const auto& fi : line) {
                if (fi.laid) used_w += fi.laid->border_box.w + fi.mar_l + fi.mar_r;
                if (fi.mar_l_auto) ++auto_margins;
                if (fi.mar_r_auto) ++auto_margins;
            }
            const float rem = content_w - used_w;
            const float auto_m_share = (auto_margins > 0) ? std::max(0.0f, rem) / static_cast<float>(auto_margins) : 0.0f;

            float before = 0.0f, extra_gap = 0.0f;
            if (auto_margins == 0 || rem < 0.0f) // without room automatic margins are 0
                share_free_space(used_content(st.justify_content, rem, line.size(), reversed, rtl, true), rem, line.size(), before, extra_gap);
            float x = content_x + before;

            for (size_t i = 0; i < line.size(); ++i) {
                auto& fi = line[i];
                if (!fi.laid) continue;
                float ml = fi.mar_l_auto ? auto_m_share : fi.mar_l;
                float mr = fi.mar_r_auto ? auto_m_share : fi.mar_r;
                float item_h = fi.laid->border_box.h + fi.laid->mar_t + fi.laid->mar_b;
                bool mt_auto = !fi.node->is_text() && fi.laid->style->margin.top.is_auto();
                bool mb_auto = !fi.node->is_text() && fi.laid->style->margin.bottom.is_auto();
                AlignItems al = (!fi.node->is_text() && fi.laid->style->align_self != AlignItems::Auto)
                    ? fi.laid->style->align_self : st.align_items;
                if (back && al == AlignItems::Stretch && !fi.node->is_text() && !fi.laid->style->height.is_auto()) al = AlignItems::FlexStart;
                al = used_align(al, line_cross_h - item_h, back);
                float iy = cur_y + fi.laid->mar_t;
                fi.laid->auto_x = auto_m_share;
                if (mt_auto || mb_auto) {
                    float free_y = std::max(0.0f, line_cross_h - item_h);
                    fi.laid->auto_y = mt_auto && mb_auto ? free_y * 0.5f : free_y;
                    if (mt_auto && mb_auto) iy = cur_y + free_y * 0.5f;
                    else if (mt_auto) iy = cur_y + free_y;
                    else iy = cur_y + fi.laid->mar_t;
                } else if (al == AlignItems::Baseline) {
                    iy = cur_y + sizes[li].base - natural_baseline(*fi.laid) + fi.laid->mar_t;
                } else if (al == AlignItems::Center) {
                    iy = cur_y + (line_cross_h - item_h) * 0.5f + fi.laid->mar_t;
                } else if (al == AlignItems::FlexEnd) {
                    iy = cur_y + (line_cross_h - item_h) + fi.laid->mar_t;
                } else if (al == AlignItems::Stretch && fi.laid->style->height.is_auto()) {
                    float dh = line_cross_h - item_h;
                    if (has_definite_h(fi.laid->style->max_height, base_h)) {
                        float mh = height_of(*fi.laid, fi.laid->style->max_height, std::max(0.0f, base_h));
                        if (fi.laid->style->box_sizing == BoxSizing::ContentBox)
                            mh += fi.laid->pad_t + fi.laid->pad_b + fi.laid->style->border_top + fi.laid->style->border_bottom;
                        dh = std::min(dh, mh - fi.laid->border_box.h);
                    }
                    if (dh < 0.0f && !fi.node->is_text()) {
                        // 9.4 step 11: an item higher than the line shrinks to it, but not below its minimum
                        const ComputedStyle& ist = fi.laid->style;
                        const float ipb = fi.laid->pad_t + fi.laid->pad_b + ist.border_top + ist.border_bottom;
                        float least = ipb;
                        if (has_definite_h(ist.min_height, base_h))
                            least = std::max(least, height_of(*fi.laid, ist.min_height, std::max(0.0f, base_h)) + (ist.box_sizing == BoxSizing::ContentBox ? ipb : 0.0f));
                        dh = std::min(0.0f, std::max(dh, least - fi.laid->border_box.h));
                    }
                    if (fi.node->is_text()) {
                        if (dh > 0.0f) { fi.laid->border_box.h += dh; fi.laid->content_box.h += dh; }
                    } else if (dh < -0.01f || (dh > 0.0f ? !grow_item(fi.laid, dh, fi.pending_abs, fi.pending_fixed) : !later && (lines.size() > 1 || stretched_h(fi.laid->style) < 0.0f) && awaits_height(*fi.laid))) {
                        // Clear pass-1 OOFs and recapture from stretched layout so fixed OOFs are never dropped or dangling
                        fi.laid = layout_item(fi.node, {content_w, base_h, false, std::max(0.0f, target_w[i]), fi.laid->border_box.h + dh}, fi.pending_abs, fi.pending_fixed, std::move(fi.laid));
                    }
                }
                if (mirrored) std::swap(ml, mr);
                float ix = x + ml;
                if (mirrored) ix = content_x + content_w - (ix - content_x) - fi.laid->border_box.w;
                place_item(fi.laid, ix, iy, fi.pending_abs, fi.pending_fixed);
                x += ml + fi.laid->border_box.w + mr;
                if (i + 1 < line.size()) x += col_gap + extra_gap;
                if (cur_pending_abs && !fi.pending_abs.empty())
                    cur_pending_abs->insert(cur_pending_abs->end(), fi.pending_abs.begin(), fi.pending_abs.end());
                if (cur_pending_fixed && !fi.pending_fixed.empty())
                    cur_pending_fixed->insert(cur_pending_fixed->end(), fi.pending_fixed.begin(), fi.pending_fixed.end());
                if (li == (back ? lines.size() - 1 : 0)) {
                    const bool aligned = by_baseline(fi.node, st) || (!fi.node->is_text() && fi.laid->style->align_self == AlignItems::LastBaseline);
                    if (box.baseline_child == SIZE_MAX || (!by_line && (aligned || reversed))) box.baseline_child = box.children.size();
                    by_line |= aligned;
                }
                box.children.push_back(std::move(fi.laid));
            }
        }
        box.content_box.h = lines_h;
    }

    // repeat(auto-fill | auto-fit): as many tracks as fit; auto-fit drops the columns after those that the items need
    static bool has_grid_repeats(const ComputedStyle& st) { return !st.grid->cols_repeat.tracks.empty() || !st.grid->rows_repeat.tracks.empty(); }
    void fit_grid_repeats(ComputedStyle& st, const std::vector<const Node*>& items, float w, float h, bool at_least = false) const {
        size_t spans = 0, last = 0;
        bool limit = !items.empty();
        const GridAxisLines no_lines{nullptr, nullptr, true, 0};
        for (const Node* n : items) {
            const auto& cst = style_of(n);
            int start = 0, span = 1;
            resolve_grid_axis(cst.grid->col_start, cst.grid->col_end, no_lines, start, span);
            limit &= cst.grid->col_start.line >= 0 && cst.grid->col_end.line >= 0 &&
                     cst.grid->col_start.name.empty() && cst.grid->col_end.name.empty() && cst.grid->area_name.empty();
            spans += static_cast<size_t>(std::max(1, span));
            last = std::max(last, static_cast<size_t>(std::max(0, start + span - 1)));
        }
        GridStyle& g = st.grid.edit();
        fit_grid_repeat(g.cols, g.cols_repeat, w, gap_of(st.col_gap, w, st), limit ? std::max(spans, last) : 0,
                        st.font_size, root_font, vw, vh, &g.col_lines, at_least);
        fit_grid_repeat(g.rows, g.rows_repeat, h, gap_of(st.row_gap, h, st), 0,
                        st.font_size, root_font, vw, vh, &g.row_lines);
    }

    static bool aligns_content(const ComputedStyle& st) { return st.align_content != JustifyContent::Stretch || (st.align_words & kAlignContentWord); }
    static bool on_row_baseline(const ComputedStyle& cell) {
        return aligns_content(cell) ? plain_align(cell.align_content) == JustifyContent::Baseline : cell.vertical_align == VerticalAlign::Baseline;
    }
    // CSS Align 5.1.1: how far down the content of a block or cell goes, with `room` beside it
    static float content_shift(JustifyContent val, float room) {
        if (room < 0.0f && !is_unsafe_align(val)) return 0.0f;
        const JustifyContent how = used_content(val, room, 1, false, false);
        return how == JustifyContent::FlexEnd ? room : how == JustifyContent::Center || how == JustifyContent::SpaceAround || how == JustifyContent::SpaceEvenly ? room * 0.5f : 0.0f;
    }

    // CSS 2.1 9.4.1: boxes that contain their floats and keep the margins of their children
    static bool is_bfc_root(const Node* n, const ComputedStyle& st) {
        return (st.display != Display::Block && st.display != Display::ListItem && st.display != Display::Inline) || st.flow_root || st.contain_layout || st.container_type != ContainerType::Normal || has_scroll_overflow(st) ||
               st.column_count > 0 || !st.column_width.is_auto() || st.float_mode != FloatMode::None || st.position == Position::Absolute ||
               st.position == Position::Fixed || aligns_content(st) || n->is_root_element() || n->tag == "fieldset" || fits_content(n) || replaced(n);
    }

    static bool has_forced_width(const Node* n, const ComputedStyle& st) { return !st.width.is_auto() || replaced(n) || fits_content(n); }

    // The margins that meet at the top of a block, as far as its first children show it (CSS 2.1 8.3.1)
    MarginSet top_margins(const Node* n, float w) {
        if (auto it = top_margins_of.find(n); it != top_margins_of.end()) return it->second;
        const auto& st = style_of(n);
        MarginSet m;
        if (!st.margin.top.is_auto()) m.add(len(st.margin.top, w, st.font_size));
        const auto zero = [&](const Length& l) { return l.is_auto() || len(l, w, st.font_size) <= 0.0f; };
        if (!is_bfc_root(n, st) && zero(st.padding.top) && st.border_top == 0.0f && !st.shown_before() && !stack_low()) {
            std::vector<const Node*> kids;
            collect_flow_children(n, kids);
            for (const Node* ch : kids) {
                if (ch->is_text()) {
                    if (trim_view(ch->text).empty()) continue;
                    break;
                }
                const auto& cst = style_of(ch);
                if (is_out_of_flow(cst) || cst.float_mode != FloatMode::None) continue;
                if (is_block_level(cst.display) && cst.clear_mode == ClearMode::None) m.add(top_margins(ch, w));
                break;
            }
        }
        top_margins_of.emplace(n, m);
        return m;
    }

    // CSS Align 4.4, 5.3: what a value means for this space. FlexStart is where the items or lines begin; `turned`: that is the end.
    // `across`: left and right are on this axis
    static JustifyContent used_content(JustifyContent val, float space, size_t n, bool turned, bool rtl, bool across = false) {
        JustifyContent how = plain_align(val);
        if (how == JustifyContent::Left || how == JustifyContent::Right)
            how = across && (how == JustifyContent::Right) != rtl ? JustifyContent::End : JustifyContent::Start;
        if (space < 0.0f && (is_safe_align(val) || how == JustifyContent::SpaceAround || how == JustifyContent::SpaceEvenly || how == JustifyContent::LastBaseline)) how = JustifyContent::Start;
        if (how == JustifyContent::Stretch || (how == JustifyContent::SpaceBetween && (space < 0.0f || n < 2))) return JustifyContent::FlexStart;
        if (how == JustifyContent::Baseline) return JustifyContent::FlexStart; // no lines or tracks share a baseline with others
        if (how == JustifyContent::LastBaseline) how = JustifyContent::End;
        if (how == JustifyContent::Start || how == JustifyContent::End)
            return (how == JustifyContent::End) != turned ? JustifyContent::FlexEnd : JustifyContent::FlexStart;
        return how;
    }

    // The same for an item: FlexStart is the start of the line here, whichever side the items begin at
    static AlignItems used_align(AlignItems val, float space, bool turned = false) {
        const AlignItems al = plain_align(val);
        if (is_safe_align(val) && space < 0.0f) return AlignItems::FlexStart;
        if (al == AlignItems::Start || al == AlignItems::SelfStart || al == AlignItems::Left) return AlignItems::FlexStart;
        if (al == AlignItems::End || al == AlignItems::SelfEnd || al == AlignItems::LastBaseline || al == AlignItems::Right) return AlignItems::FlexEnd;
        if (turned && al == AlignItems::FlexStart) return AlignItems::FlexEnd;
        if (turned && al == AlignItems::FlexEnd) return AlignItems::FlexStart;
        return al;
    }

    // For justify-*: FlexStart is the left and FlexEnd the right side here, or Center
    static AlignItems justify_at(AlignItems val, float space, bool rtl) {
        const AlignItems side = plain_align(val);
        const bool named = (side == AlignItems::Left || side == AlignItems::Right) && !(is_safe_align(val) && space < 0.0f);
        const AlignItems al = used_align(val, space);
        return named || !rtl || al == AlignItems::Center ? al : al == AlignItems::FlexEnd ? AlignItems::FlexStart : AlignItems::FlexEnd;
    }

    // CSS Align 5.3: the space before the first and between all of `n` lines or tracks
    static void share_free_space(JustifyContent how, float space, size_t n, float& before, float& between) {
        const float count = static_cast<float>(n);
        if (how == JustifyContent::Center) before = space * 0.5f;
        else if (how == JustifyContent::FlexEnd) before = space;
        else if (space <= 0.0f || n == 0) return;
        else if (how == JustifyContent::SpaceBetween && n > 1) between = space / (count - 1.0f);
        else if (how == JustifyContent::SpaceAround) before = (between = space / count) * 0.5f;
        else if (how == JustifyContent::SpaceEvenly) before = between = space / (count + 1.0f);
    }

    // Text that is an item of a flex or grid box; `fill`: it takes the whole width (CSS Flexbox 4)
    std::unique_ptr<LayoutBox> text_item_box(const ComputedStyle& st, const Node* tnode, float avail_w, bool fill) {
        auto tb = std::make_unique<LayoutBox>();
        tb->node = tnode;
        tb->dom_order = order_of(tnode);
        tb->style = st;
        ComputedStyle& own = tb->style.edit();
        own.position = Position::Static;
        own.z_index = 0;
        own.z_index_auto = true;
        own.opacity = 1.0f;
        own.filters.reset();
        own.backdrop_filters.reset();
        own.mix_blend_mode = BlendMode::Normal;
        own.mask = {};
        own.border_image = {};
        own.isolate = false;
        own.column_count = 0;
        own.column_width = Length::auto_len();
        own.column_rule_style = BorderStyle::None;
        own.column_span_all = false;
        own.break_inside_avoid = false;
        own.overflow = Overflow::Visible;
        own.overflow_x = Overflow::Visible;
        own.overflow_y = Overflow::Visible;
        own.clear_transform();
        own.background = Color::clear();
        own.bg = {};
        own.shadows.clear();
        own.border_top = own.border_right = own.border_bottom = own.border_left = 0;
        tb->border_box = {0, 0, avail_w, 0};
        tb->content_box = {0, 0, avail_w, 0};
        float h = layout_inline_group(*tb, {tnode}, 0, 0, avail_w);
        float max_r = 0.0f;
        for (const auto& r : tb->inline_runs) max_r = std::max(max_r, r.rect.x + r.rect.w);
        tb->border_box.w = tb->content_box.w = fill ? avail_w : std::min(avail_w, max_r);
        tb->border_box.h = tb->content_box.h = h;
        return tb;
    }

    static bool replaced(const Node* n) {
        return n->is_element() && (is_img(n) || n->tag == "video" || n->tag == "canvas" || n->tag == "iframe" || n->tag == "svg");
    }

    // CSS Align 9: auto margins win over the baseline
    bool by_baseline(const Node* item, const ComputedStyle& container) const {
        const ComputedStyle& st = style_of(item);
        const AlignItems al = item->is_element() && st.align_self != AlignItems::Auto ? st.align_self : container.align_items;
        return al == AlignItems::Baseline && !(item->is_element() && (st.margin.top.is_auto() || st.margin.bottom.is_auto()));
    }


    struct GridItem { const Node* node = nullptr; size_t col = 0, span = 1, row = 0, row_span = 1; };
    struct GridPlan { std::vector<GridItem> items; size_t ncols = 1, nrows = 0; };

    std::vector<const Node*> grid_items(const std::vector<const Node*>& children) const {
        std::vector<const Node*> items;
        for (const Node* ch : children) {
            if (ch->is_text() ? trim_view(ch->text).empty() : !ch->is_element() || style_of(ch).display == Display::None || is_out_of_flow(style_of(ch))) continue;
            items.push_back(ch);
        }
        std::stable_sort(items.begin(), items.end(), [&](const Node* a, const Node* b) { return style_of(a).order < style_of(b).order; });
        return items;
    }

    // CSS Grid 8.5: which cells the items get; the lines are those of the flow direction, the cross axis has a known count
    GridPlan plan_grid(const ComputedStyle& st, const std::vector<const Node*>& items, const SubgridTracks* sub = nullptr) const {
        const bool sg_cols = sub && sub->cols > 0, sg_rows = sub && sub->rows > 0;
        const size_t area_cols = static_cast<size_t>(st.grid->areas.cols), area_rows = static_cast<size_t>(st.grid->areas.rows);
        const size_t exp_cols = sg_cols ? sub->cols : std::max(st.grid->cols.size(), area_cols);
        const size_t exp_rows = sg_rows ? sub->rows : std::max(st.grid->rows.size(), area_rows);
        const GridAxisLines col_axis{sg_cols ? &sub->col_lines : &st.grid->col_lines, &st.grid->areas, true, static_cast<int>(exp_cols)};
        const GridAxisLines row_axis{sg_rows ? &sub->row_lines : &st.grid->row_lines, &st.grid->areas, false, static_cast<int>(exp_rows)};
        const bool by_col = st.grid->auto_flow_col;
        const bool cross_fixed = by_col ? sg_rows : sg_cols, main_fixed = by_col ? sg_cols : sg_rows;
        size_t cross = std::max<size_t>(1, by_col ? exp_rows : exp_cols);

        struct Span { size_t at = 0, n = 1; bool set = false; };
        std::vector<std::pair<Span, Span>> want(items.size()); // in the flow direction, across
        auto span_of = [](const GridLine& a, const GridLine& b, const GridAxisLines& axis) {
            constexpr int kMaxLine = 10000; // 5.4 allows a limit for the implicit grid
            int at = 0, n = 1;
            resolve_grid_axis(a, b, axis, at, n);
            return Span{static_cast<size_t>(std::clamp(at, 1, kMaxLine) - 1), static_cast<size_t>(std::clamp(n, 1, kMaxLine)), at > 0};
        };
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& cst = style_of(items[i]);
            auto& [along, over] = want[i];
            along = span_of(cst.grid->row_start, cst.grid->row_end, row_axis);
            over = span_of(cst.grid->col_start, cst.grid->col_end, col_axis);
            if (by_col) std::swap(along, over);
            if (!cross_fixed) cross = std::max(cross, over.at + over.n);
            else {
                over.at = std::min(over.at, cross - 1);
                over.n = std::min(over.n, cross - over.at);
            }
        }

        // Huge spans are cut, so that they cannot fill the memory
        const size_t longest = std::clamp<size_t>(4u * 1024u * 1024u / cross, 1u, 10000u);
        for (auto& [along, over] : want) {
            along.at = std::min(along.at, longest - 1);
            along.n = std::min(along.n, longest - along.at);
        }

        std::vector<std::vector<bool>> busy;
        std::vector<size_t> taken; // cells by line
        auto fits = [&](size_t at, size_t c, const Span& along, const Span& over) {
            for (size_t l = at; l < std::min(at + along.n, busy.size()); ++l)
                for (size_t k = c; k < std::min(c + over.n, busy[l].size()); ++k) if (busy[l][k]) return false;
            return true;
        };
        GridPlan plan;
        plan.items.resize(items.size());
        auto put = [&](size_t i, size_t at, size_t c) {
            const auto& [along, over] = want[i];
            if (busy.size() < at + along.n) {
                busy.resize(at + along.n);
                taken.resize(at + along.n);
            }
            for (size_t l = at; l < at + along.n; ++l) {
                if (busy[l].size() < c + over.n) busy[l].resize(c + over.n, false);
                for (size_t k = c; k < c + over.n; ++k) {
                    taken[l] += !busy[l][k];
                    busy[l][k] = true;
                }
            }
            plan.items[i] = by_col ? GridItem{items[i], at, along.n, c, over.n} : GridItem{items[i], c, over.n, at, along.n};
        };
        for (size_t i = 0; i < items.size(); ++i) if (want[i].first.set && want[i].second.set) put(i, want[i].first.at, want[i].second.at);
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& [along, over] = want[i];
            if (!along.set || over.set) continue;
            size_t c = 0;
            while (!fits(along.at, c, along, over)) ++c;
            if (cross_fixed && c + over.n > cross) c = 0;
            cross = std::max(cross, c + over.n);
            put(i, along.at, c);
        }
        size_t line = 0, c = 0, full = 0; // the lines before `full` have no room
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& [along, over] = want[i];
            if (along.set) continue;
            while (full < taken.size() && taken[full] >= cross) ++full;
            if (st.grid->auto_flow_dense) {
                line = full;
                c = 0;
            }
            if (over.set) {
                if (over.at < c) ++line;
                c = over.at;
                while (!fits(line, c, along, over)) ++line;
            } else {
                while (c + over.n > cross || !fits(line, c, along, over)) {
                    if (c + over.n >= cross) { c = 0; ++line; }
                    else ++c;
                }
            }
            put(i, line, c);
            c += over.n;
        }
        if (main_fixed) { // CSS Grid 2 9: a subgrid has no implicit tracks
            const size_t n = by_col ? exp_cols : exp_rows;
            for (GridItem& it : plan.items) {
                size_t& at = by_col ? it.col : it.row;
                size_t& span = by_col ? it.span : it.row_span;
                at = std::min(at, n - 1);
                span = std::min(span, n - at);
            }
        }
        plan.ncols = std::max<size_t>(1, exp_cols);
        plan.nrows = exp_rows;
        for (const GridItem& it : plan.items) {
            plan.ncols = std::max(plan.ncols, it.col + it.span);
            plan.nrows = std::max(plan.nrows, it.row + it.row_span);
        }
        return plan;
    }

    // CSS Grid 2 9: the names of the lines in a subgrid, those of its parent with the edges of the areas there, and its own
    static GridLineNameList subgrid_lines(const GridLineNameList* parent, const GridAreas& areas, const GridLineNameList& own, bool cols, size_t at, size_t span) {
        GridLineNameList out(span + 1);
        for (size_t l = 0; l <= span; ++l) {
            if (parent && at + l < parent->size()) out[l] = (*parent)[at + l];
            if (l < own.size()) out[l].insert(out[l].end(), own[l].begin(), own[l].end());
        }
        for (const auto& [name, rect] : areas) {
            const size_t from = static_cast<size_t>((cols ? rect.col_start : rect.row_start) - 1), to = from + static_cast<size_t>(cols ? rect.col_span : rect.row_span);
            if (to <= at || from >= at + span) continue;
            out[std::max(from, at) - at].push_back(name + "-start");
            out[std::min(to, at + span) - at].push_back(name + "-end");
        }
        return out;
    }

    static bool is_subgrid(const ComputedStyle& st, bool cols) {
        return (st.display == Display::Grid || st.display == Display::InlineGrid) && (cols ? st.grid->subgrid_cols : st.grid->subgrid_rows);
    }

    static std::vector<GridTrack> grid_tracks(const std::vector<GridTrack>& listed, const std::vector<GridTrack>& implicit, size_t n) {
        std::vector<GridTrack> out = listed;
        out.resize(std::min(n, out.size()));
        for (size_t i = 0; out.size() < n; ++i) out.push_back(implicit.empty() ? GridTrack{} : implicit[i % implicit.size()]);
        return out;
    }

    // What an item asks of the tracks it is in: its least, min-content and max-content size with margins (CSS Grid 6.6, 12.5)
    struct TrackNeed { size_t at, span; float least, min, max; };

    // CSS Grid 12.3 to 12.8; avail < 0: the size depends on the content, but is not below floor, and fr not above ceiling; tight: for a min-content size
    std::vector<float> size_tracks(const std::vector<GridTrack>& defs, float gap, float avail, float floor, float font, bool stretch, bool tight,
                                   std::vector<TrackNeed>& needs, float ceiling = std::numeric_limits<float>::infinity()) const {
        constexpr float kInf = std::numeric_limits<float>::infinity();
        enum class Kind : uint8_t { Fixed, Auto, Min, Max };
        struct Track {
            float base = 0.0f, limit = kInf, fr = -1.0f, fit = kInf;
            Kind lo = Kind::Fixed, hi = Kind::Fixed;
            bool open = false; // the limit was infinite until now, 12.5 "infinitely growable"
        };
        const size_t n = defs.size();
        std::vector<Track> t(n);
        auto px = [&](const Length& l) { return std::max(0.0f, len(l, std::max(0.0f, avail), font)); };
        auto kind = [](const Length& l) { return l.unit == Length::Unit::MinContent ? Kind::Min : l.unit == Length::Unit::MaxContent ? Kind::Max : Kind::Auto; };
        for (size_t i = 0; i < n; ++i) {
            const GridTrack& def = defs[i];
            const Length& hi = def.max_len;
            const bool fit = hi.unit == Length::Unit::FitContent;
            const Length lo = def.is_minmax ? def.min_len : hi.unit == Length::Unit::Fr || fit ? Length::auto_len() : hi;
            if (lo.unit != Length::Unit::Fr && has_definite_h(lo, avail)) t[i].base = px(lo);
            else t[i].lo = kind(lo);
            if (hi.unit == Length::Unit::Fr) t[i].fr = std::max(0.0f, hi.value);
            else if (has_definite_h(hi, avail)) t[i].limit = std::max(t[i].base, px(hi));
            else {
                t[i].hi = fit ? Kind::Max : kind(hi);
                if (fit && has_definite_h(def.min_len, avail)) t[i].fit = px(def.min_len);
            }
        }
        auto crosses_fr = [&](const TrackNeed& need) {
            for (size_t i = need.at; i < need.at + need.span; ++i) if (t[i].fr >= 0.0f) return true;
            return false;
        };
        auto gaps_in = [&](size_t span) { return gap * static_cast<float>(span ? span - 1 : 0); };
        // Shares `extra` out equally, but no track gets more than its room; returns what is left
        std::vector<float> plus(n, 0.0f), most(n, 0.0f);
        auto share = [&](std::vector<size_t> to, float extra, auto&& room) {
            while (extra > 0.001f && !to.empty()) {
                float part = extra / static_cast<float>(to.size());
                for (size_t i : to) part = std::min(part, room(i));
                for (size_t i : to) plus[i] += part;
                extra -= part * static_cast<float>(to.size());
                to.erase(std::remove_if(to.begin(), to.end(), [&](size_t i) { return room(i) <= 0.001f; }), to.end());
            }
            return extra;
        };

        for (const TrackNeed& need : needs) {
            if (need.span != 1) continue;
            Track& k = t[need.at];
            if (k.lo != Kind::Fixed) k.base = std::max(k.base, k.lo == Kind::Max ? need.max : k.lo == Kind::Min ? need.min : need.least);
            if (k.hi != Kind::Fixed) k.limit = std::max(k.limit == kInf ? 0.0f : k.limit, k.hi == Kind::Min ? need.min : std::min(need.max, k.fit));
        }
        for (Track& k : t) k.limit = std::max(k.limit, k.base);

        // Items over several tracks: the short ones first, and those with flexible tracks last
        std::stable_sort(needs.begin(), needs.end(), [&](const TrackNeed& a, const TrackNeed& b) {
            const bool fa = a.span > 1 && crosses_fr(a), fb = b.span > 1 && crosses_fr(b);
            return fa != fb ? fb : a.span < b.span;
        });
        for (size_t first = 0, end; first < needs.size(); first = end) {
            const bool fr = crosses_fr(needs[first]);
            for (end = first + 1; end < needs.size() && needs[end].span == needs[first].span && crosses_fr(needs[end]) == fr;) ++end;
            if (needs[first].span == 1) continue;
            // Least sizes, min-content and max-content for the sizes, then min-content and max-content for the limits
            for (int pass = 0; pass < 5; ++pass) {
                const bool limits = pass > 2;
                std::fill(most.begin(), most.end(), 0.0f);
                for (size_t j = first; j < end; ++j) {
                    const TrackNeed& need = needs[j];
                    std::vector<size_t> to, beyond;
                    float extra = (pass == 0 ? need.least : pass == 1 || pass == 3 ? need.min : need.max) - gaps_in(need.span);
                    for (size_t i = need.at; i < need.at + need.span; ++i) {
                        const Track& k = t[i];
                        extra -= limits && k.limit != kInf ? k.limit : k.base;
                        if (fr && k.fr < 0.0f) continue;
                        const Kind kd = limits ? k.hi : k.lo;
                        if (kd == Kind::Fixed || (pass == 1 && kd == Kind::Auto) || (pass == 2 && kd != Kind::Max) || (pass == 4 && kd == Kind::Min)) continue;
                        to.push_back(i);
                        if (limits ? k.open : k.hi != Kind::Fixed) beyond.push_back(i);
                    }
                    if (extra <= 0.0f || to.empty()) continue;
                    std::fill(plus.begin(), plus.end(), 0.0f);
                    if (fr) {
                        float sum = 0.0f;
                        for (size_t i : to) sum += t[i].fr;
                        for (size_t i : to) plus[i] = extra * (sum > 0.0f ? t[i].fr / sum : 1.0f / static_cast<float>(to.size()));
                    } else {
                        if (!limits) extra = share(to, extra, [&](size_t i) { return t[i].limit - t[i].base - plus[i]; });
                        const std::vector<size_t>& rest = beyond.empty() ? to : beyond;
                        if (pass == 4) extra = share(rest, extra, [&](size_t i) { return t[i].fit - t[i].limit - plus[i]; });
                        else share(rest, extra, [](size_t) { return kInf; });
                    }
                    for (size_t i : to) most[i] = std::max(most[i], plus[i]);
                }
                for (size_t i = 0; i < n; ++i) {
                    Track& k = t[i];
                    if (!limits) k.base += most[i];
                    else if (k.limit != kInf) k.limit += most[i];
                    else if (k.hi != Kind::Fixed && most[i] > 0.0f) {
                        k.limit = k.base + most[i];
                        k.open = pass == 3;
                    }
                    k.limit = std::max(k.limit, k.base);
                }
            }
            for (Track& k : t) k.open = false;
        }
        for (Track& k : t) if (k.limit == kInf) k.limit = k.base; // also the flexible ones: they do not grow here

        auto total = [&]() {
            float sum = gaps_in(n);
            for (const Track& k : t) sum += k.base;
            return sum;
        };
        if (avail >= 0.0f) {
            std::vector<size_t> to;
            for (size_t i = 0; i < n; ++i) if (t[i].limit > t[i].base) to.push_back(i);
            std::fill(plus.begin(), plus.end(), 0.0f);
            share(to, avail - total(), [&](size_t i) { return t[i].limit - t[i].base - plus[i]; });
            for (size_t i = 0; i < n; ++i) t[i].base += plus[i];
        } else if (!tight) {
            for (Track& k : t) k.base = k.limit;
        }

        // 12.7.1: the size of one fr for the tracks of [first, end) in `space`
        auto fr_size = [&](size_t first, size_t end, float space) {
            std::vector<bool> stiff(end - first, false);
            while (true) {
                float rest = space, sum = 0.0f;
                for (size_t i = first; i < end; ++i) {
                    if (t[i].fr < 0.0f || stiff[i - first]) rest -= t[i].base;
                    else sum += t[i].fr;
                }
                if (sum <= 0.0f) return 0.0f; // as Blink; only tracks of 0fr
                const float size = std::max(0.0f, rest) / std::max(1.0f, sum);
                bool again = false;
                for (size_t i = first; i < end; ++i) {
                    if (t[i].fr < 0.0f || stiff[i - first] || t[i].fr * size >= t[i].base) continue;
                    stiff[i - first] = again = true;
                }
                if (!again) return size;
            }
        };
        if (std::any_of(t.begin(), t.end(), [](const Track& k) { return k.fr >= 0.0f; })) {
            float size = 0.0f;
            if (avail >= 0.0f) size = fr_size(0, n, avail - gaps_in(n));
            else if (!tight) {
                for (const Track& k : t) if (k.fr >= 0.0f) size = std::max(size, k.base / std::max(1.0f, k.fr));
                for (const TrackNeed& need : needs) if (crosses_fr(need)) size = std::max(size, fr_size(need.at, need.at + need.span, need.max - gaps_in(need.span)));
                float sum = gaps_in(n);
                for (const Track& k : t) sum += std::max(k.base, k.fr * size);
                if (sum < floor || sum > ceiling) size = fr_size(0, n, std::max(floor, std::min(sum, ceiling)) - gaps_in(n));
            }
            for (Track& k : t) if (k.fr >= 0.0f) k.base = std::max(k.base, k.fr * size);
        }
        if (stretch) {
            const float free = (avail >= 0.0f ? avail : floor) - total();
            float count = 0.0f;
            for (const GridTrack& def : defs) count += def.max_len.is_auto() ? 1.0f : 0.0f;
            for (size_t i = 0; i < n; ++i) if (defs[i].max_len.is_auto() && free > 0.0f) t[i].base += free / count;
        }
        std::vector<float> out;
        for (const Track& k : t) out.push_back(k.base);
        return out;
    }

    // Where a subgrid is in the tracks of its parent, and what it has around its own items there
    struct SubgridEdges { size_t at = 0; float before = 0.0f, after = 0.0f, gap = 0.0f; };

    // The items of a grid and of the subgrids in it; `st` and `defs` are those of the grid with the tracks (CSS Grid 2 9)
    void add_column_needs(const ComputedStyle& st, const std::vector<GridTrack>& defs, const SubgridEdges& in, const GridLineNameList* lines, const GridAreas& areas,
                          const GridPlan& plan, float avail, float max_w, bool tight, int depth, std::vector<TrackNeed>& needs) {
        for (const GridItem& it : plan.items) {
            const auto& cst = style_of(it.node);
            const bool first = it.col == 0, last = it.col + it.span == plan.ncols;
            const float mar = (cst.margin.left.is_auto() ? 0.0f : len(cst.margin.left, max_w, cst.font_size)) + (first ? in.before : in.gap) +
                              (cst.margin.right.is_auto() ? 0.0f : len(cst.margin.right, max_w, cst.font_size)) + (last ? in.after : in.gap);
            if (it.node->is_element() && is_subgrid(cst, true) && depth <= 32) {
                std::vector<const Node*> kids;
                collect_flow_children(it.node, kids);
                if (const std::vector<const Node*> items = grid_items(kids); !items.empty()) {
                    SubgridTracks names;
                    names.cols = it.span;
                    names.col_lines = subgrid_lines(lines, areas, cst.grid->col_lines, true, it.col, it.span);
                    const auto side = [&](const Length& margin, const Length& padding, float border) {
                        return (margin.is_auto() ? 0.0f : len(margin, max_w, cst.font_size)) + std::max(0.0f, len(padding, max_w, cst.font_size)) + border;
                    };
                    SubgridEdges edges;
                    edges.at = in.at + it.col;
                    edges.before = (first ? in.before : in.gap) + side(cst.margin.left, cst.padding.left, cst.border_left);
                    edges.after = (last ? in.after : in.gap) + side(cst.margin.right, cst.padding.right, cst.border_right);
                    edges.gap = in.gap + (cst.col_gap_explicit ? (gap_of(cst.col_gap, avail, cst) - gap_of(st.col_gap, avail, st)) * 0.5f : 0.0f);
                    add_column_needs(st, defs, edges, &names.col_lines, cst.grid->areas, plan_grid(cst, items, &names), avail, max_w, tight, depth + 1, needs);
                    continue;
                }
            }
            bool any = false, by_max = false, flexible = false, bounded = true;
            float room = gap_of(st.col_gap, avail, st) * static_cast<float>(it.span - 1);
            for (size_t c = in.at + it.col; c < in.at + it.col + it.span; ++c) {
                const GridTrack& def = defs[c];
                const bool fr = def.max_len.unit == Length::Unit::Fr, fixed = !fr && has_definite_h(def.max_len, avail);
                any |= !def.is_minmax ? !fixed : !has_definite_h(def.min_len, avail) || (!fixed && !fr);
                by_max |= fr ? avail < 0.0f && !tight : !fixed && def.max_len.unit != Length::Unit::MinContent;
                by_max |= def.is_minmax && def.min_len.unit == Length::Unit::MaxContent;
                flexible |= fr;
                bounded &= fixed;
                if (fixed) room += len(def.max_len, std::max(0.0f, avail), st.font_size);
            }
            if (!any && !by_max) continue;
            const float mn = depth ? compute_min_content_width(it.node, max_w, depth) : item_width(LeastWidth, it.node, max_w);
            const float mx = by_max ? std::max(mn, depth ? compute_intrinsic_width(it.node, max_w, depth, true) : item_width(WidthAlone, it.node, max_w)) : mn;
            float least = mn;
            if (it.node->is_element() && !replaced(it.node) && (cst.width.is_auto() || is_pct_len(cst.width))) {
                const float edges = std::max(0.0f, len(cst.padding.left, max_w, cst.font_size)) + std::max(0.0f, len(cst.padding.right, max_w, cst.font_size)) +
                                    cst.border_left + cst.border_right;
                if (has_definite_h(cst.min_width, avail)) least = std::max(edges, width_of(cst, cst.min_width, max_w) + (cst.box_sizing == BoxSizing::ContentBox ? edges : 0.0f));
                else if (has_scroll_overflow(cst) || (it.span > 1 && flexible)) least = edges;
                else if (bounded) least = std::max(edges, std::min(mn, room - mar));
            }
            needs.push_back({in.at + it.col, it.span, std::max(0.0f, std::min(least, mx) + mar), std::max(0.0f, mn + mar), std::max(0.0f, mx + mar)});
        }
    }

    // Widths of the columns; avail < 0: for the max-content width of the grid, or its min-content width if tight
    std::vector<float> size_grid_columns(const ComputedStyle& st, const GridPlan& plan, float avail, float max_w, bool tight, int depth) {
        const std::vector<GridTrack> defs = grid_tracks(st.grid->cols, st.grid->auto_cols, plan.ncols);
        const bool stretch = st.justify_content == JustifyContent::Stretch;
        std::vector<TrackNeed> needs;
        add_column_needs(st, defs, {}, &st.grid->col_lines, st.grid->areas, plan, avail, max_w, tight, depth, needs);
        return size_tracks(defs, gap_of(st.col_gap, avail, st), avail, 0.0f, st.font_size, stretch && avail >= 0.0f, tight, needs);
    }

    // Without padding and border
    float grid_content_width(const ComputedStyle& st, const Node* node, float max_w, bool tight, int depth, bool repeats_set = false) {
        std::vector<const Node*> kids;
        collect_flow_children(node, kids);
        const std::vector<const Node*> items = grid_items(kids);
        // CSS Grid 7.2.3.2: with limits alone it repeats up to the largest or at least as wide as the smallest
        const bool most = !st.max_width.is_auto() && !st.max_width.is_intrinsic() && !is_pct_len(st.max_width), least = !st.min_width.is_auto() && !st.min_width.is_intrinsic() && !is_pct_len(st.min_width) && len(st.min_width, 0.0f, st.font_size) > 0.0f;
        if (!st.grid->cols_repeat.tracks.empty() && (most || least) && !repeats_set) {
            const Length& l = most ? st.max_width : st.min_width;
            const float sides = st.box_sizing == BoxSizing::BorderBox ? paddings_w(st, 0.0f) + st.border_left + st.border_right : 0.0f;
            ComputedStyle own = st;
            fit_grid_repeats(own, items, std::max(0.0f, len(l, 0.0f, st.font_size) - sides), -1.0f, !most);
            return grid_content_width(own, node, max_w, tight, depth, true);
        }
        const GridPlan plan = plan_grid(st, items);
        float sum = gap_of(st.col_gap, 0.0f, st) * static_cast<float>(plan.ncols - 1);
        for (float w : size_grid_columns(st, plan, -1.0f, max_w, tight, depth)) sum += w;
        return sum;
    }

    void layout_grid(LayoutBox& box, float content_x, float content_y, float content_w, float content_h, float min_content_h, float max_content_h,
                     std::vector<DeferredOof>& out_of_flow, const SubgridTracks* subgrid = nullptr) {
        const bool later = std::exchange(stretched_later, nullptr) == box.node;
        std::vector<const Node*> children;
        collect_flow_children(box.node, children);
        for (const Node* ch : children)
            if (ch->is_element() && style_of(ch).display != Display::None && is_out_of_flow(style_of(ch))) out_of_flow.push_back({ch, 0.0f, 0.0f});
        const std::vector<const Node*> items = grid_items(children);
        if (has_grid_repeats(box.style)) fit_grid_repeats(box.style.edit(), items, content_w, content_h);
        const ComputedStyle& st = *box.style;
        const bool sg_cols = (subgrid && subgrid->has_cols && !subgrid->col_w.empty());
        const bool sg_rows = (subgrid && subgrid->has_rows && !subgrid->row_h.empty());
        const float eff_col_gap = sg_cols ? subgrid->col_gap : gap_of(st.col_gap, content_w, st);
        float eff_row_gap = sg_rows ? subgrid->row_gap : gap_of(st.row_gap, content_h, st);

        if (items.empty() && sg_rows) {
            float total_h = (subgrid->row_h.size() > 1)
                ? eff_row_gap * static_cast<float>(subgrid->row_h.size() - 1) : 0.0f;
            for (float rh : subgrid->row_h) total_h += rh;
            box.content_box.h = std::max(0.0f, total_h - (box.pad_t + box.pad_b + st.border_top + st.border_bottom));
            last_grid_row_h = subgrid->row_h;
            return;
        }

        const GridLineNameList* active_col_lines = subgrid && subgrid->cols ? &subgrid->col_lines : &st.grid->col_lines;
        const GridLineNameList* active_row_lines = subgrid && subgrid->rows ? &subgrid->row_lines : &st.grid->row_lines;
        const GridPlan plan = plan_grid(st, items, subgrid);
        const size_t ncols = plan.ncols, nrows = plan.nrows;

        struct Placed : GridItem {
            std::unique_ptr<LayoutBox> box;
            bool needs_sg_row_pass2 = false;
            std::vector<float> pass1_row_h;
            std::vector<PendingOof> pending_abs;
            std::vector<PendingOof> pending_fixed;
            float given_h = -1.0f; // of the area, as far as known before the rows were
            float forced_w = -1.0f;
            bool by_sub_rows = false; // its rows are measured one by one
            float shim = 0.0f; // above the item, to the common baseline of the row
        };
        std::vector<Placed> placed(plan.items.size());
        for (size_t i = 0; i < placed.size(); ++i) static_cast<GridItem&>(placed[i]) = plan.items[i];

        const bool rtl = st.direction == Direction::Rtl;
        std::vector<float> col_w, col_x(ncols, content_x); // as if the first column were at the left
        float extra_cgap = 0.0f;
        if (sg_cols) {
            col_w = subgrid->col_w;
            // Subgrid's own border & padding eat into outer track edges so internal lines align with parent grid
            col_w.front() = std::max(0.0f, col_w.front() - (rtl ? box.pad_r + st.border_right : box.pad_l + st.border_left));
            col_w.back() = std::max(0.0f, col_w.back() - (rtl ? box.pad_l + st.border_left : box.pad_r + st.border_right));
        } else {
            col_w = size_grid_columns(st, plan, content_w, content_w, false, 0);
            float free_w = content_w - eff_col_gap * static_cast<float>(ncols - 1);
            for (float w : col_w) free_w -= w;
            float before = 0.0f;
            share_free_space(used_content(st.justify_content, free_w, ncols, false, rtl, true), free_w, ncols, before, extra_cgap);
            col_x[0] += before;
        }
        for (size_t c = 1; c < ncols; ++c) col_x[c] = col_x[c - 1] + col_w[c - 1] + eff_col_gap + extra_cgap;

        const std::vector<GridTrack> rows = grid_tracks(st.grid->rows, st.grid->auto_rows, nrows);
        std::vector<float> row_h(nrows, 0.0f);
        std::vector<bool> row_explicit_fixed(nrows, false);
        if (sg_rows) {
            for (size_t r = 0; r < nrows && r < subgrid->row_h.size(); ++r) {
                row_h[r] = subgrid->row_h[r];
                row_explicit_fixed[r] = true;
            }
            if (!row_h.empty()) {
                row_h.front() = std::max(0.0f, row_h.front() - (box.pad_t + st.border_top));
                row_h.back() = std::max(0.0f, row_h.back() - (box.pad_b + st.border_bottom));
            }
        } else {
            for (size_t r = 0; r < nrows; ++r) {
                const GridTrack& rt = rows[r];
                if (!rt.is_minmax && rt.max_len.unit != Length::Unit::Fr && has_definite_h(rt.max_len, content_h)) {
                    row_h[r] = std::max(0.0f, len(rt.max_len, std::max(0.0f, content_h), st.font_size));
                    row_explicit_fixed[r] = true;
                }
            }
        }

        // CSS Grid 2 9: where the subgrid has another gap, its tracks end in the middle of the gap of the parent as before
        const auto fit_gap = [](std::vector<float>& tracks, float more) {
            for (size_t i = 0; i < tracks.size(); ++i) tracks[i] = std::max(0.0f, tracks[i] + (i > 0 ? more : 0.0f) + (i + 1 < tracks.size() ? more : 0.0f));
        };
        auto build_child_subgrid = [&](const Placed& pl, const ComputedStyle& cst,
                                       float item_w, float mar_l, float mar_r,
                                       bool allow_rows, float rgap_for_child, SubgridTracks& out_sg) -> bool {
            const bool is_grid_item = (cst.display == Display::Grid || cst.display == Display::InlineGrid);
            if (!is_grid_item || (!cst.grid->subgrid_cols && !cst.grid->subgrid_rows)) return false;
            out_sg = {};
            if (cst.grid->subgrid_cols) {
                out_sg.cols = pl.span;
                out_sg.col_lines = subgrid_lines(active_col_lines, st.grid->areas, cst.grid->col_lines, true, pl.col, pl.span);
            }
            if (cst.grid->subgrid_rows) {
                out_sg.rows = pl.row_span;
                out_sg.row_lines = subgrid_lines(active_row_lines, st.grid->areas, cst.grid->row_lines, false, pl.row, pl.row_span);
            }
            if (cst.grid->subgrid_cols && pl.col + pl.span <= ncols) {
                out_sg.has_cols = true;
                out_sg.col_gap = cst.col_gap_explicit ? gap_of(cst.col_gap, item_w, cst) : (eff_col_gap + extra_cgap);
                out_sg.col_w.reserve(pl.span);
                for (size_t c = 0; c < pl.span; ++c) out_sg.col_w.push_back(col_w[pl.col + c]);
                fit_gap(out_sg.col_w, (eff_col_gap + extra_cgap - out_sg.col_gap) * 0.5f);
                if (!out_sg.col_w.empty()) {
                    out_sg.col_w.front() = std::max(0.0f, out_sg.col_w.front() - (rtl ? mar_r : mar_l));
                    out_sg.col_w.back() = std::max(0.0f, out_sg.col_w.back() - (rtl ? mar_l : mar_r));
                }
            }
            if (allow_rows && cst.grid->subgrid_rows && pl.row + pl.row_span <= nrows) {
                out_sg.has_rows = true;
                out_sg.row_gap = cst.row_gap_explicit ? gap_of(cst.row_gap, 0.0f, cst) : rgap_for_child;
                out_sg.row_h.reserve(pl.row_span);
                float mar_t = cst.margin.top.is_auto() ? 0.0f : len(cst.margin.top, item_w, cst.font_size);
                float mar_b = cst.margin.bottom.is_auto() ? 0.0f : len(cst.margin.bottom, item_w, cst.font_size);
                for (size_t k = 0; k < pl.row_span; ++k) out_sg.row_h.push_back(row_h[pl.row + k]);
                fit_gap(out_sg.row_h, (rgap_for_child - out_sg.row_gap) * 0.5f);
                if (!out_sg.row_h.empty()) {
                    out_sg.row_h.front() = std::max(0.0f, out_sg.row_h.front() - mar_t);
                    out_sg.row_h.back() = std::max(0.0f, out_sg.row_h.back() - mar_b);
                }
            }
            return true;
        };

        std::vector<TrackNeed> needs;
        for (auto& pl : placed) {
            float item_w = 0.0f;
            for (size_t c = 0; c < pl.span; ++c) {
                if (c > 0) item_w += eff_col_gap + extra_cgap;
                item_w += col_w[pl.col + c];
            }
            const auto& cst = style_of(pl.node);
            const bool by_area = is_pct_len(cst.height) || is_pct_len(cst.min_height) || is_pct_len(cst.max_height); // known later
            float cell_def_h = -1.0f;
            bool all_rows_fixed = false;
            if (pl.row + pl.row_span <= nrows) {
                all_rows_fixed = true;
                float sum_h = 0.0f;
                for (size_t k = 0; k < pl.row_span; ++k) {
                    if (!row_explicit_fixed[pl.row + k]) { all_rows_fixed = false; break; }
                    if (k > 0) sum_h += eff_row_gap;
                    sum_h += row_h[pl.row + k];
                }
                if (all_rows_fixed) cell_def_h = sum_h;
                else if (nrows == 1 && !by_area && content_h > 0.0f && (st.align_content == JustifyContent::Stretch || rows[0].max_len.unit == Length::Unit::Fr)) cell_def_h = content_h;
            }
            float mar_l = cst.margin.left.is_auto() ? 0.0f : len(cst.margin.left, item_w, cst.font_size);
            float mar_r = cst.margin.right.is_auto() ? 0.0f : len(cst.margin.right, item_w, cst.font_size);
            AlignItems jal = (cst.justify_self != AlignItems::Auto) ? cst.justify_self : st.justify_items;
            const bool is_rep = replaced(pl.node);
            const bool keeps_ratio = keeps_grid_ratio(pl.node, cst, st);
            bool stretch_x = !keeps_ratio && (jal == AlignItems::Stretch && cst.width.is_auto() && !is_rep &&
                              !cst.margin.left.is_auto() && !cst.margin.right.is_auto());

            SubgridTracks child_sg;
            const bool is_row_subgrid = (cst.display == Display::Grid || cst.display == Display::InlineGrid) && cst.grid->subgrid_rows;
            const bool pass_sg = build_child_subgrid(pl, cst, item_w, mar_l, mar_r, all_rows_fixed, eff_row_gap, child_sg);
            if (is_row_subgrid && !all_rows_fixed) pl.needs_sg_row_pass2 = true;

            last_grid_row_h.clear();
            pending_subgrid = pass_sg ? &child_sg : nullptr;
            const bool gets_h = stretches(pl.node, st);
            if (pl.node->is_text()) {
                pl.box = text_item_box(st, pl.node, item_w, jal == AlignItems::Stretch);
            } else if (stretch_x) {
                pl.forced_w = std::max(0.0f, item_w - mar_l - mar_r);
                pl.box = layout_item(pl.node, {item_w, cell_def_h, false, pl.forced_w, -1.0f, gets_h}, pl.pending_abs, pl.pending_fixed);
            } else {
                pl.box = layout_item(pl.node, {item_w, cell_def_h, cst.width.is_auto() && !keeps_ratio, -1.0f, -1.0f, gets_h}, pl.pending_abs, pl.pending_fixed);
            }
            pl.given_h = cell_def_h;
            if (pl.needs_sg_row_pass2) pl.pass1_row_h = last_grid_row_h;
            pending_subgrid = nullptr;

            if (pl.box && is_row_subgrid && !all_rows_fixed && !last_grid_row_h.empty()) {
                pl.by_sub_rows = true;
                // Contribute each sub-row's intrinsic height to the corresponding parent row track
                for (size_t k = 0; k < pl.row_span && k < last_grid_row_h.size() && pl.row + k < nrows; ++k) {
                    float contrib = last_grid_row_h[k];
                    if (k == 0) contrib += pl.box->mar_t + pl.box->pad_t + pl.box->style->border_top;
                    if (k + 1 == pl.row_span) contrib += pl.box->mar_b + pl.box->pad_b + pl.box->style->border_bottom;
                    needs.push_back({pl.row + k, 1, contrib, contrib, contrib});
                }
            }
        }
        if (!sg_rows) {
            std::vector<float> base(nrows, 0.0f);
            for (const Placed& pl : placed) if (pl.box && by_baseline(pl.node, st)) base[pl.row] = std::max(base[pl.row], natural_baseline(*pl.box));
            for (Placed& pl : placed) {
                if (!pl.box || pl.by_sub_rows) continue;
                const auto& cst = style_of(pl.node);
                if (by_baseline(pl.node, st)) pl.shim = base[pl.row] - natural_baseline(*pl.box);
                const LayoutBox& ib = *pl.box;
                const float edges = ib.pad_t + ib.pad_b + ib.style->border_top + ib.style->border_bottom, mar = ib.mar_t + ib.mar_b;
                const size_t span = std::min(pl.row_span, nrows - pl.row);
                float least = ib.border_box.h;
                if (!has_definite_h(cst.height, -1.0f)) {
                    bool flexible = false, bounded = true;
                    float room = eff_row_gap * static_cast<float>(span - 1);
                    for (size_t r = pl.row; r < pl.row + span; ++r) {
                        const bool fr = rows[r].max_len.unit == Length::Unit::Fr;
                        flexible |= fr;
                        bounded &= !fr && has_definite_h(rows[r].max_len, content_h);
                        if (bounded) room += len(rows[r].max_len, std::max(0.0f, content_h), st.font_size);
                    }
                    if (has_definite_h(cst.min_height, -1.0f)) least = std::max(edges, len(cst.min_height, 0.0f, cst.font_size) + (cst.box_sizing == BoxSizing::ContentBox ? edges : 0.0f));
                    else if (has_scroll_overflow(cst) || (span > 1 && flexible) || is_pct_len(cst.min_height)) least = edges;
                    else if (bounded) least = std::max(edges, std::min(least, room - mar));
                }
                const float h = std::max(0.0f, ib.border_box.h + mar + pl.shim);
                needs.push_back({pl.row, span, std::max(0.0f, std::min(least, ib.border_box.h) + mar + pl.shim), h, h});
            }
        }

        if (!sg_rows) row_h = size_tracks(rows, eff_row_gap, content_h, min_content_h, st.font_size, st.align_content == JustifyContent::Stretch, false, needs, max_content_h);

        const auto rows_sum = [&] {
            float sum = nrows > 1 ? eff_row_gap * static_cast<float>(nrows - 1) : 0.0f;
            for (const float rh : row_h) sum += rh;
            return sum;
        };
        float total_rows_h = rows_sum();
        const float own_h = total_rows_h;
        // A percentage in the gap counts once the rows have given the height, which stays
        if (!sg_rows && content_h < 0.0f && gap_of(st.row_gap, 100.0f, st) != eff_row_gap) {
            content_h = std::max(min_content_h, std::min(max_content_h, total_rows_h));
            eff_row_gap = gap_of(st.row_gap, content_h, st);
            row_h = size_tracks(rows, eff_row_gap, content_h, min_content_h, st.font_size, st.align_content == JustifyContent::Stretch, false, needs, max_content_h);
            total_rows_h = rows_sum();
        }
        float row_start_y = content_y;
        float extra_rgap = 0.0f;
        if (!sg_rows) {
            float before = 0.0f;
            const float free_h = (content_h >= 0.0f ? content_h : std::max(min_content_h, std::min(max_content_h, total_rows_h))) - total_rows_h;
            share_free_space(used_content(st.align_content, free_h, nrows, false, false), free_h, nrows, before, extra_rgap);
            row_start_y += before;
        }
        std::vector<float> row_y(nrows, row_start_y);
        for (size_t r = 1; r < nrows; ++r) {
            row_y[r] = row_y[r - 1] + row_h[r - 1] + eff_row_gap + extra_rgap;
        }

        // Pass 2 for row-subgrid items now that all parent row heights & gaps are finalized.
        // Skip Pass 2 if resolved subgrid row tracks & gap match Pass 1, and isolate OOFs so they are never double-enqueued.
        for (auto& pl : placed) {
            if (!pl.needs_sg_row_pass2) continue;
            float item_w = 0.0f;
            for (size_t c = 0; c < pl.span; ++c) {
                if (c > 0) item_w += eff_col_gap + extra_cgap;
                item_w += col_w[pl.col + c];
            }
            float cell_h = 0.0f;
            for (size_t k = 0; k < pl.row_span && pl.row + k < nrows; ++k) {
                if (k > 0) cell_h += eff_row_gap + extra_rgap;
                cell_h += row_h[pl.row + k];
            }
            const auto& cst = style_of(pl.node);
            float mar_l = cst.margin.left.is_auto() ? 0.0f : len(cst.margin.left, item_w, cst.font_size);
            float mar_r = cst.margin.right.is_auto() ? 0.0f : len(cst.margin.right, item_w, cst.font_size);
            AlignItems jal = (cst.justify_self != AlignItems::Auto) ? cst.justify_self : st.justify_items;
            const bool keeps_ratio = keeps_grid_ratio(pl.node, cst, st);
            bool stretch_x = !keeps_ratio && (jal == AlignItems::Stretch && cst.width.is_auto() &&
                              !cst.margin.left.is_auto() && !cst.margin.right.is_auto());
            SubgridTracks child_sg2;
            bool pass_sg = build_child_subgrid(pl, cst, item_w, mar_l, mar_r, true, eff_row_gap + extra_rgap, child_sg2);

            bool rows_unchanged = (pl.box != nullptr && !pl.pass1_row_h.empty() &&
                                   pl.pass1_row_h.size() == child_sg2.row_h.size() &&
                                   (cst.row_gap_explicit || std::fabs(extra_rgap) <= 0.5f) &&
                                   std::fabs(pl.box->border_box.h + pl.box->mar_t + pl.box->mar_b - cell_h) <= 0.5f);
            if (rows_unchanged) {
                for (size_t k = 0; k < pl.pass1_row_h.size(); ++k) {
                    float expected_inner = child_sg2.row_h[k];
                    if (k == 0) expected_inner = std::max(0.0f, expected_inner - (pl.box->pad_t + pl.box->style->border_top));
                    if (k + 1 == pl.pass1_row_h.size()) expected_inner = std::max(0.0f, expected_inner - (pl.box->pad_b + pl.box->style->border_bottom));
                    if (std::fabs(pl.pass1_row_h[k] - expected_inner) > 0.5f) {
                        rows_unchanged = false;
                        break;
                    }
                }
            }
            if (rows_unchanged) continue;

            pending_subgrid = pass_sg ? &child_sg2 : nullptr;
            if (stretch_x) {
                float forced_w = std::max(0.0f, item_w - mar_l - mar_r);
                pl.box = layout_item(pl.node, {item_w, cell_h, false, forced_w}, pl.pending_abs, pl.pending_fixed, std::move(pl.box));
            } else {
                pl.box = layout_item(pl.node, {item_w, cell_h, cst.width.is_auto() && !keeps_ratio}, pl.pending_abs, pl.pending_fixed, std::move(pl.box));
            }
            pending_subgrid = nullptr;
        }

        box.baseline_child = SIZE_MAX;
        std::pair<size_t, std::pair<bool, size_t>> baseline_place;
        for (auto& pl : placed) {
            if (!pl.box) continue;
            float cell_w = 0.0f;
            for (size_t c = 0; c < pl.span; ++c) {
                if (c > 0) cell_w += eff_col_gap + extra_cgap;
                cell_w += col_w[pl.col + c];
            }
            float cell_h = 0.0f;
            for (size_t k = 0; k < pl.row_span && pl.row + k < nrows; ++k) {
                if (k > 0) cell_h += eff_row_gap + extra_rgap;
                cell_h += row_h[pl.row + k];
            }
            // CSS Grid 6.2: percentages refer to the area once its height is known
            const ComputedStyle& own = style_of(pl.node);
            if (!pl.needs_sg_row_pass2 && std::fabs(pl.given_h - cell_h) > 0.5f && (is_pct_len(own.height) || is_pct_len(own.min_height) || is_pct_len(own.max_height) || has_pct_offset(own))) {
                pl.box = layout_item(pl.node, {cell_w, cell_h, pl.forced_w < 0.0f && own.width.is_auto() && !keeps_grid_ratio(pl.node, own, st), pl.forced_w}, pl.pending_abs, pl.pending_fixed, std::move(pl.box));
            }
            LayoutBox& ch = *pl.box;
            AlignItems jal = (own.justify_self != AlignItems::Auto) ? own.justify_self : st.justify_items;
            const float cell_x = rtl ? 2.0f * content_x + content_w - col_x[pl.col] - cell_w : col_x[pl.col];
            float ix = cell_x + ch.mar_l;
            float iw = ch.border_box.w + ch.mar_l + ch.mar_r;
            const bool by_self = plain_align(jal) == AlignItems::SelfStart || plain_align(jal) == AlignItems::SelfEnd;
            jal = justify_at(jal, cell_w - iw, by_self ? own.direction == Direction::Rtl : rtl);
            if (own.margin.left.is_auto() && own.margin.right.is_auto() && iw < cell_w) {
                ix = cell_x + (cell_w - iw) * 0.5f;
            } else if (own.margin.left.is_auto() && iw < cell_w) {
                ix = cell_x + (cell_w - iw);
            } else if (own.margin.right.is_auto()) {
                ix = cell_x + ch.mar_l;
            } else if (jal == AlignItems::Center) {
                ix = cell_x + (cell_w - iw) * 0.5f + ch.mar_l;
            } else if (jal == AlignItems::FlexEnd) {
                ix = cell_x + (cell_w - iw) + ch.mar_l;
            }

            float iy = row_y[pl.row] + ch.mar_t + pl.shim;
            float ih = ch.border_box.h + ch.mar_t + ch.mar_b;
            const AlignItems al = used_align((own.align_self != AlignItems::Auto) ? own.align_self : st.align_items, cell_h - ih);
            if (own.margin.top.is_auto() && own.margin.bottom.is_auto() && ih < cell_h) {
                iy = row_y[pl.row] + (cell_h - ih) * 0.5f;
            } else if (own.margin.top.is_auto() && ih < cell_h) {
                iy = row_y[pl.row] + (cell_h - ih);
            } else if (own.margin.bottom.is_auto()) {
                iy = row_y[pl.row] + ch.mar_t;
            } else if (al == AlignItems::Center) {
                iy = row_y[pl.row] + (cell_h - ih) * 0.5f + ch.mar_t;
            } else if (al == AlignItems::FlexEnd) {
                iy = row_y[pl.row] + (cell_h - ih) + ch.mar_t;
            } else if (al == AlignItems::Stretch && own.height.is_auto() && own.aspect_ratio <= 0.0f && pl.node->is_element() && !replaced(pl.node)) {
                float dh = cell_h - ih;
                if (has_definite_h(own.max_height, cell_h)) {
                    float mh = height_of(ch, own.max_height, cell_h);
                    if (own.box_sizing == BoxSizing::ContentBox)
                        mh += ch.pad_t + ch.pad_b + ch.style->border_top + ch.style->border_bottom;
                    dh = std::min(dh, mh - ch.border_box.h);
                } else if (own.max_height.is_intrinsic()) {
                    dh = std::min(dh, 0.0f);
                }
                if (dh < 0.0f && has_definite_h(own.min_height, cell_h)) {
                    float mh = height_of(ch, own.min_height, cell_h);
                    if (own.box_sizing == BoxSizing::ContentBox)
                        mh += ch.pad_t + ch.pad_b + ch.style->border_top + ch.style->border_bottom;
                    dh = std::min(0.0f, std::max(dh, mh - ch.border_box.h));
                }
                const bool awaits = dh <= 0.5f && !later && !pl.needs_sg_row_pass2 && (awaits_height(ch) || rows_overflow(ch));
                if (awaits || dh < -0.5f || (dh > 0.0f && !grow_item(pl.box, dh, pl.pending_abs, pl.pending_fixed))) {
                    if (pl.needs_sg_row_pass2 || (!awaits && dh > 0.0f && dh <= 0.5f)) {
                        pl.box->border_box.h += dh;
                        pl.box->content_box.h += dh;
                    } else {
                        SubgridTracks same;
                        if (build_child_subgrid(pl, own, cell_w, ch.mar_l, ch.mar_r, true, eff_row_gap + extra_rgap, same)) pending_subgrid = &same;
                        pl.box = layout_item(pl.node, {cell_w, cell_h, false, ch.border_box.w, ch.border_box.h + dh}, pl.pending_abs, pl.pending_fixed, std::move(pl.box));
                        pending_subgrid = nullptr;
                    }
                }
            }
            place_item(pl.box, ix, iy, pl.pending_abs, pl.pending_fixed);
            if (cur_pending_abs && !pl.pending_abs.empty())
                cur_pending_abs->insert(cur_pending_abs->end(), pl.pending_abs.begin(), pl.pending_abs.end());
            if (cur_pending_fixed && !pl.pending_fixed.empty())
                cur_pending_fixed->insert(cur_pending_fixed->end(), pl.pending_fixed.begin(), pl.pending_fixed.end());
            // The first row with items, in it the first one with baseline alignment or else the first column
            const std::pair<size_t, std::pair<bool, size_t>> place{pl.row, {!by_baseline(pl.node, st), pl.col}};
            if (box.baseline_child == SIZE_MAX || place < baseline_place) box.baseline_child = box.children.size(), baseline_place = place;
            box.children.push_back(std::move(pl.box));
        }

        box.content_box.h = own_h;
        for (float& x : col_x) x -= content_x;
        for (float& y : row_y) y -= content_y;
        if (items.empty() && st.grid->cols.empty() && !st.grid->areas.cols && !st.grid->subgrid_cols) col_w.clear(), col_x.clear(); // nothing makes an implicit one
        box.grid_tracks = std::make_unique<LayoutBox::GridTracks>(LayoutBox::GridTracks{col_w, row_h, std::move(col_x), std::move(row_y)});
        last_grid_row_h = std::move(row_h);
    }

    // CSS 2.1 §17.2.1: collect explicit & anonymous table rows and cells
    static bool is_table_part(Display d) {
        return d == Display::TableRowGroup || d == Display::TableRow || d == Display::TableCell ||
               d == Display::TableCaption || d == Display::TableColumn;
    }

    struct TableCell {
        std::vector<const Node*> nodes; // the element, or the content of an anonymous cell
        bool is_explicit = false;
        size_t row = 0, col = 0, rowspan = 1, colspan = 1;
    };
    struct TableRow { const Node* node = nullptr; const Node* section = nullptr; };
    struct TableGrid {
        std::vector<TableRow> rows;
        std::vector<TableCell> cells; // by row
        std::vector<const Node*> captions, columns; // columns: the <col> of each column that has one
        std::vector<std::pair<const Node*, size_t>> empty; // sections without rows, and the row that follows
        const Node *head = nullptr, *foot = nullptr;
        size_t ncols = 0;
    };

    bool is_part(const Node* n, Display d) const { return style_of(n).display == d && !is_out_of_flow(style_of(n)); }
    // Its content is a text, if only an empty one, that needs a cell
    bool is_generated(const Node* n) const {
        const StandIn* s = stand_in(n);
        return s && s->which != StandIn::Text;
    }

    // HTML 4.9.12.1 with the anonymous rows and cells of CSS 2.1 17.2.1
    TableGrid build_table(const std::vector<const Node*>& children, const Node* table = nullptr) {
        TableGrid g;
        std::vector<size_t> busy; // per column: the first row below the cell that covers it
        auto span_of = [](const Node* n, const char* name, int lo, int hi) {
            int s = 1;
            if (n->has_attr(name) && !parse_int(n->attr(name), s)) s = 1;
            return static_cast<size_t>(std::clamp(s, lo, hi));
        };
        auto add_row = [&](const Node* row, const Node* section, const std::vector<const Node*>& content) {
            const size_t r = g.rows.size(), first = g.cells.size();
            g.rows.push_back({row, section});
            for (const Node* ch : content) {
                const bool cell = ch->is_element() && is_part(ch, Display::TableCell);
                if (ch->is_element() && style_of(ch).display == Display::None) continue;
                if (cell) {
                    g.cells.push_back({{ch}, true, r, 0, span_of(ch, "rowspan", 0, 65534), span_of(ch, "colspan", 1, 1000)});
                } else if (g.cells.size() > first && !g.cells.back().is_explicit) {
                    g.cells.back().nodes.push_back(ch);
                } else if (!ch->is_text() || !trim_view(ch->text).empty()) {
                    g.cells.push_back({{ch}, false, r, 0, 1, 1});
                }
            }
            if (g.cells.size() == first && (!row || is_generated(row))) g.cells.push_back({{}, false, r, 0, 1, 1});
            size_t col = 0;
            for (size_t i = first; i < g.cells.size(); ++i) {
                TableCell& c = g.cells[i];
                while (col < busy.size() && busy[col] > r) ++col;
                c.col = col;
                col += c.colspan;
                if (busy.size() < col) busy.resize(col, 0);
                for (size_t k = c.col; k < col; ++k) busy[k] = c.rowspan ? r + c.rowspan : SIZE_MAX;
            }
            g.ncols = std::max(g.ncols, col);
        };
        std::function<void(const std::vector<const Node*>&, const Node*)> add_section = [&](const std::vector<const Node*>& nodes, const Node* section) {
            if (stack_low()) { truncated = true; return; }
            const size_t first_cell = g.cells.size(), first_row = g.rows.size();
            std::vector<const Node*> loose;
            auto flush = [&]() {
                bool any = false;
                for (const Node* n : loose) any |= !n->is_text() || !trim_view(n->text).empty();
                if (any) add_row(nullptr, section, loose);
                loose.clear();
            };
            for (const Node* n : nodes) {
                // CSS Tables 3 2.1: a part out of flow is as an inline element
                const Display d = n->is_element() && (style_of(n).display == Display::None || !is_out_of_flow(style_of(n))) ? style_of(n).display : Display::Inline;
                if (d == Display::None) continue;
                if (d == Display::TableRow || (!section && d == Display::TableRowGroup)) {
                    flush();
                    std::vector<const Node*> chs;
                    collect_flow_children(n, chs);
                    if (d == Display::TableRow) add_row(n, section, chs);
                    else add_section(chs, n);
                } else if (d != Display::TableCaption && d != Display::TableColumn) {
                    loose.push_back(n);
                }
            }
            flush();
            if (g.rows.size() == first_row && (section || table)) {
                if (is_generated(section ? section : table)) add_row(nullptr, section, {});
                else if (section) g.empty.emplace_back(section, first_row);
            }
            // Cells end with their section
            for (size_t i = first_cell; i < g.cells.size(); ++i) {
                TableCell& c = g.cells[i];
                const size_t left = g.rows.size() - c.row;
                c.rowspan = c.rowspan ? std::min(c.rowspan, left) : left;
            }
            std::fill(busy.begin(), busy.end(), 0);
        };

        // The header group comes first and the footer group last, wherever they are
        const Node* head = nullptr; const Node* foot = nullptr;
        std::vector<const Node*> body;
        for (const Node* n : children) {
            if (!n->is_element()) { body.push_back(n); continue; }
            if (is_out_of_flow(style_of(n))) { body.push_back(n); continue; }
            const Display d = style_of(n).display;
            if (d == Display::TableCaption) g.captions.push_back(n);
            if (d == Display::TableColumn) {
                bool any = false;
                for (const auto& c : n->children) {
                    if (!c->is_element() || style_of(c.get()).display != Display::TableColumn) continue;
                    any = true;
                    g.columns.insert(g.columns.end(), span_of(c.get(), "span", 1, 1000), c.get());
                }
                if (!any) g.columns.insert(g.columns.end(), span_of(n, "span", 1, 1000), n);
            }
            if (d == Display::TableRowGroup && n->tag == "thead" && !head) head = n;
            else if (d == Display::TableRowGroup && n->tag == "tfoot" && !foot) foot = n;
            else body.push_back(n);
        }
        g.head = head;
        g.foot = foot;
        if (head) body.insert(body.begin(), head);
        if (foot) body.push_back(foot);
        add_section(body, nullptr);
        return g;
    }

    struct TableColumns {
        std::vector<float> min, max, pct; // pct: share of the table width, or 0
        std::vector<bool> fixed;
        std::vector<float> gap_x, gap_y; // before each column and row, and at the end; negative for collapsed borders
        float gaps = 0.0f, min_sum = 0.0f, max_sum = 0.0f;
    };

    // Gives the columns [first, end) of v the sum `want`, by their share of `max`
    static void widen_columns(std::vector<float>& v, const TableColumns& t, size_t first, size_t end, float want) {
        float have = 0.0f, weight = 0.0f;
        bool flexible = false;
        for (size_t c = first; c < end; ++c) {
            have += v[c];
            flexible |= !t.fixed[c] && t.pct[c] <= 0.0f;
        }
        if (want <= have) return;
        auto takes = [&](size_t c) { return !flexible || (!t.fixed[c] && t.pct[c] <= 0.0f); };
        size_t n = 0;
        for (size_t c = first; c < end; ++c) if (takes(c)) { weight += t.max[c]; ++n; }
        std::vector<float> add(end - first, 0.0f);
        for (size_t c = first; c < end; ++c)
            if (takes(c)) add[c - first] = (want - have) * (weight > 0.0f ? t.max[c] / weight : 1.0f / static_cast<float>(n));
        for (size_t c = first; c < end; ++c) v[c] += add[c - first];
    }

    // CSS 2.1 17.5.2.2 and CSS Tables 3 9.1: minimum and preferred width of each column
    TableColumns measure_table(const TableGrid& g, const ComputedStyle& st, float avail) {
        TableColumns t;
        const size_t n = g.ncols;
        t.min.resize(n, 0.0f); t.max.resize(n, 0.0f); t.pct.resize(n, 0.0f); t.fixed.resize(n, false);
        t.gap_x.assign(n + 1, st.border_collapse ? 0.0f : std::max(0.0f, st.border_spacing));
        t.gap_y.assign(g.rows.size() + 1, st.border_collapse ? 0.0f : std::max(0.0f, st.border_spacing_y));
        if (st.border_collapse) { // borders that meet overlap by the narrower one
            std::vector<float> before(n + 1, 0.0f), after(n + 1, 0.0f), above(g.rows.size() + 1, 0.0f), below(g.rows.size() + 1, 0.0f);
            const bool rtl = st.direction == Direction::Rtl;
            before[0] = rtl ? st.border_right : st.border_left; after[n] = rtl ? st.border_left : st.border_right; above[0] = st.border_top; below[g.rows.size()] = st.border_bottom;
            for (const TableCell& c : g.cells) {
                if (!c.is_explicit) continue;
                const auto& cs = style_of(c.nodes[0]);
                after[c.col] = std::max(after[c.col], rtl ? cs.border_right : cs.border_left);
                before[c.col + c.colspan] = std::max(before[c.col + c.colspan], rtl ? cs.border_left : cs.border_right);
                below[c.row] = std::max(below[c.row], cs.border_top);
                above[c.row + c.rowspan] = std::max(above[c.row + c.rowspan], cs.border_bottom);
            }
            for (size_t i = 0; i <= n; ++i) t.gap_x[i] = -std::min(before[i], after[i]);
            for (size_t i = 0; i <= g.rows.size(); ++i) t.gap_y[i] = -std::min(above[i], below[i]);
        }
        if (!n) std::fill(t.gap_x.begin(), t.gap_x.end(), 0.0f), std::fill(t.gap_y.begin(), t.gap_y.end(), 0.0f);
        for (float gap : t.gap_x) t.gaps += gap;

        for (size_t c = 0; c < std::min(n, g.columns.size()); ++c) {
            const auto& cs = style_of(g.columns[c]);
            if (cs.width.unit == Length::Unit::Percent) t.pct[c] = cs.width.value / 100.0f;
            else if (gives_column(cs.width)) {
                t.max[c] = std::max(0.0f, len(cs.width, avail, cs.font_size));
                t.fixed[c] = t.max[c] > 0.0f;
            }
        }
        struct Wide { const TableCell* cell; float min, max, pct; };
        std::vector<Wide> wide;
        for (const TableCell& cell : g.cells) {
            float mn = 0.0f, mx = 0.0f, pct = 0.0f;
            bool fixed = false;
            if (cell.is_explicit) {
                const Node* cn = cell.nodes[0];
                const auto& cs = style_of(cn);
                mn = item_width(LeastContent, cn, avail);
                mx = std::max(mn, item_width(WidthAlone, cn, avail));
                if (cs.width.unit == Length::Unit::Percent) pct = cs.width.value / 100.0f;
                else fixed = gives_column(cs.width) && cs.width.unit != Length::Unit::Calc && len(cs.width, avail, cs.font_size) > 0.0f;
            } else {
                float line = 0.0f;
                for (const Node* cn : cell.nodes) {
                    if (cn->is_element() && is_out_of_flow(style_of(cn))) continue;
                    mn = std::max(mn, compute_min_content_width(cn, avail));
                    const ComputedStyle* es = cn->is_element() ? &style_of(cn) : nullptr;
                    const float w = compute_intrinsic_width(cn, avail, 0, true) + (es ? margins_w(*es) : 0.0f);
                    const bool floats = es && es->float_mode != FloatMode::None;
                    if (es && (floats ? es->clear_mode != ClearMode::None : is_block_level(es->display) || cn->tag == "br")) line = 0.0f;
                    mx = std::max(mx, line += w);
                    if (es && !floats && is_block_level(es->display)) line = 0.0f;
                }
                mx = std::max(mn, mx);
            }
            if (cell.colspan > 1) {
                wide.push_back({&cell, mn, mx, pct});
                continue;
            }
            t.min[cell.col] = std::max(t.min[cell.col], mn);
            // A width that is set wins over the preferred one of the other cells
            if (fixed && !t.fixed[cell.col]) t.max[cell.col] = mx;
            else if (fixed || !t.fixed[cell.col]) t.max[cell.col] = std::max(t.max[cell.col], mx);
            t.fixed[cell.col] = t.fixed[cell.col] || fixed;
            t.pct[cell.col] = std::max(t.pct[cell.col], pct);
        }
        for (size_t c = 0; c < n; ++c) t.max[c] = std::max(t.max[c], t.min[c]);
        std::stable_sort(wide.begin(), wide.end(), [](const Wide& a, const Wide& b) { return a.cell->colspan < b.cell->colspan; });
        for (const Wide& w : wide) {
            const size_t first = w.cell->col, end = first + w.cell->colspan;
            float inner = 0.0f, pct = 0.0f;
            size_t open = 0;
            for (size_t c = first; c < end; ++c) {
                if (c > first) inner += t.gap_x[c];
                pct += t.pct[c];
                open += t.pct[c] <= 0.0f;
            }
            if (w.pct > pct && open)
                for (size_t c = first; c < end; ++c) if (t.pct[c] <= 0.0f) t.pct[c] = (w.pct - pct) / static_cast<float>(open);
            widen_columns(t.min, t, first, end, w.min - inner);
            widen_columns(t.max, t, first, end, w.max - inner);
            for (size_t c = first; c < end; ++c) t.max[c] = std::max(t.max[c], t.min[c]);
        }
        float pct_sum = 0.0f, rest = 0.0f, by_pct = 0.0f;
        for (size_t c = 0; c < n; ++c) {
            t.pct[c] = std::clamp(t.pct[c], 0.0f, std::max(0.0f, 1.0f - pct_sum));
            pct_sum += t.pct[c];
            t.min_sum += t.min[c];
            t.max_sum += t.max[c];
            if (t.pct[c] > 0.0f) by_pct = std::max(by_pct, t.max[c] / t.pct[c]);
            else rest += t.max[c];
        }
        if (pct_sum > 0.0f) {
            if (rest > 0.0f) by_pct = pct_sum < 0.999f ? std::max(by_pct, rest / (1.0f - pct_sum)) : std::max(by_pct, avail);
            t.max_sum = std::max(t.max_sum, by_pct);
        }
        t.min_sum += t.gaps;
        for (const Node* cap : g.captions) // CSS Tables 3 9.1: CAPMIN, for the border box
            t.min_sum = std::max(t.min_sum, compute_min_content_width(cap, avail) + margins_w(style_of(cap)) - paddings_w(st, avail) - st.border_left - st.border_right);
        t.max_sum = std::max(t.max_sum + t.gaps, t.min_sum);
        return t;
    }

    // CSS Tables 3 9.2: widths between the guesses of minimum, percentage, fixed and preferred widths
    static std::vector<float> distribute_columns(const TableColumns& t, float avail) {
        const size_t n = t.min.size();
        const float width = std::max(0.0f, avail - t.gaps);
        std::vector<float> guess = t.min;
        auto sum = [](const std::vector<float>& v) { float s = 0.0f; for (float w : v) s += w; return s; };
        for (int step = 0; step < 3; ++step) {
            std::vector<float> next = guess;
            for (size_t c = 0; c < n; ++c) {
                if (step == 0 && t.pct[c] > 0.0f) next[c] = std::max(t.min[c], t.pct[c] * width);
                if (step == 1 && t.pct[c] <= 0.0f && t.fixed[c]) next[c] = t.max[c];
                if (step == 2 && t.pct[c] <= 0.0f && !t.fixed[c]) next[c] = t.max[c];
            }
            const float lo = sum(guess), hi = sum(next);
            if (hi >= width) {
                const float f = hi > lo ? std::clamp((width - lo) / (hi - lo), 0.0f, 1.0f) : 0.0f;
                for (size_t c = 0; c < n; ++c) guess[c] += (next[c] - guess[c]) * f;
                return guess;
            }
            guess = std::move(next);
        }
        widen_columns(guess, t, 0, n, width);
        return guess;
    }

    static bool gives_column(const Length& l) { return !l.is_auto() && !l.is_intrinsic() && l.unit != Length::Unit::Stretch; }
    // CSS 2.1 17.5.2.1: the columns and the first row alone decide
    std::vector<float> fixed_columns(const TableGrid& g, const TableColumns& t, float avail) const {
        const float width = std::max(0.0f, avail - t.gaps);
        std::vector<float> w(g.ncols, -1.0f);
        auto set = [&](size_t col, size_t span, const ComputedStyle& cs, bool cell) {
            if (!gives_column(cs.width)) return;
            float v = len(cs.width, width, cs.font_size);
            if (cell && cs.box_sizing == BoxSizing::ContentBox && cs.width.unit != Length::Unit::Percent)
                v += std::max(0.0f, len(cs.padding.left, width, cs.font_size)) + std::max(0.0f, len(cs.padding.right, width, cs.font_size)) + cs.border_left + cs.border_right;
            for (size_t k = 0; k < span; ++k) if (w[col + k] < 0.0f) w[col + k] = v / static_cast<float>(span);
        };
        for (size_t c = 0; c < std::min(g.ncols, g.columns.size()); ++c) set(c, 1, style_of(g.columns[c]), false);
        for (const TableCell& c : g.cells) {
            if (c.row != 0) break;
            if (c.is_explicit) set(c.col, c.colspan, style_of(c.nodes[0]), true);
        }
        float used = 0.0f;
        size_t open = 0;
        for (float v : w) if (v < 0.0f) ++open; else used += v;
        for (float& v : w) {
            if (v < 0.0f) v = std::max(0.0f, width - used) / static_cast<float>(open);
            else if (!open && used > 0.0f && used < width) v *= width / used;
        }
        return w;
    }

    // An anonymous box: inherited properties only
    static void anonymous_style(ComputedStyle& s, const ComputedStyle& parent, Display d) {
        s = parent;
        s.display = d;
        s.background = Color::clear();
        s.bg = {};
        s.shadows.clear();
        s.outline_width = 0.0f;
        s.opacity = 1.0f;
        s.mask = {};
        s.border_image = {};
        s.clear_transform();
        s.filters.reset();
        s.backdrop_filters.reset();
        s.clip_path = ClipPath{};
        s.corners = {};
        s.position = Position::Static;
        s.z_index_auto = true;
        s.z_index = 0;
        s.overflow = s.overflow_x = s.overflow_y = Overflow::Visible;
        s.padding = s.margin = Edges{};
        s.border_top = s.border_right = s.border_bottom = s.border_left = 0.0f;
        s.width = s.height = s.min_width = s.min_height = s.max_width = s.max_height = Length::auto_len();
        s.before_style.reset();
        s.after_style.reset();
    }

    // Not inlined: it has a BlockFlow
    __attribute__((noinline)) std::unique_ptr<LayoutBox> layout_anonymous_cell(const LayoutBox& table, const TableCell& c, float cw, float h) {
        auto cell = std::make_unique<LayoutBox>();
        cell->node = table.node;
        anonymous_style(cell->style.edit(), table.style, Display::TableCell);
        cell->border_box = cell->content_box = {0.0f, 0.0f, cw, 0.0f};
        std::vector<DeferredOof> deferred;
        BlockFlow flow(*this, *cell, nullptr, h);
        for (size_t i = 0; i < c.nodes.size(); ++i) flow.add_child(c.nodes, i, deferred);
        flow.end_anonymous();
        cell->border_box.h = cell->content_box.h = std::max(cell->content_box.h, h);
        for (const DeferredOof& oof : deferred) {
            auto* const to = style_of(oof.node).position == Position::Fixed ? cur_pending_fixed : cur_pending_abs;
            if (to) to->push_back({cell.get(), oof.node, oof.static_dx, oof.static_dy, oof.right});
        }
        return cell;
    }

    // Boxes out of flow whose containing block is a row or a section
    struct PartOofs {
        std::vector<PendingOof> own;
        std::vector<PendingOof>* abs_to = nullptr;
        std::vector<PendingOof>* fixed_to = nullptr;

        void start(const Node* part, const ComputedStyle& st, std::vector<PendingOof>* outer_abs, std::vector<PendingOof>* outer_fixed) {
            const bool all = contains_fixed(part, st);
            abs_to = all || st.position != Position::Static ? &own : outer_abs;
            fixed_to = all ? &own : outer_fixed;
        }
        void finish(LayoutCtx& ctx, LayoutBox* part) {
            if (own.empty() || !part) return;
            part->has_abs_children = true;
            std::vector<PendingOof> items = std::exchange(own, {});
            ctx.resolve_pending_oof(items, part->border_box, false, part);
        }
    };
    float own_percent(const Node* part) const {
        const Length h = part ? style_of(part).height : Length{};
        return h.unit == Length::Unit::Percent ? std::max(0.0f, h.value / 100.0f) : 0.0f;
    }
    float own_height(const Node* part) const {
        const ComputedStyle& st = style_of(part);
        return has_definite_h(st.height, -1.0f) ? std::max(0.0f, len(st.height, 0.0f, st.font_size)) : 0.0f;
    }

    struct Section { size_t first, end; float rows, h, own, pct; bool body; };
    // Percentages come first, then the bodies, and of these the ones without a height
    __attribute__((noinline)) static void raise_sections(std::vector<Section>& parts, float extra, float whole) {
        float lack = 0.0f;
        bool body = false;
        for (const Section& p : parts) lack += std::max(0.0f, p.pct * whole - p.h);
        const float part = lack > extra ? extra / lack : 1.0f;
        for (Section& p : parts) p.h += std::max(0.0f, p.pct * whole - p.h) * part;
        extra -= lack * part;
        if (extra <= 0.0f) return;
        for (const Section& p : parts) body = body || p.body;
        // 2: no height of its own, 1: a length, 0: a percentage
        const auto rank = [&](const Section& p) { return body && !p.body ? -1 : p.pct > 0.0f ? 0 : p.own > 0.0f ? 1 : 2; };
        int best = -1;
        for (const Section& p : parts) best = std::max(best, rank(p));
        float sum = 0.0f;
        size_t n = 0;
        for (const Section& p : parts) if (rank(p) == best) sum += p.h, ++n;
        for (Section& p : parts) if (rank(p) == best) p.h += extra * (sum > 0.0f ? p.h / sum : 1.0f / static_cast<float>(n));
    }

    // Lays the grid out in the content box; content_h is the height of the table, or negative
    void layout_table(LayoutBox& box, const TableGrid& g, float content_x, float content_y, float content_w, float content_h) {
        const ComputedStyle& st = box.style;
        float captions_h = 0.0f;
        for (const Node* n : g.captions) {
            if (style_of(n).caption_below) continue;
            auto cap = layout_element_impl(n, box.border_box.w, -1.0f, box.border_box.x, box.border_box.y + captions_h, false, -1.0f);
            if (!cap) continue;
            captions_h += cap->border_box.h + cap->mar_t + cap->mar_b;
            box.children.push_back(std::move(cap));
        }
        if (captions_h > 0.0f) { // above the border box, as a part of the margin
            box.mar_t += captions_h;
            box.border_box.y += captions_h;
            box.content_box.y += captions_h;
            content_y += captions_h;
        }
        for (const Node* n : g.captions) {
            if (!style_of(n).caption_below) continue;
            auto cap = layout_element_impl(n, box.border_box.w, -1.0f, box.border_box.x, box.border_box.y, false, -1.0f);
            if (!cap) continue;
            box.mar_b += cap->border_box.h + cap->mar_t + cap->mar_b; // finish_height() puts it there
            box.children.push_back(std::move(cap));
        }
        box.content_box.h = 0.0f;
        const size_t nrows = g.rows.size(), ncols = g.ncols;
        if (!nrows && g.empty.empty()) return;

        const TableColumns t = measure_table(g, st, content_w);
        const bool fixed_layout = st.table_layout_fixed && !st.width.is_auto() && !st.width.is_intrinsic();
        const std::vector<float> col_w = fixed_layout ? fixed_columns(g, t, content_w) : distribute_columns(t, content_w);
        std::vector<float> col_x(ncols);
        float x = content_x;
        for (size_t c = 0; c < ncols; ++c) {
            x += t.gap_x[c];
            col_x[c] = x;
            x += col_w[c];
        }
        float row_x = ncols ? col_x[0] : content_x;
        const float row_w = std::max(0.0f, x - row_x);
        const bool rtl = st.direction == Direction::Rtl;
        if (rtl) row_x = content_x + t.gap_x[ncols];

        struct Laid { std::unique_ptr<LayoutBox> box; float w = 0.0f, base = 0.0f; std::vector<PendingOof> abs, fixed; };
        std::vector<Laid> laid(g.cells.size());
        std::vector<float> row_h(nrows, 0.0f), row_y(nrows);
        std::vector<float> row_pct(nrows, 0.0f);
        std::vector<bool> row_set(nrows, false);
        for (size_t r = 0; r < nrows; ++r) {
            if (!g.rows[r].node) continue;
            row_pct[r] = own_percent(g.rows[r].node);
            const auto& rst = style_of(g.rows[r].node);
            if (!has_definite_h(rst.height, -1.0f)) continue;
            row_h[r] = std::max(0.0f, len(rst.height, 0.0f, rst.font_size));
            row_set[r] = row_h[r] > 0.0f;
        }
        auto lay_cell = [&](size_t i, float h) {
            Laid& l = laid[i];
            if (!g.cells[i].is_explicit) {
                l.abs.clear();
                l.fixed.clear();
                auto* const saved_abs = std::exchange(cur_pending_abs, &l.abs);
                auto* const saved_fixed = std::exchange(cur_pending_fixed, &l.fixed);
                l.box = layout_anonymous_cell(box, g.cells[i], l.w, h);
                cur_pending_abs = saved_abs;
                cur_pending_fixed = saved_fixed;
                return;
            }
            l.box = layout_item(g.cells[i].nodes[0], {l.w, -1.0f, false, l.w, h}, l.abs, l.fixed, std::move(l.box));
            if (l.box && on_row_baseline(l.box->style)) l.base = natural_baseline(*l.box);
        };
        std::vector<size_t> tall;
        std::vector<float> base(nrows, 0.0f); // the common baseline of the cells of a row
        auto by_line = [&](size_t i) { return g.cells[i].is_explicit && laid[i].box && on_row_baseline(laid[i].box->style); };
        for (size_t i = 0; i < g.cells.size(); ++i) {
            const TableCell& c = g.cells[i];
            for (size_t k = 0; k < c.colspan; ++k) laid[i].w += col_w[c.col + k] + (k ? t.gap_x[c.col + k] : 0.0f);
            laid[i].w = std::max(0.0f, laid[i].w);
            lay_cell(i, -1.0f);
            if (!laid[i].box) continue;
            if (by_line(i)) base[c.row] = std::max(base[c.row], laid[i].base);
        }
        for (size_t i = 0; i < g.cells.size(); ++i) {
            const TableCell& c = g.cells[i];
            if (!laid[i].box) continue;
            if (c.rowspan > 1) { tall.push_back(i); continue; }
            if (c.is_explicit) row_pct[c.row] = std::max(row_pct[c.row], own_percent(c.nodes[0]));
            if (c.is_explicit && has_definite_h(laid[i].box->style->height, -1.0f) && len(laid[i].box->style->height, 0.0f, 16.0f) > 0.0f) row_set[c.row] = true;
            row_h[c.row] = std::max(row_h[c.row], laid[i].box->border_box.h + (by_line(i) ? std::max(0.0f, base[c.row] - laid[i].base) : 0.0f));
        }
        // Adds `extra` to rows [first, end), those with percentages first; `whole`: what these refer to, negative if nothing
        auto raise_rows = [&](size_t first, size_t end, float extra, float whole) {
            if (whole >= 0.0f) {
                std::vector<float> lack(end - first, 0.0f);
                float sum = 0.0f, left = 1.0f;
                for (size_t r = first; r < end; ++r) {
                    const float pct = std::min(left, row_pct[r]);
                    left -= pct;
                    sum += lack[r - first] = std::max(0.0f, pct * whole - row_h[r]);
                }
                const float part = sum > extra ? extra / sum : 1.0f;
                for (size_t r = first; r < end; ++r) row_h[r] += lack[r - first] * part;
                extra -= sum * part;
                if (extra <= 0.0f) return;
            }
            const auto open = [&](size_t r) { return !row_set[r] && (whole < 0.0f || row_pct[r] <= 0.0f); };
            float all = 0.0f, flexible = 0.0f;
            size_t empty = 0;
            for (size_t r = first; r < end; ++r) {
                all += row_h[r];
                if (open(r)) flexible += row_h[r];
                empty += open(r) && row_h[r] <= 0.0f;
            }
            if (whole < 0.0f && all <= 0.0f) row_h[end - 1] += extra; // only cells over more rows
            else if (flexible <= 0.0f && empty)
                for (size_t r = first; r < end; ++r) row_h[r] += open(r) && row_h[r] <= 0.0f ? extra / static_cast<float>(empty) : 0.0f;
            else
                for (size_t r = first; r < end; ++r)
                    if (all <= 0.0f) row_h[r] += extra / static_cast<float>(end - first);
                    else if (flexible <= 0.0f || open(r)) row_h[r] += extra * row_h[r] / (flexible > 0.0f ? flexible : all);
        };
        auto span_h = [&](const TableCell& c) {
            float h = 0.0f;
            for (size_t k = 0; k < c.rowspan; ++k) h += row_h[c.row + k] + (k ? t.gap_y[c.row + k] : 0.0f);
            return h;
        };
        std::stable_sort(tall.begin(), tall.end(), [&](size_t a, size_t b) { return g.cells[a].rowspan < g.cells[b].rowspan; });
        for (size_t i : tall) {
            const float extra = laid[i].box->border_box.h - span_h(g.cells[i]);
            if (extra > 0.0f) raise_rows(g.cells[i].row, g.cells[i].row + g.cells[i].rowspan, extra, -1.0f);
        }
        // CSS Tables 3 9.3: the height of a table is for its sections, and that of a section for all of its rows
        std::vector<Section> sections;
        float total = nrows ? t.gap_y[nrows] : 0.0f;
        for (size_t r = 0, end; r < nrows; r = end) {
            const Node* const part = g.rows[r].section;
            float h = row_h[r];
            for (end = r + 1; end < nrows && g.rows[end].section == part; ++end) h += row_h[end] + t.gap_y[end];
            const float own = part ? own_height(part) : 0.0f;
            sections.push_back({r, end, h, std::max(h, own), own, own_percent(part), !part || (part != g.head && part != g.foot)});
            total += t.gap_y[r] + sections.back().h;
        }
        for (const auto& [n, before] : g.empty) total += own_height(n);
        if (float extra = content_h - total; content_h >= 0.0f && extra > 0.0f && nrows) {
            raise_sections(sections, extra, content_h - t.gap_y[0] - t.gap_y[nrows]);
            total = content_h;
        }
        for (const Section& part : sections)
            if (part.h > part.rows) raise_rows(part.first, part.end, part.h - part.rows, content_h >= 0.0f || part.own > 0.0f ? part.h : -1.0f);
        float y = content_y;
        std::vector<float> empty_y;
        const auto pass_empty = [&](size_t r) {
            for (size_t e = empty_y.size(); e < g.empty.size() && g.empty[e].second == r; ++e) {
                empty_y.push_back(y);
                y += own_height(g.empty[e].first);
            }
        };
        for (size_t r = 0; r < nrows; ++r) {
            pass_empty(r);
            y += t.gap_y[r];
            row_y[r] = y;
            y += row_h[r];
        }
        pass_empty(nrows);

        auto part_box = [&](const Node* n, float top, float h) {
            auto b = std::make_unique<LayoutBox>();
            b->node = n;
            b->style = shared_style(n);
            const ComputedStyle& s = *b->style;
            const bool borders = !st.border_collapse && (s.border_top != 0.0f || s.border_right != 0.0f || s.border_bottom != 0.0f || s.border_left != 0.0f);
            if (borders || s.margin != Edges{} || s.padding != Edges{}) {
                ComputedStyle& own = b->style.edit();
                own.margin = own.padding = {};
                if (borders) own.border_top = own.border_right = own.border_bottom = own.border_left = 0.0f;
            }
            b->dom_order = order_of(n);
            b->border_box = b->content_box = {row_x, top, row_w, h};
            return b;
        };
        size_t cell = 0, empty = 0;
        LayoutBox* section = nullptr;
        const Node* section_node = nullptr;
        const auto place_empty = [&](size_t r) {
            for (; empty < g.empty.size() && g.empty[empty].second == r; ++empty)
                box.children.push_back(part_box(g.empty[empty].first, empty_y[empty], own_height(g.empty[empty].first)));
        };
        PartOofs in_section, in_row;
        for (size_t r = 0; r < nrows; ++r) {
            place_empty(r);
            if (g.rows[r].section != section_node) {
                in_section.finish(*this, section);
                section_node = g.rows[r].section;
                section = nullptr;
                if (section_node) {
                    size_t last = r;
                    while (last + 1 < nrows && g.rows[last + 1].section == section_node) ++last;
                    box.children.push_back(part_box(section_node, row_y[r], row_y[last] + row_h[last] - row_y[r]));
                    section = box.children.back().get();
                    in_section.start(section_node, *section->style, cur_pending_abs, cur_pending_fixed);
                }
            }
            LayoutBox* parent = section ? section : &box;
            if (g.rows[r].node) {
                parent->children.push_back(part_box(g.rows[r].node, row_y[r], row_h[r]));
                parent = parent->children.back().get();
                in_row.start(g.rows[r].node, *parent->style, section ? in_section.abs_to : cur_pending_abs, section ? in_section.fixed_to : cur_pending_fixed);
            }
            auto* const to_abs = g.rows[r].node ? in_row.abs_to : section ? in_section.abs_to : cur_pending_abs;
            auto* const to_fixed = g.rows[r].node ? in_row.fixed_to : section ? in_section.fixed_to : cur_pending_fixed;
            for (; cell < g.cells.size() && g.cells[cell].row == r; ++cell) {
                const TableCell& c = g.cells[cell];
                Laid& l = laid[cell];
                if (!l.box) continue;
                // Into the height of the row; returns how far down the content goes
                const auto fit = [&]() -> float {
                    const float h = span_h(c), extra = h - l.box->border_box.h;
                    if (extra > 0.0f) {
                        if ((c.is_explicit && l.box->has_abs_children) || has_pct_height_descendant(*l.box)) lay_cell(cell, h);
                        else { l.box->border_box.h += extra; l.box->content_box.h += extra; }
                    }
                    if (!c.is_explicit || !l.box) return 0.0f;
                    const VerticalAlign va = l.box->style->vertical_align;
                    const float room = l.box->content_box.h - l.box->flow_h;
                    if (aligns_content(l.box->style) && !by_line(cell)) return content_shift(l.box->style->align_content, room);
                    return std::max(0.0f, by_line(cell) ? base[r] - l.base : va == VerticalAlign::Middle ? room * 0.5f : va == VerticalAlign::Bottom ? room : 0.0f);
                };
                float dy = fit();
                const auto kept = [&] { return l.box->item && l.box->item->kept; };
                if (kept() && dy != l.box->item->fitted) {
                    renew_item(l.box, l.abs, l.fixed);
                    dy = l.box ? fit() : 0.0f;
                }
                if (!l.box) continue;
                if (c.is_explicit) {
                    l.box->item->settled = true;
                    l.box->item->fitted = dy;
                    if (dy != 0.0f && !kept()) {
                        for (auto& run : l.box->inline_runs) run.rect.y += dy;
                        l.box->baselines.move(dy);
                        move_marks(*l.box, 0.0f, dy);
                        for (auto& ch : l.box->children)
                            if (!is_out_of_flow(ch->style) || (ch->style->top.is_auto() && ch->style->bottom.is_auto() && !ch->style->anchor)) offset_tree(*ch, 0.0f, dy);
                        move_static(l.abs, 0, *l.box, 0.0f, dy);
                        move_static(l.fixed, 0, *l.box, 0.0f, dy);
                    }
                }
                place_item(l.box, rtl ? row_x + x - col_x[c.col] - l.w : col_x[c.col], row_y[r], l.abs, l.fixed);
                if (to_abs) to_abs->insert(to_abs->end(), l.abs.begin(), l.abs.end());
                if (to_fixed) to_fixed->insert(to_fixed->end(), l.fixed.begin(), l.fixed.end());
                parent->children.push_back(std::move(l.box));
            }
            if (g.rows[r].node) in_row.finish(*this, parent);
        }
        in_section.finish(*this, section);
        place_empty(nrows);
        box.content_box.h = total;
    }

    // CSS 2.1 17.2.1: parts of a table without one get an anonymous table
    std::unique_ptr<LayoutBox> layout_anonymous_table(const LayoutBox& parent, const std::vector<const Node*>& parts, float x, float y, float avail) {
        const TableGrid g = build_table(parts);
        auto box = std::make_unique<LayoutBox>();
        box->node = parent.node;
        anonymous_style(box->style.edit(), parent.style, Display::Table);
        box->dom_order = parts.empty() ? parent.dom_order : order_of(parts[0]);
        const TableColumns t = measure_table(g, box->style, avail);
        const float w = std::max(t.min_sum, std::min(t.max_sum, avail));
        box->border_box = box->content_box = {x, y, w, 0.0f};
        layout_table(*box, g, x, y, w, -1.0f);
        box->border_box.h = box->content_box.h;
        return box;
    }

    TableGrid build_table(const Node* table) {
        std::vector<const Node*> children;
        collect_flow_children(table, children);
        return build_table(children, table);
    }

    // Not inlined: layout_element_impl() is on the stack once for each level of the page
    __attribute__((noinline)) static float align_shift(const ComputedStyle& parent, float free_w) {
        if (free_w > 0.0f && parent.block_align != BlockAlign::None) return parent.block_align == BlockAlign::Center ? free_w * 0.5f : free_w;
        return parent.direction == Direction::Rtl && !is_flex_or_grid(parent.display) ? free_w : 0.0f; // CSS 2.1 10.3.3
    }
    template <class F>
    __attribute__((noinline)) float within_min_max_h(const ComputedStyle& st, float h, float containing_h, float pb, const F& used) const {
        const float ch = std::max(0.0f, containing_h);
        if (has_definite_h(st.max_height, containing_h)) h = std::min(h, std::max(0.0f, used(st.max_height, ch) - pb));
        if (has_definite_h(st.min_height, containing_h)) h = std::max(h, used(st.min_height, ch) - pb);
        return h;
    }
    float within_min_max_h(const LayoutBox& box, float h, float containing_h) const {
        const ComputedStyle& st = box.style;
        const float pb = st.box_sizing == BoxSizing::BorderBox ? box.pad_t + box.pad_b + st.border_top + st.border_bottom : 0.0f;
        return within_min_max_h(st, h, containing_h, pb, [&](const Length& l, float ref) { return height_of(box, l, ref); });
    }
    __attribute__((noinline)) void push_generated(std::vector<InlineNode>& batch, const Node* node, const std::shared_ptr<ComputedStyle>& pst) {
        if ((is_inline_content(pst) && !is_table_part(pst->display)) || is_oof_content(pst)) batch.push_back({node, pst.get()});
    }
    // Where align-content wants it. A control has its content in the middle of its height; one that is higher goes from the top of a button on, and over both edges of a text field
    __attribute__((noinline)) void place_content(LayoutBox& box, float natural_h, std::vector<DeferredOof>& deferred, const std::array<size_t, 2>& first) const {
        const bool field = box.node->tag == "input" && !is_input_button(box.node);
        const JustifyContent how = !is_control(box.node) ? box.style->align_content : field ? unsafe_align(JustifyContent::Center) : JustifyContent::Center;
        const float dy = content_shift(how, box.content_box.h - natural_h);
        if (dy == 0.0f) return;
        shift_content(box, dy);
        if (box.frame_gap_w > 0.0f) offset_tree(*box.children[0], 0.0f, -dy); // the legend
        for (auto& oof : deferred) oof.static_dy += dy;
        move_static(box, first, 0.0f, dy);
    }
    std::array<size_t, 2> waiting_boxes() const { return {cur_pending_abs ? cur_pending_abs->size() : 0, cur_pending_fixed ? cur_pending_fixed->size() : 0}; }
    // Absolute boxes that wait since `first` with their static position in this box go along with its content
    void move_static(const LayoutBox& box, const std::array<size_t, 2>& first, float dx, float dy) const {
        if (cur_pending_abs) move_static(*cur_pending_abs, first[0], box, dx, dy);
        if (cur_pending_fixed && cur_pending_fixed != cur_pending_abs) move_static(*cur_pending_fixed, first[1], box, dx, dy);
    }
    static void move_static(std::vector<PendingOof>& list, size_t from, const LayoutBox& box, float dx, float dy) {
        for (size_t i = from; i < list.size(); ++i) if (list[i].parent_box == &box) list[i].static_dx += dx, list[i].static_dy += dy;
    }
    __attribute__((noinline)) float table_min_width(const Node* table, const ComputedStyle& st, float avail) {
        return measure_table(build_table(table), st, avail).min_sum;
    }
    __attribute__((noinline)) void layout_table_of(LayoutBox& box, const Node* table, float x, float y, float w, float h, float containing_h) {
        const ComputedStyle& st = box.style;
        if (has_definite_h(st.min_height, containing_h)) {
            const float edges = st.box_sizing == BoxSizing::BorderBox ? box.pad_t + box.pad_b + st.border_top + st.border_bottom : 0.0f;
            h = std::max(h, height_of(box, st.min_height, std::max(0.0f, containing_h)) - edges);
        }
        layout_table(box, build_table(table), x, y, w, h);
    }
    // The parts of a table from children[i] on, up to the last one; returns the y below them
    __attribute__((noinline)) float layout_loose_table_parts(LayoutBox& box, const std::vector<const Node*>& children, size_t& i, float x, float y, float w) {
        std::vector<const Node*> parts;
        for (; i < children.size(); ++i) {
            const Node* n = children[i];
            if (n->is_text() ? !trim_view(n->text).empty() : !is_table_part(style_of(n).display) && style_of(n).display != Display::None) break;
            parts.push_back(n);
        }
        --i;
        auto tb = layout_anonymous_table(box, parts, x, y, w);
        const float bottom = tb->border_box.y + tb->border_box.h;
        box.children.push_back(std::move(tb));
        return bottom;
    }

    // The <legend> stands in the upper border of its fieldset; cur_y goes below it
    __attribute__((noinline)) const Node* layout_legend(LayoutBox& box, const std::vector<const Node*>& children, float& cur_y) {
        const auto it = std::find_if(children.begin(), children.end(), [this](const Node* ch) {
            return ch->is_element() && ch->tag == "legend" && !is_out_of_flow(style_of(ch)) && style_of(ch).float_mode == FloatMode::None;
        });
        if (it == children.end()) return nullptr;
        const ComputedStyle& ls = style_of(*it);
        const Rect& in = box.content_box;
        const float border = box.style->border_top;
        auto lb = layout_element(*it, in.w, -1.0f, 0.0f, 0.0f, ls.width.is_auto());
        if (!lb) return *it;
        const float free_w = in.w - lb->border_box.w - lb->mar_l - lb->mar_r;
        const bool left = ls.margin.left.is_auto(), right = ls.margin.right.is_auto();
        const AlignItems al = left || right ? (!left ? AlignItems::FlexStart : right ? AlignItems::Center : AlignItems::FlexEnd)
                                            : justify_at(ls.justify_self, free_w, box.style->direction == Direction::Rtl);
        const float lx = in.x + lb->mar_l + (al == AlignItems::Center ? free_w * 0.5f : al == AlignItems::FlexEnd ? free_w : 0.0f);
        place_at(*lb, lx, box.border_box.y + std::max(0.0f, (border - lb->border_box.h) * 0.5f));
        box.frame_top = std::max(0.0f, (lb->border_box.h - border) * 0.5f);
        box.frame_gap_x = lx - box.border_box.x;
        box.frame_gap_w = lb->border_box.w;
        cur_y += std::max(0.0f, lb->border_box.h + lb->mar_b - border);
        box.children.push_back(std::move(lb));
        return *it;
    }
    // The room beside the floats at y, or for the height h from there
    __attribute__((noinline)) static void float_bounds(const FloatList& floats, const Rect& in, float y, float& left, float& right, float h = 0.0f) {
        left = in.x;
        right = in.x + in.w;
        floats.narrow(y, left, right, h);
    }
    // CSS 2.1 9.5: a block with a context of its own stands beside the floats, or below if it is too wide
    __attribute__((noinline)) void beside_floats(const Node* ch, const FloatList& floats, const Rect& in, float child_ch, float& top, float& bx, float& bw) {
        const ComputedStyle& cst = style_of(ch);
        const bool fixed_w = has_forced_width(ch, cst) && cst.width.unit != Length::Unit::FitContent, centred = cst.margin.right.is_auto();
        const float ml = cst.margin.left.is_auto() ? 0.0f : len(cst.margin.left, in.w, cst.font_size);
        const float mr = centred ? 0.0f : len(cst.margin.right, in.w, cst.font_size);
        const float need = least_width(ch, in.w);
        constexpr float kNone = std::numeric_limits<float>::infinity();
        const float x = bx, w = bw;
        for (float h = 0.0f, lx, rx, llx, lrx;;) {
            float_bounds(floats, in, top, lx, rx, h);
            bx = x;
            bw = w;
            if (lx > in.x || rx < in.x + in.w) {
                const float from = std::max(lx, in.x + ml), room = std::max(0.0f, std::min(rx, in.x + in.w - mr) - from);
                const float below = floats.next_bottom(top, true, h);
                const bool crossed = rx < lx && rx < in.x + in.w; // floats of both sides, one below the other
                if ((crossed || room < need - 0.5f) && below != kNone) {
                    top = below;
                    continue;
                }
                bx = from - ml;
                if (!fixed_w) bw = room + ml + mr;
                else if (cst.margin.left.is_auto()) bx -= (in.w - room) * (centred ? 0.5f : 1.0f); // it is put into in.w
            }
            // Its height tells whether it reaches floats further down that leave less room
            float_bounds(floats, in, top, llx, lrx, kNone);
            if (llx <= lx && lrx >= rx) return;
            const float high = trial_height(ch, bw, child_ch, bx, top);
            float_bounds(floats, in, top, llx, lrx, high);
            if (high <= h || (llx <= lx && lrx >= rx)) return;
            h = high;
        }
    }
    // The least border box that a block needs in in_w
    float least_width(const Node* n, float in_w) {
        const ComputedStyle& st = style_of(n);
        const float pb = len(st.padding.left, in_w, st.font_size) + len(st.padding.right, in_w, st.font_size) + st.border_left + st.border_right;
        const float sides = st.box_sizing == BoxSizing::ContentBox ? pb : 0.0f;
        const auto given = [](const Length& l) { return !l.is_auto() && !l.is_intrinsic(); };
        float w = st.display == Display::Table || (!given(st.width) && has_forced_width(n, st)) ? compute_min_content_width(n, in_w) : pb;
        if (given(st.width)) w = std::max(w, width_of(st, st.width, in_w) + sides);
        if (given(st.max_width) && st.display != Display::Table) w = std::min(w, width_of(st, st.max_width, in_w) + sides);
        if (given(st.min_width)) w = std::max(w, width_of(st, st.min_width, in_w) + sides);
        return std::max(w, pb);
    }
    __attribute__((noinline)) float trial_height(const Node* ch, float w, float child_ch, float x, float y) {
        std::vector<PendingOof> unused;
        auto* const abs = std::exchange(cur_pending_abs, &unused);
        auto* const fixed = std::exchange(cur_pending_fixed, &unused);
        FloatList none;
        const auto b = layout_element_impl(ch, w, child_ch, x, y, false, -1.0f, -1.0f, &none);
        cur_pending_abs = abs;
        cur_pending_fixed = fixed;
        return b ? b->border_box.h : 0.0f;
    }
    float place_captions_below(LayoutBox& box) const {
        const float from = box.border_box.y + box.border_box.h;
        float y = from;
        for (auto& ch : box.children) {
            if (ch->style->display != Display::TableCaption || !ch->style->caption_below) continue;
            place_at(*ch, ch->border_box.x + ch->rel_x, y + ch->mar_t);
            y += ch->mar_t + ch->border_box.h + ch->mar_b;
        }
        return y - from;
    }
    // The height of the content box by aspect-ratio and the width of the box, < 0 without one
    float ratio_height(const LayoutBox& box, const ComputedStyle& st) const {
        if (st.aspect_ratio <= 0.0f || box.content_box.w <= 0.0f) return -1.0f;
        if (st.aspect_ratio_auto && box.node && replaced(box.node)) {
            float w = 0.0f, h = 0.0f;
            bool ratio_only = false;
            if (own_size(box.node, w, h, ratio_only) && w > 0.0f && h > 0.0f) return box.content_box.w * h / w;
        }
        if (!st.ratio_of_border_box()) return box.content_box.w / st.aspect_ratio;
        return std::max(0.0f, box.border_box.w / st.aspect_ratio - box.pad_t - box.pad_b - st.border_top - st.border_bottom);
    }
    // CSS Sizing 4, 5.1.1: with an automatic minimum the height by the ratio grows with the content
    static bool grows_over_ratio(const ComputedStyle& st) { return st.min_height.is_auto() && !has_scroll_overflow(st); }
    // The used height, when content_box.h is that of the content
    __attribute__((noinline)) void finish_height(LayoutBox& box, float containing_h, float forced_border_h, float least) const {
        const ComputedStyle& st = style_of(box.node);
        const float vert_pb = box.pad_t + box.pad_b + st.border_top + st.border_bottom, natural_h = box.content_box.h;
        const bool whole = st.box_sizing == BoxSizing::BorderBox; // the sizes are for the border box
        const float pb = whole ? vert_pb : 0.0f;
        const bool definite = has_definite_h(st.height, containing_h);
        float h = box.flow_h = natural_h;
        if (const float r = definite ? -1.0f : ratio_height(box, st); r >= 0.0f) h = grows_over_ratio(st) ? std::max(h, r) : r;
        if (forced_border_h >= 0.0f) {
            h = std::max(0.0f, forced_border_h - vert_pb);
        } else if (definite) {
            const float own = std::max(0.0f, height_of(box, st.height, std::max(0.0f, containing_h)) - pb);
            h = st.display == Display::Table || st.display == Display::TableCell ? std::max(own, h) : own; // CSS 2.1 17.5.3
        }
        h = std::max(h, least);
        const float ch = std::max(0.0f, containing_h);
        if (has_definite_h(st.max_height, containing_h)) h = std::min(h, std::max(0.0f, height_of(box, st.max_height, ch) - pb));
        else if (st.max_height.is_intrinsic()) h = std::min(h, natural_h); // CSS Sizing 3 3: in the block axis all three are the height by the content
        if (has_definite_h(st.min_height, containing_h)) h = std::max(h, height_of(box, st.min_height, ch) - pb);
        else if (st.min_height.is_intrinsic()) h = std::max(h, natural_h);
        box.content_box.h = h;
        box.border_box.h = h + vert_pb;
        const float captions = st.display == Display::Table ? place_captions_below(box) : 0.0f;
        if (h > natural_h) { // taller than the content: the margins inside do not reach the edge
            box.collapses = false;
            box.bot_mar = {};
            box.bot_mar.add(box.mar_b - captions);
        }
    }

    // Where a block stands: its border at `top`, laid out with the margin `own`; `cleared`: it stays there
    struct BlockPlace {
        float x = 0.0f, w = 0.0f, top = 0.0f, own = 0.0f;
        bool cleared = false;
        size_t floats = 0; // there were before it
        float own_below = 0.0f;
    };

    // The content of a block: floats, clear, margins that collapse, and inline groups.
    // layout_element_impl() has it on the stack once for each level, so the work is in functions that are not inlined.
    struct BlockFlow {
        LayoutCtx& ctx;
        LayoutBox& box;
        const float child_ch;
        FloatList own_floats;
        FloatList& floats;
        std::vector<InlineNode> batch;
        std::vector<InlinePiece> pieces; // of the batch, before floats in it
        std::unique_ptr<Divided> divided;
        float cur_y;
        // CSS 2.1 8.3.1: at the top of an open box all margins belong to the box, later ones wait for what follows
        MarginSet mar;
        bool at_top;
        const ComputedStyle* outer_letter = nullptr;
        bool trim_first = false; // no line or block so far
        const Node* trim_last = nullptr; // the block with the last line, `box.node`: it is in the box itself

        // Finds out where the first and the last line are
        __attribute__((noinline)) void begin_trim(const std::vector<const Node*>& children) {
            trim_first = box.text_trim & kTrimStart;
            const ComputedStyle& st = style();
            if (!(box.text_trim & kTrimEnd) || ctx.is_block_content(st.shown_after())) return;
            trim_last = box.node;
            if (ctx.is_inline_content(st.shown_after())) return;
            for (size_t i = children.size(); i-- > 0;) {
                const Node* n = children[i];
                if (n->is_element()) {
                    const ComputedStyle& cst = ctx.style_of(n);
                    if (cst.display == Display::None || ctx.is_out_of_flow(cst) || cst.float_mode != FloatMode::None) continue;
                    if (ctx.is_block_level(cst.display)) trim_last = n;
                } else if (trim_view(n->text).empty()) {
                    continue;
                }
                return;
            }
        }
        void hand_trim(const Node* to) {
            ctx.line_trim = static_cast<uint8_t>((trim_first ? kTrimStart : 0) | (trim_last && trim_last == to ? kTrimEnd : 0));
        }

        BlockFlow(LayoutCtx& c, LayoutBox& b, FloatList* shared, float ch)
            : ctx(c), box(b), child_ch(ch), floats(shared ? *shared : own_floats), cur_y(b.content_box.y),
              at_top(shared && b.pad_t == 0.0f && b.style->border_top == 0.0f) {}

        const ComputedStyle& style() const { return ctx.style_of(box.node); }
        bool open_line() const { return !batch.empty() || !pieces.empty(); }
        DividedInline* inside() const { return !divided || divided->open.empty() ? nullptr : divided->open.back(); }
        float gap_with(MarginSet m) const {
            m.add(mar);
            return at_top ? 0.0f : m.sum();
        }
        void end_margins() {
            if (at_top) box.top_mar.add(mar);
            else cur_y += mar.sum();
            at_top = false;
            mar = {};
        }
        float clear_y(ClearMode cm, float y) const {
            return std::max(y, floats.lowest_bottom(cm));
        }

        __attribute__((noinline)) void flush(LineEnd* end_of = nullptr, bool last = false) {
            if (!open_line()) return;
            const float start_y = cur_y + gap_with({});
            const Rect& in = box.content_box;
            float lx, rx;
            float_bounds(floats, in, start_y, lx, rx);
            const size_t runs_before = box.inline_runs.size();
            const std::vector<InlineNode> nodes = std::exchange(batch, {});
            BlockFlow* const outer = std::exchange(ctx.float_sink, this);
            if (!end_of) hand_trim(last ? box.node : nullptr);
            const float h = ctx.layout_inline_group(box, nodes, lx, start_y, std::max(0.0f, rx - lx), child_ch, &floats, in.x, in.x + in.w, &pieces, end_of, divided.get());
            ctx.float_sink = outer;
            if (end_of) return;
            pieces.clear();
            if (divided) finish_divided();
            if (h > 0.0f || box.inline_runs.size() != runs_before) {
                trim_first = false;
                end_margins();
                cur_y = start_y + h;
            }
        }

        // After a group: what goes on in the next one, and the absolute boxes of those that are complete
        __attribute__((noinline)) void finish_divided() {
            auto& all = divided->all;
            divided->carried = divided->open;
            for (size_t i = all.size(); i-- > 0;) {
                DividedInline& d = *all[i];
                if (!d.closed) continue;
                if (d.open.pending && !d.open.pending->empty()) {
                    LayoutBox& last = d.last ? *d.last : box;
                    const Rect area = d.last ? Rect{d.from.x, d.from.y, std::max(0.0f, d.to.x + d.to.w - d.from.x), std::max(0.0f, d.to.y + d.to.h - d.from.y)}
                                              : Rect{box.content_box.x, cur_y, 0.0f, 0.0f};
                    move_to_last(*d.open.pending, d.open.node, last, &box);
                    ctx.resolve_pending_oof(*d.open.pending, area, false);
                }
                all.erase(all.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }

        // Where blocks go: in a divided element, a part of it around those that no line separates
        LayoutBox& block_parent() {
            LayoutBox* into = &box;
            if (divided) for (DividedInline* d : divided->open) {
                if (!d->part) {
                    auto b = std::make_unique<LayoutBox>();
                    b->node = d->open.node;
                    b->style = *d->open.style;
                    undecorated(b->style.edit());
                    b->dom_order = ctx.order_of(b->node);
                    b->inline_fragment = b->block_part = b->lasting = true;
                    b->border_box = b->content_box = {box.content_box.x, cur_y, box.content_box.w, -1.0f};
                    d->part = b.get();
                    into->children.push_back(std::move(b));
                }
                into = d->part;
            }
            return *into;
        }
        void grow_parts(float top, float bottom) {
            if (divided) for (DividedInline* d : divided->open) {
                if (!d->part) continue;
                Rect& r = d->part->border_box;
                const float y = r.h < 0.0f ? top : std::min(r.y, top);
                r = {r.x, y, r.w, std::max(r.h < 0.0f ? bottom : r.y + r.h, bottom) - y};
                d->part->content_box = r;
            }
        }

        __attribute__((noinline)) void divide(const Node* n, std::vector<DeferredOof>& deferred) {
            if (stack_low()) {
                ctx.truncated = true;
                return;
            }
            const ComputedStyle& st = ctx.style_of(n);
            DividedInline* const outer = inside();
            const float w = box.content_box.w;
            auto made = std::make_unique<DividedInline>();
            DividedInline& d = *made;
            d.outer = outer;
            InlinePiece& p = d.open;
            p.kind = InlinePiece::Kind::Open;
            p.node = n;
            p.style = &st;
            p.divided = &d;
            float above = 0.0f, below = 0.0f;
            ctx.text_extent(st, above, below);
            p.shift = (outer ? outer->open.shift : 0.0f) + ctx.baseline_shift(st, n->parent ? ctx.style_of(n->parent) : st, above, below);
            if (outer) p.valign = outer->open.valign;
            if (st.vertical_align == VerticalAlign::Top || st.vertical_align == VerticalAlign::Bottom) p.valign = st.vertical_align;
            p.boxes = p.lasting = true;
            p.w = ctx.start_edge(st, w);
            d.end = ctx.end_edge(st, w);
            const bool boxed = needs_inline_box(st);
            d.opacity = boxed ? 1.0f : outer ? outer->opacity * st.opacity : st.opacity;
            if (st.position != Position::Static) p.pending = std::make_shared<std::vector<PendingOof>>();
            if (!divided) divided = std::make_unique<Divided>();
            divided->all.push_back(std::move(made));
            divided->open.push_back(&d);
            batch.push_back({n, nullptr, &d, InlineNode::Edge::Open});

            auto* const saved = ctx.cur_pending_abs;
            if (p.pending) ctx.cur_pending_abs = p.pending.get();
            add_generated(n, st.shown_before(), false);
            add_inline_generated(n, st.shown_before());
            std::vector<const Node*> children;
            ctx.collect_flow_children(n, children);
            for (size_t i = 0; i < children.size(); ++i) add_child(children, i, deferred);
            add_inline_generated(n, st.shown_after());
            add_generated(n, st.shown_after(), true);
            ctx.cur_pending_abs = saved;

            batch.push_back({n, nullptr, &d, InlineNode::Edge::Close});
            d.closed = true;
            ctx.end_block_part(d, w, child_ch);
            divided->open.pop_back();
        }
        void add_child(const std::vector<const Node*>& children, size_t& i, std::vector<DeferredOof>& deferred) {
            const Node* ch = children[i];
            if (ch->is_element() && ctx.style_of(ch).display == Display::None) return;
            if (is_loose_table_part(ch)) add_table_parts(children, i);
            else if (divides(ch)) divide(ch, deferred);
            else if (!is_block(ch)) add(ch, deferred);
            else if (is_across(ch)) add_across(ch);
            else {
                const BlockPlace at = place_of(ch);
                const float top = at.top - at.own;
                size_t before;
                auto b = ctx.kept_block(ch, at.w, child_ch, at.x, top, floats, before);
                if (!b) {
                    b = ctx.layout_element_impl(ch, at.w, child_ch, at.x, top, false, -1.0f, -1.0f, &floats);
                    ctx.close_block(b.get(), ch, at.w, child_ch, at.x, top, floats, before);
                }
                if (b) add_block(std::move(b), at);
            }
        }

        // CSS 2.1 9.5: beside the current line if there is room, else below it, and not above an earlier float
        __attribute__((noinline)) void place_float(const Node* ch) {
            const ComputedStyle& cst = ctx.style_of(ch);
            const Rect& in = box.content_box;
            LineEnd line;
            line.y = cur_y + gap_with({});
            flush(&line);
            float fy = std::max(clear_y(cst.clear_mode, line.y), floats.lowest_top());
            auto fbox = ctx.layout_element(ch, in.w, child_ch, 0.0f, 0.0f, cst.width.is_auto());
            if (!fbox) return;
            const float fw = fbox->border_box.w + fbox->mar_l + fbox->mar_r, fh = fbox->border_box.h + fbox->mar_t + fbox->mar_b;
            float lx, rx;
            while (true) {
                float_bounds(floats, in, fy, lx, rx);
                if (line.content && fy < line.y + line.h) {
                    if (rx - lx - line.used >= fw - 0.5f) break;
                    fy = line.y + line.h;
                    continue;
                }
                if (rx - lx >= fw - 0.5f || (lx == in.x && rx == in.x + in.w)) break;
                const float below = floats.next_bottom(fy, false);
                if (below == std::numeric_limits<float>::infinity()) break;
                fy = below;
            }
            const float fx = cst.float_mode == FloatMode::Left ? lx : rx - fw;
            ctx.place_at(*fbox, fx + fbox->mar_l, fy + fbox->mar_t);
            floats.add({fx, fy, fw, fh, cst.float_mode});
            box.children.push_back(std::move(fbox));
        }

        // Puts a block where its margins want it
        __attribute__((noinline)) void add_block(std::unique_ptr<LayoutBox> b, const BlockPlace& at) {
            if (at.cleared) {
                end_margins();
                cur_y = at.top;
            }
            const float want = at.cleared ? at.top : cur_y + gap_with(b->top_mar), dy = want - at.top;
            if (dy != 0.0f) {
                ctx.offset_tree(*b, 0.0f, dy);
                floats.shift_from(at.floats, dy);
            }
            if (b->collapses) {
                if (!at.cleared) mar.add(b->top_mar);
                mar.add(b->bot_mar);
            } else {
                if (at_top) mar.add(b->top_mar);
                end_margins();
                cur_y = want + (b->mar_t - at.own) + b->border_box.h + (b->mar_b - at.own_below); // captions are outside the border box
                mar = b->bot_mar;
            }
            LayoutBox& into = block_parent();
            grow_parts(b->border_box.y, b->border_box.y + b->border_box.h);
            into.children.push_back(std::move(b));
        }

        BlockPlace place(const ComputedStyle& cst, const MarginSet* margins) const {
            const Rect& in = box.content_box;
            BlockPlace at{in.x, in.w, 0.0f, cst.margin.top.is_auto() ? 0.0f : ctx.len(cst.margin.top, in.w, cst.font_size), false, floats.size(),
                          cst.margin.bottom.is_auto() ? 0.0f : ctx.len(cst.margin.bottom, in.w, cst.font_size)};
            MarginSet m;
            m.add(at.own);
            const float hypo = cur_y + gap_with(margins ? *margins : m);
            at.top = clear_y(cst.clear_mode, hypo);
            at.cleared = at.top > hypo;
            return at;
        }
        __attribute__((noinline)) BlockPlace place_of(const Node* ch) {
            flush();
            const ComputedStyle& cst = ctx.style_of(ch);
            const MarginSet margins = ctx.top_margins(ch, box.content_box.w);
            const float hypo = cur_y + gap_with(margins);
            BlockPlace at = place(cst, &margins);
            if (!floats.empty() && ctx.is_bfc_root(ch, cst)) ctx.beside_floats(ch, floats, box.content_box, child_ch, at.top, at.x, at.w);
            at.cleared = at.top > hypo;
            hand_trim(ch);
            trim_first = false;
            return at;
        }
        void add_inline_generated(const Node* of, const std::shared_ptr<ComputedStyle>& pst) {
            if ((ctx.is_inline_content(pst) && !is_table_part(pst->display)) || ctx.is_oof_content(pst)) batch.push_back({of, pst.get(), inside()});
        }
        __attribute__((noinline)) void add_generated(const Node* of, const std::shared_ptr<ComputedStyle>& pst, bool after) {
            if (ctx.is_float_content(pst)) return place_float(ctx.stand_in_for(of, *pst, after, false));
            if (ctx.is_inline_content(pst) && is_table_part(pst->display)) {
                size_t i = 0;
                return add_table_parts({ctx.stand_in_for(of, *pst, after, false)}, i);
            }
            if (!ctx.is_block_content(pst)) return;
            flush();
            const BlockPlace at = place(*pst, nullptr);
            if (auto b = ctx.layout_pseudo_box(of, *pst, at.w, child_ch, at.x, at.top - at.own, &floats)) {
                trim_first = trim_first && b->border_box.h <= 0.0f;
                add_block(std::move(b), at);
            }
        }

        // Up to the first child: markers and ::before
        __attribute__((noinline)) void begin() {
            const Node* node = box.node;
            const ComputedStyle& st = style();
            const bool block = st.display == Display::Block || st.display == Display::ListItem;
            outer_letter = ctx.first_letter;
            if (st.pseudos->first_letter && st.display != Display::Inline) {
                ctx.first_letter = st.pseudos->first_letter.get();
                ctx.first_letter_of = node;
            } else if (!block || st.float_mode != FloatMode::None || ctx.is_out_of_flow(st)) {
                ctx.first_letter = nullptr;
            }
            if (st.list_style_inside) {
                if (const ComputedStyle* marker = ctx.marker_of(node)) batch.push_back({node, marker});
            } else if (const ComputedStyle* m = st.float_mode == FloatMode::None ? ctx.marker_of(node) : nullptr; m && !m->content_parts) {
                InlineRun bullet;
                bullet.node = node;
                bullet.text = m->content;
                const bool own = st.marker_style && st.marker_style->has_content;
                const float marker_w = !own && st.list_style < ListStyle::DisclosureOpen ? ctx.symbol_offset(*m) + 7.0f
                                     : ctx.measure_text_spaced(bullet.text, *m) + (!own && st.list_style < ListStyle::Decimal ? m->font_size * 0.4f : 0.0f);
                bullet.rect = {m->direction == Direction::Rtl ? box.content_box.x + box.content_box.w : box.content_box.x - marker_w, cur_y, marker_w, ctx.line_height_of(st)};
                bullet.color = m->color;
                bullet.ink = m->text_ink;
                bullet.font_size = m->font_size;
                bullet.font_weight = m->font_weight;
                bullet.font_italic = m->font_italic;
                bullet.font_family = m->font_family;
                bullet.font_families = m->font_families;
                bullet.letter_spacing = m->letter_spacing;
                bullet.visible = m->visible;
                ctx.set_line(bullet, m->direction);
                box.inline_runs.push_back(std::move(bullet));
            }
            add_generated(node, st.shown_before(), false);
            ctx.push_generated(batch, node, st.shown_before());
        }

        bool is_loose_table_part(const Node* ch) const {
            if (!ch->is_element()) return false;
            const ComputedStyle& cst = ctx.style_of(ch);
            return is_table_part(cst.display) && !ctx.is_out_of_flow(cst) && cst.float_mode == FloatMode::None;
        }
        __attribute__((noinline)) void add_table_parts(const std::vector<const Node*>& children, size_t& i) {
            flush();
            end_margins();
            const float top = cur_y;
            LayoutBox& into = block_parent();
            cur_y = ctx.layout_loose_table_parts(into, children, i, box.content_box.x, cur_y, box.content_box.w);
            grow_parts(top, cur_y);
        }

        bool is_block(const Node* ch) const {
            if (!ch->is_element()) return false;
            const ComputedStyle& cst = ctx.style_of(ch);
            return !ctx.is_out_of_flow(cst) && cst.float_mode == FloatMode::None && ctx.is_block_level(cst.display);
        }
        bool divides(const Node* ch) const {
            if (!ch->is_element()) return false;
            const ComputedStyle& cst = ctx.style_of(ch);
            return !ctx.is_out_of_flow(cst) && cst.float_mode == FloatMode::None && ctx.inline_has_block_descendant(ch);
        }

        // Text, inline elements, floats and what is out of the flow
        __attribute__((noinline)) void add(const Node* ch, std::vector<DeferredOof>& deferred) {
            if (ch->is_element()) {
                const ComputedStyle& cst = ctx.style_of(ch);
                if (ctx.is_out_of_flow(cst)) {
                    if (!open_line() && ctx.is_block_level(cst.display)) {
                        const float dy = cur_y + gap_with({}) - box.content_box.y;
                        const DividedInline* d = cst.position == Position::Fixed ? nullptr : inside();
                        while (d && !d->open.pending) d = d->outer;
                        if (d) d->open.pending->push_back({&box, ch, 0.0f, dy});
                        else deferred.push_back({ch, style().direction == Direction::Rtl ? box.content_box.w : 0.0f, dy, style().direction == Direction::Rtl});
                        return;
                    }
                } else if (cst.float_mode != FloatMode::None) {
                    place_float(ch);
                    return;
                }
            } else if (const WhiteSpace ws = style().white_space; !open_line() && ch->is_text() && ws != WhiteSpace::Pre && ws != WhiteSpace::PreWrap &&
                       ws != WhiteSpace::PreLine && trim_view(ch->text).empty()) {
                return;
            }
            batch.push_back({ch, nullptr, inside()});
        }

        // CSS Multi-column 1 6.1: elements across all columns of the container
        bool is_across(const Node* ch) const { return ctx.across && is_block(ch) && ctx.style_of(ch).column_span_all; }
        __attribute__((noinline)) void add_across(const Node* ch) {
            flush();
            end_margins();
            cur_y = clear_y(ClearMode::Both, cur_y);
            auto b = ctx.layout_element(ch, ctx.across->w, child_ch, ctx.across->x, cur_y, false);
            if (!b) return;
            b->spans_columns = true;
            const float top = cur_y;
            cur_y = b->border_box.y + b->border_box.h + b->mar_b;
            LayoutBox& into = block_parent();
            grow_parts(top, cur_y);
            into.children.push_back(std::move(b));
        }
        // A marker with pictures stands on the first line
        __attribute__((noinline)) void add_outside_pictures() {
            const ComputedStyle* m = ctx.marker_of(box.node);
            if (!m || !m->content_parts) return;
            const auto it = ctx.outside_markers.try_emplace(box.node, *m).first;
            it->second.display = Display::Block;
            it->second.position = Position::Absolute;
            const float top = box.content_box.y;
            const Node* made = ctx.stand_in_for(box.node, it->second, LayoutCtx::StandIn::Marker, false, {});
            auto b = ctx.layout_element_impl(made, 10000.0f, 0.0f, 0.0f, top, true, -1.0f);
            if (!b) return;
            float line = 0.0f, own = 0.0f;
            const float y = ctx.find_baseline(box, true, line) && ctx.find_baseline(*b, true, own) ? line - own : 0.0f;
            const float x = m->direction == Direction::Rtl ? box.content_box.x + box.content_box.w + b->mar_l : box.content_box.x - b->border_box.w - b->mar_r;
            offset_tree(*b, x - b->border_box.x, y);
            box.children.push_back(std::move(b));
        }
        // Of an anonymous box, whose node is that of another one
        void end_anonymous() {
            flush(nullptr, true);
            end_margins();
            cur_y = std::max(cur_y, own_floats.lowest_bottom(ClearMode::Both));
            box.content_box.h = std::max(0.0f, cur_y - box.content_box.y);
        }
        // ::after, and the margins at the end; `open`: nothing keeps them inside
        __attribute__((noinline)) void end(bool open) {
            const ComputedStyle& st = style();
            const bool floats_beside = ctx.is_float_content(st.shown_after());
            if (floats_beside) add_generated(box.node, st.shown_after(), true);
            ctx.push_generated(batch, box.node, st.shown_after());
            flush(nullptr, true);
            if (!floats_beside) add_generated(box.node, st.shown_after(), true);
            if (st.pseudos->first_letter) ctx.first_letter = nullptr;
            else if (st.float_mode != FloatMode::None) ctx.first_letter = outer_letter;
            if (at_top) {
                box.top_mar.add(mar);
                box.collapses = open;
            } else if (open) {
                box.bot_mar.add(mar);
            } else {
                cur_y += mar.sum();
            }
            cur_y = std::max(cur_y, own_floats.lowest_bottom(ClearMode::Both));
            box.content_box.h = std::max(0.0f, cur_y - box.content_box.y);
            if (st.display == Display::ListItem && !st.list_style_inside && st.float_mode == FloatMode::None) add_outside_pictures();
        }
    };

    // CSS Multi-column 1 3.4: how many columns there are, 1 if it is none of these boxes
    int column_count_of(const ComputedStyle& st, float content_w) const {
        if (content_w <= 0.0f || (st.column_count <= 0 && st.column_width.is_auto()) || st.writing_mode != WritingMode::HorizontalTb) return 1;
        if (st.column_width.is_auto()) return st.column_count;
        const float gap = column_gap_of(st, content_w), w = std::max(1.0f, len(st.column_width, content_w, st.font_size));
        const int fit = static_cast<int>(std::max(1.0f, std::floor((content_w + gap + 0.01f) / (w + gap))));
        return st.column_count > 0 ? std::min(st.column_count, fit) : fit;
    }
    static bool has_columns(const ComputedStyle& st) {
        return (st.column_count > 0 || !st.column_width.is_auto()) && st.writing_mode == WritingMode::HorizontalTb &&
               (st.display == Display::Block || st.display == Display::InlineBlock || st.display == Display::ListItem || st.display == Display::TableCell);
    }
    // Width of all columns when one is as wide as its content, w; a column-width is taken as far as it helps
    float columns_width(const ComputedStyle& st, float w, bool min) const {
        if (!has_columns(st)) return w;
        const int count = std::max(1, st.column_count);
        const float all = static_cast<float>(count) * w + static_cast<float>(count - 1) * column_gap_of(st, 0.0f);
        if (st.column_width.is_auto()) return all;
        const float own = len(st.column_width, 0.0f, st.font_size);
        return min ? std::min(w, own) : all + static_cast<float>(count) * std::max(0.0f, own - w);
    }
    float column_gap_of(const ComputedStyle& st, float content_w) const { return st.col_gap_explicit ? gap_of(st.col_gap, content_w, st) : st.font_size; }

    // Lays out the children in one column and divides them; elements with column-span: all are between such parts
    __attribute__((noinline)) void layout_columns(LayoutBox& box, const Node* node, int count, float child_ch, float limit, std::vector<DeferredOof>& deferred) {
        const ComputedStyle& st = style_of(node);
        const Rect all = box.content_box;
        ColumnArea area;
        area.gap = column_gap_of(st, all.w);
        area.count = count;
        area.backwards = st.direction == Direction::Rtl;
        const std::string* fill = st.svg.find("column-fill");
        area.balance = !fill || *fill != "auto";
        const float w = std::max(1.0f, (all.w - static_cast<float>(count - 1) * area.gap) / static_cast<float>(count));
        std::vector<const Node*> children;
        collect_flow_children(node, children);
        std::array<std::pair<std::vector<PendingOof>*, size_t>, 2> waiting{{{cur_pending_abs, 0}, {cur_pending_fixed, 0}}};
        for (auto& [list, known] : waiting) if (list) known = list->size();
        std::vector<DeferredOof> loose;
        box.content_box = {all.x, all.y, w, 0.0f};
        const bool outer_notes = std::exchange(notes_lines, true);
        const Rect* const outer_across = std::exchange(across, &all);
        {
            BlockFlow flow(*this, box, nullptr, child_ch);
            flow.begin();
            for (size_t i = 0; i < children.size(); ++i) flow.add_child(children, i, loose);
            flow.end(false);
        }
        across = outer_across;
        notes_lines = outer_notes;
        struct Place { PendingOof* of; float x, y; };
        std::vector<Place> places;
        for (const auto& [list, known] : waiting)
            for (size_t k = known; list && k < list->size(); ++k) {
                PendingOof& o = (*list)[k];
                places.push_back({&o, o.parent_box->content_box.x + o.static_dx, o.parent_box->content_box.y + o.static_dy});
            }
        area.first = {all.x, all.y, w, limit};
        const ColumnDivision now = divide_into_columns(box, all.y + box.content_box.h, area);
        for (const Place& p : places) {
            const ColumnPart& to = now.at(p.y);
            p.of->static_dx = p.x + to.dx - p.of->parent_box->content_box.x;
            p.of->static_dy = p.y + to.dy - p.of->parent_box->content_box.y;
        }
        for (const DeferredOof& o : loose) {
            const ColumnPart& to = now.at(all.y + o.static_dy);
            deferred.push_back({o.node, o.static_dx + to.dx, o.static_dy + to.dy, o.right});
        }
        if (st.column_rule_style > BorderStyle::Hidden && st.column_rule_width > 0.0f)
            for (size_t c = 1; c < now.parts.size(); ++c) {
                const ColumnPart &p = now.parts[c], &before = now.parts[c - 1];
                if (!p.first && p.height > 0.0f) box.column_rules.push_back({all.x + std::max(before.dx, p.dx) - area.gap * 0.5f, p.top, p.height});
            }
        box.content_box = {all.x, all.y, all.w, now.height};
    }

    // CSS 2.1 §10.1 & §10.6.4: resolve deferred out-of-flow boxes against their true finalized
    // containing block (nearest positioned ancestor's padding box for `absolute`, viewport for `fixed`),
    // attaching each box to its DOM parent in exact document tree order.
    std::vector<const Node*> top_nodes{}; // found so far
    const Node* top_now = nullptr;        // gets its box

    // CSS Position 4 4: its elements are beside the root, whatever contains them
    void place_top_layer(LayoutBox& root, const Rect& icb) {
        auto place = [&](const Node* n, const ComputedStyle& st, uint32_t at) {
            std::vector<PendingOof> one{{&root, n, -root.content_box.x, -root.content_box.y}};
            top_now = n;
            resolve_pending_oof(one, icb, st.position == Position::Fixed, &root);
            for (auto& ch : root.children) if (ch->node == n) ch->top_layer = at;
        };
        if (const Node* transition = doc ? doc->transition_root() : nullptr; transition && style_of(transition).display != Display::None) top_nodes.push_back(transition);
        for (size_t i = 0; i < top_nodes.size(); ++i) { // grows
            const Node* n = top_nodes[i];
            const ComputedStyle& st = style_of(n);
            place(n, st, 2 * n->top_order + 1);
            if (const auto& back = st.pseudos->backdrop; back && back->display != Display::None) place(stand_in_for(n, *back, StandIn::Backdrop, false, {}), *back, 2 * n->top_order);
        }
    }

    // CSS Position 3 3.5.1: the room of a box without insets goes from its static position to the edge of the containing block
    float static_room(const LayoutBox& parent, const ComputedStyle& st, float static_x, bool right, float ref_x, float ref_w) const {
        const ComputedStyle& ps = parent.style;
        const bool flex = ps.display == Display::Flex || ps.display == Display::InlineFlex, grid = ps.display == Display::Grid || ps.display == Display::InlineGrid;
        const Rect& in = parent.content_box;
        if (!flex && !grid) return right ? static_x - ref_x : ref_x + ref_w - static_x;
        enum class At : uint8_t { Start, Center, End } at = At::Start;
        if (flex && (ps.flex_dir == FlexDir::Row || ps.flex_dir == FlexDir::RowReverse)) {
            const bool reversed = ps.flex_dir == FlexDir::RowReverse;
            const JustifyContent jc = used_content(plain_align(ps.justify_content), 0.0f, 1, reversed, ps.direction == Direction::Rtl, true);
            if (jc == JustifyContent::Center || jc == JustifyContent::SpaceAround || jc == JustifyContent::SpaceEvenly) at = At::Center;
            else if ((jc == JustifyContent::FlexEnd) != (reversed != (ps.direction == Direction::Rtl))) at = At::End;
        } else {
            const AlignItems self = flex ? st.align_self : st.justify_self, items = flex ? ps.align_items : ps.justify_items;
            const AlignItems al = used_align(plain_align(self != AlignItems::Auto ? self : items), 0.0f, flex && ps.flex_wrap == FlexWrap::WrapReverse);
            const bool named = grid && plain_align(self != AlignItems::Auto ? self : items) >= AlignItems::Left;
            if (al == AlignItems::Center) at = At::Center;
            else if ((al == AlignItems::FlexEnd) != (!named && ps.direction == Direction::Rtl)) at = At::End;
        }
        if (grid && ps.position != Position::Static && st.position == Position::Absolute) return ref_w;
        const float before = in.x - ref_x, after = ref_x + ref_w - in.x - in.w;
        if (at == At::Center) return in.w + 2.0f * std::min(before, after);
        return at == At::End ? in.w + before : in.w + after;
    }

    // CSS Anchor Positioning 1: the boxes that have a name, by it, in the order of the layout
    struct Anchor {
        const Node* node;
        Rect at;
        bool fixed;
    };
    using Anchors = std::unordered_map<std::string, std::vector<Anchor>>;

    static void find_anchors(const LayoutBox& in, bool fixed, Anchors& out) {
        std::vector<std::pair<const LayoutBox*, bool>> todo{{&in, fixed}};
        while (!todo.empty()) {
            const auto [b, inside] = todo.back();
            todo.pop_back();
            const bool fix = inside || b->style->position == Position::Fixed;
            if (b->style->anchor) for (const std::string& name : b->style->anchor->names) {
                std::vector<Anchor>& of = out[name];
                const Rect& r = b->border_box;
                // Parts of an inline box on several lines are one anchor
                if (!of.empty() && of.back().node == b->node) {
                    Rect& at = of.back().at;
                    const float x = std::min(at.x, r.x), y = std::min(at.y, r.y);
                    at = {x, y, std::max(at.x + at.w, r.x + r.w) - x, std::max(at.y + at.h, r.y + r.h) - y};
                } else {
                    of.push_back({b->node, r, fix});
                }
            }
            for (size_t i = b->children.size(); i-- > 0;) todo.emplace_back(b->children[i].get(), fix);
        }
    }

    // The last one that the target can see: anchor-scope keeps a name inside of its element
    const Anchor* anchor_for(const Anchors& all, const std::string& name, const Node* target) const {
        const auto it = all.find(name);
        if (it == all.end()) return nullptr;
        const uint32_t at = order_of(target);
        const auto hidden = [&](const Node* n) {
            if (const StandIn* s = stand_in(n)) n = s->owner;
            for (; n; n = flat_parent(n)) {
                const AnchorStyle* a = n->is_element() ? style_of(n).anchor.get() : nullptr;
                if (!a || !(a->scope_all || std::find(a->scope.begin(), a->scope.end(), name) != a->scope.end())) continue;
                return at < order_of(n) || at >= end_order_of(n);
            }
            return false;
        };
        for (size_t i = it->second.size(); i-- > 0;) if (!hidden(it->second[i].node)) return &it->second[i];
        return nullptr;
    }

    // How one try of position-try-fallbacks places a box
    struct AnchorPlace {
        ComputedStyle style;   // with the insets in pixels
        Rect in;               // the containing block, or the part of it that position-area selects
        Rect anchor;
        bool found = false, area = false;
        AreaTracks tracks;
        float width = -1.0f, height = -1.0f; // of the border box, from anchor-size()
    };

    __attribute__((noinline)) std::unique_ptr<AnchorPlace> anchor_place(const Node* node, const ComputedStyle& st, const Rect& block, const Anchors& all, bool fixed) {
        auto out = std::make_unique<AnchorPlace>();
        out->style = st;
        const AnchorStyle& a = *st.anchor;
        const auto rect_of = [&](const Anchor& of) {
            Rect r = of.at;
            if (of.fixed != fixed) follows_page = true, r.x += fixed ? -page_x : page_x, r.y += fixed ? -page_y : page_y; // what is fixed is placed in the window
            return r;
        };
        if (const Anchor* def = a.target.empty() ? nullptr : anchor_for(all, a.target, node)) out->anchor = rect_of(*def), out->found = true;
        const bool rtl = st.direction == Direction::Rtl;
        out->in = block;
        if (out->area = !a.area.empty(); out->area) {
            AreaTracks& t = out->tracks = area_tracks(a.area, rtl);
            if (out->found) {
                const Rect& r = out->anchor;
                const float x[] = {std::min(block.x, r.x), r.x, r.x + r.w, std::max(block.x + block.w, r.x + r.w)}, y[] = {std::min(block.y, r.y), r.y, r.y + r.h, std::max(block.y + block.h, r.y + r.h)};
                out->in = {x[t.left], y[t.top], x[t.right + 1] - x[t.left], y[t.bottom + 1] - y[t.top]};
            }
        }
        ComputedStyle& s = out->style;
        const Rect& in = out->in;
        const auto value = [&](AnchorSlot slot) -> Length {
            const std::string& text = a.values[static_cast<size_t>(slot)];
            const bool across = slot == AnchorSlot::Left || slot == AnchorSlot::Right || slot == AnchorSlot::Width, size = slot == AnchorSlot::Width || slot == AnchorSlot::Height;
            const bool end = slot == AnchorSlot::Right || slot == AnchorSlot::Bottom, back = across && rtl;
            const std::string plain = replace_anchor_calls(text, [&](const AnchorCall& call) -> std::string {
                Rect r = out->anchor;
                if (!call.name.empty()) {
                    const Anchor* of = anchor_for(all, std::string(call.name), node);
                    if (!of) return {};
                    r = rect_of(*of);
                } else if (!out->found) {
                    return {};
                }
                const std::string side = ascii_lower(call.side);
                if (call.size) {
                    const bool wide = side.empty() ? across : side == "width" || side == "inline" || side == "self-inline";
                    return std::to_string(wide ? r.w : r.h) + "px";
                }
                if (size) return {};
                float part = 0.0f; // from the left or the top
                if (side == "left" || side == "right" || side == "top" || side == "bottom") {
                    if ((side == "left" || side == "right") != across) return {};
                    part = side == "right" || side == "bottom" ? 1.0f : 0.0f;
                } else if (side == "center") {
                    part = 0.5f;
                } else if (side == "inside" || side == "outside") {
                    part = (side == "inside") == end ? 1.0f : 0.0f;
                } else if (side == "start" || side == "end" || side == "self-start" || side == "self-end") {
                    part = side.ends_with("end") != back ? 1.0f : 0.0f;
                } else if (side.size() > 1 && side.back() == '%' && parse_float(side.substr(0, side.size() - 1), part)) {
                    part = back ? 1.0f - part / 100.0f : part / 100.0f;
                } else {
                    return {};
                }
                const float at = across ? r.x + r.w * part : r.y + r.h * part;
                return std::to_string(across ? (end ? in.x + in.w - at : at - in.x) : end ? in.y + in.h - at : at - in.y) + "px";
            });
            Length l = Length::auto_len();
            if (plain.empty() || !parse_css_length(plain, l)) return Length::auto_len();
            return l;
        };
        const auto given = [&](AnchorSlot slot) { return !a.values[static_cast<size_t>(slot)].empty(); };
        if (given(AnchorSlot::Left)) s.left = value(AnchorSlot::Left);
        if (given(AnchorSlot::Right)) s.right = value(AnchorSlot::Right);
        if (given(AnchorSlot::Top)) s.top = value(AnchorSlot::Top);
        if (given(AnchorSlot::Bottom)) s.bottom = value(AnchorSlot::Bottom);
        // Aligned in the area, automatic insets are zero
        const auto zero = [](Length& l) { if (l.is_auto()) l = Length::px(0.0f); };
        if (out->area || a.center_x) zero(s.left), zero(s.right);
        if (out->area || a.center_y) zero(s.top), zero(s.bottom);
        const auto border_box = [&](AnchorSlot slot, float base, float around) {
            const Length l = value(slot);
            return l.is_auto() ? -1.0f : std::max(around, len(l, base, st.font_size) + (st.box_sizing == BoxSizing::BorderBox ? 0.0f : around));
        };
        const auto used = [&](const Length& l) { return l.is_auto() ? 0.0f : len(l, in.w, st.font_size); };
        if (given(AnchorSlot::Width)) out->width = border_box(AnchorSlot::Width, in.w, st.border_left + st.border_right + used(st.padding.left) + used(st.padding.right));
        if (given(AnchorSlot::Height)) out->height = border_box(AnchorSlot::Height, in.h, st.border_top + st.border_bottom + used(st.padding.top) + used(st.padding.bottom));
        return out;
    }

    // In the order in which they are tried; the last one counts if none fits
    __attribute__((noinline)) std::vector<StyleRef> tries_of(const Node* node, const StyleRef& base, const Rect& block, const Anchors& all, bool fixed) {
        std::vector<StyleRef> out{base};
        const AnchorStyle* a = base->anchor.get();
        if (!a || a->tries.empty()) return out;
        for (size_t i = 0; i < a->tries.size(); ++i) {
            const std::string& how = a->tries[i];
            const bool named = !try_name(how).empty(), across = try_flips(how, "flip-inline"), down = try_flips(how, "flip-block");
            if (named && (i >= a->rules.size() || !a->rules[i])) continue;
            ComputedStyle& s = out.emplace_back(base).edit();
            if (named) a->rules[i]->apply(s);
            AnchorStyle own = *s.anchor;
            if (!named && !across && !down) own.area = position_area_text(how);
            own.tried = true;
            s.anchor = std::make_shared<const AnchorStyle>(std::move(own));
            flip_position(s, across, down);
        }
        if (a->order != TryOrder::Normal) {
            const bool horizontal = base->writing_mode == WritingMode::HorizontalTb;
            const bool across = a->order == TryOrder::Width || a->order == (horizontal ? TryOrder::InlineSize : TryOrder::BlockSize);
            std::vector<std::pair<float, StyleRef>> by_room;
            for (StyleRef& t : out) {
                const std::unique_ptr<AnchorPlace> spot = anchor_place(node, *t, block, all, fixed);
                const auto used = [&](const Length& l, float of) { return l.is_auto() ? 0.0f : len(l, of, t->font_size); };
                const ComputedStyle& s = spot->style;
                const float room = across ? spot->in.w - used(s.left, spot->in.w) - used(s.right, spot->in.w) : spot->in.h - used(s.top, spot->in.h) - used(s.bottom, spot->in.h);
                by_room.emplace_back(room, std::move(t));
            }
            std::stable_sort(by_room.begin(), by_room.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
            for (size_t i = 0; i < out.size(); ++i) out[i] = std::move(by_room[i].second);
        }
        out.push_back(base);
        return out;
    }

    // Where the margin box of `size` begins between `from` and `from + room`
    static float aligned_at(AlignItems self, bool to_anchor, bool found, uint8_t first, uint8_t last, float from, float room, float size, float middle) {
        const float free = room - size;
        const AlignItems al = used_align(plain_align(self), 0.0f);
        const bool normal = al == AlignItems::Auto || al == AlignItems::Stretch;
        if (to_anchor || (normal && first == 0 && last == 2)) { // stays inside as long as it fits
            const float at = found ? middle - size * 0.5f : from + free * 0.5f;
            return free < 0.0f ? at : std::clamp(at, from, from + free);
        }
        if (normal && !found) return from; // nothing to be beside of
        if (al == AlignItems::Center || (normal && first == last && first == 1)) return from + free * 0.5f;
        return al == AlignItems::FlexEnd || (normal && first == 0) ? from + free : from;
    }

    // CSS Grid 9: the area of an absolute box between two lines; `auto` and lines that are not there stay at the padding edges
    static void narrow_to_lines(const GridLine& a, const GridLine& b, const GridAxisLines& axis, const std::vector<float>& at, const std::vector<float>& size, float& from, float& to) {
        const int n = static_cast<int>(size.size());
        int s = a.is_line() ? axis.resolve_line(a, false) : 0, e = b.is_line() ? axis.resolve_line(b, true) : 0;
        if (s > 0 && b.is_span()) e = axis.span_forward(s, b.span, b.name);
        else if (e > 0 && a.is_span()) s = axis.span_backward(e, a.span, a.name);
        if (s > 0 && e > 0 && e < s) std::swap(s, e);
        if (s > 0 && s == e) e = s + 1;
        const auto end_of = [&](int track) { return at[static_cast<size_t>(track)] + size[static_cast<size_t>(track)]; };
        if (n > 0 && s > 0 && s <= n + 1) from = s <= n ? at[static_cast<size_t>(s - 1)] : end_of(n - 1);
        if (n > 0 && e > 0 && e <= n + 1) to = e > 1 ? end_of(e - 2) : at[0];
    }

    __attribute__((noinline)) static Rect grid_area_of(const LayoutBox& grid, const ComputedStyle& st, const Rect& padding_box) {
        const ComputedStyle& gs = *grid.style;
        const LayoutBox::GridTracks& t = *grid.grid_tracks;
        const auto axis = [&](bool cols) {
            const size_t listed = std::max((cols ? gs.grid->cols : gs.grid->rows).size(), static_cast<size_t>(cols ? gs.grid->areas.cols : gs.grid->areas.rows));
            return GridAxisLines{cols ? &gs.grid->col_lines : &gs.grid->row_lines, &gs.grid->areas, cols, static_cast<int>(is_subgrid(gs, cols) ? (cols ? t.cols : t.rows).size() : listed)};
        };
        const Rect& in = grid.content_box;
        const bool rtl = gs.direction == Direction::Rtl;
        float x0 = rtl ? in.x + in.w - padding_box.x - padding_box.w : padding_box.x - in.x, x1 = x0 + padding_box.w;
        float y0 = padding_box.y - in.y, y1 = y0 + padding_box.h;
        narrow_to_lines(st.grid->col_start, st.grid->col_end, axis(true), t.col_at, t.cols, x0, x1);
        narrow_to_lines(st.grid->row_start, st.grid->row_end, axis(false), t.row_at, t.rows, y0, y1);
        return {rtl ? in.x + in.w - x1 : in.x + x0, in.y + y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    }

    void resolve_pending_oof(std::vector<PendingOof>& items, const Rect& cb_rect, bool is_fixed_pass, const LayoutBox* block = nullptr) {
        std::vector<LayoutBox*> touched;
        Anchors anchors;
        bool anchors_known = false;
        for (size_t idx = 0; idx < items.size(); ++idx) {
            const PendingOof item = items[idx]; // copy by value: layout may append to `items`
            if (!item.parent_box) continue;
            if (item.node->top_layer && item.node != top_now) {
                if (std::find(top_nodes.begin(), top_nodes.end(), item.node) == top_nodes.end()) top_nodes.push_back(item.node);
                continue;
            }
            Rect whole = is_fixed_pass ? Rect{0.0f, 0.0f, vw, vh} : Rect{cb_rect.x, cb_rect.y, std::max(cb_rect.w, 0.0f), std::max(cb_rect.h, 0.0f)};
            const StyleRef base = shared_style(item.node);
            const bool in_area = block == item.parent_box && block->grid_tracks;
            if (in_area) whole = grid_area_of(*block, *base, whole);
            const bool anchored = base->anchor && (base->anchor->places() || !base->anchor->tries.empty());
            if (anchored && !std::exchange(anchors_known, true)) find_anchors(block ? *block : *item.parent_box, is_fixed_pass && !block, anchors);
            // Without a try that fits it is the first one
            const std::vector<StyleRef> tries = tries_of(item.node, base, whole, anchors, is_fixed_pass);
            std::unique_ptr<LayoutBox> ob;
            for (size_t attempt = 0; attempt < tries.size(); ++attempt) {
            const bool again = attempt + 1 == tries.size(); // also the only one
            const ComputedStyle& own = *tries[attempt];
            const std::unique_ptr<AnchorPlace> spot = anchored ? anchor_place(item.node, own, whole, anchors, is_fixed_pass) : nullptr;
            const float ref_x = spot ? spot->in.x : whole.x;
            const float ref_y = spot ? spot->in.y : whole.y;
            const float ref_w = spot ? spot->in.w : whole.w;
            const float ref_h = spot ? spot->in.h : whole.h;

            const float static_x = item.parent_box->content_box.x + item.static_dx;
            const float static_y = item.parent_box->content_box.y + item.static_dy;

            const ComputedStyle& ost = spot ? spot->style : own;
            // A replaced element keeps its own size between the insets (CSS 2.1 10.3.8 and 10.6.5)
            const std::string& tag = item.node->tag;
            const bool replaced = is_img(item.node) || tag == "video" || tag == "canvas" || tag == "iframe" || tag == "svg";
            const bool in_x = !ost.left.is_auto() && !ost.right.is_auto(), in_y = !ost.top.is_auto() && !ost.bottom.is_auto();
            // CSS Align 3 4.1: unless it is aligned, a box without a size fills the space between the insets
            const bool align_x = spot && (spot->area || ost.anchor->center_x), align_y = spot && (spot->area || ost.anchor->center_y);
            const auto fills = [](AlignItems al, bool aligned) { al = plain_align(al); return (al == AlignItems::Auto && !aligned) || al == AlignItems::Stretch; };
            // CSS Sizing 4, 5.1: with a ratio one of both fills it, unless stretch is asked for
            const bool ratio = !replaced && ost.aspect_ratio > 0.0f, tall = has_definite_h(ost.height, ref_h) || (in_y && ost.height.is_auto() && plain_align(ost.align_self) == AlignItems::Stretch);
            const bool has_lr = !replaced && in_x && ost.width.is_auto() && !(ratio && tall && plain_align(ost.justify_self) != AlignItems::Stretch) && fills(ost.justify_self, align_x) && ost.display != Display::Table && !(spot && spot->width >= 0.0f);
            const bool has_tb = !replaced && in_y && ost.height.is_auto() && !(ratio && (has_lr || !ost.width.is_auto()) && plain_align(ost.align_self) != AlignItems::Stretch) && fills(ost.align_self, align_y) && ost.display != Display::Table && !(spot && spot->height >= 0.0f);
            const auto used = [&](const Length& l, float base) { return l.is_auto() ? 0.0f : len(l, base, ost.font_size); };
            const float in_l = used(ost.left, ref_w), in_r = used(ost.right, ref_w), in_t = used(ost.top, ref_h), in_b = used(ost.bottom, ref_h);
            float room = ref_w - in_l - in_r;
            if (ost.left.is_auto() && ost.right.is_auto()) room = static_room(*item.parent_box, ost, static_x, item.right, ref_x, ref_w);
            float target_w = std::max(0.0f, room - used(ost.margin.left, ref_w) - used(ost.margin.right, ref_w));
            if (ratio && has_lr && !tall)
                target_w = within_ratio_limits(nullptr, ost, target_w, ref_h, ref_w, paddings_w(ost, ref_w) + ost.border_left + ost.border_right,
                                               std::max(0.0f, used(ost.padding.top, ref_w)) + std::max(0.0f, used(ost.padding.bottom, ref_w)) + ost.border_top + ost.border_bottom);
            const float target_h = std::max(0.0f, ref_h - in_t - in_b - used(ost.margin.top, ref_w) - used(ost.margin.bottom, ref_w));
            oof_room = std::max(0.0f, room);
            struct Around {
                LayoutCtx& in;
                const Node* node;
                float taken;
                ~Around() { in.oof_node = node, in.oof_taken = taken; }
            } const around{*this, oof_node, oof_taken};
            oof_node = item.node;
            oof_taken = ost.top.is_auto() && ost.bottom.is_auto() ? std::max(0.0f, static_y - ref_y) : in_t + in_b;
            const Trying with{item.node, tries[attempt], trying};
            if (own.anchor && own.anchor->tried) trying = &with;
            ob = layout_element_impl(item.node, ref_w, ref_h,
                                     ref_x, ref_y, !has_lr && ost.width.is_auto(),
                                     has_lr ? target_w : spot ? spot->width : -1.0f,
                                     has_tb ? target_h : spot ? spot->height : -1.0f);
            trying = with.outer;
            if (!ob) break;
            // CSS 2.1 §10.3.7 & §10.6.4 / CSS Position 3: when both insets on an axis are `auto`,
            // both `position: absolute` and `position: fixed` use the box's static position.
            float nx = item.right ? static_x - ob->border_box.w - ob->mar_r : static_x + ob->mar_l, ny = static_y + ob->mar_t;

            // CSS Flexbox L1 §4.1: Static position of an out-of-flow child of a flex container
            // respects justify-content (main axis) and align-items / align-self (cross axis) when insets are auto.
            const LayoutBox& pbox = *item.parent_box;
            const bool is_flex_parent = (pbox.style->display == Display::Flex || pbox.style->display == Display::InlineFlex);
            const bool auto_x = ost.left.is_auto() && ost.right.is_auto();
            const bool auto_y = ost.top.is_auto() && ost.bottom.is_auto();
            if (is_flex_parent && (auto_x || auto_y)) {
                const bool is_row = (pbox.style->flex_dir == FlexDir::Row || pbox.style->flex_dir == FlexDir::RowReverse);
                const bool reversed = (pbox.style->flex_dir == FlexDir::RowReverse || pbox.style->flex_dir == FlexDir::ColumnReverse);
                const float ow = ob->border_box.w + ob->mar_l + ob->mar_r;
                const float oh = ob->border_box.h + ob->mar_t + ob->mar_b;
                const float main_avail = is_row ? pbox.content_box.w : pbox.content_box.h;
                const float cross_avail = is_row ? pbox.content_box.h : pbox.content_box.w;
                const float main_size = is_row ? ow : oh;
                const float cross_size = is_row ? oh : ow;

                const bool prtl = pbox.style->direction == Direction::Rtl;
                // Here `safe` changes nothing, and spaces around one item center it
                const JustifyContent jc = used_content(plain_align(pbox.style->justify_content), 0.0f, 1, reversed, prtl, is_row);
                const float main_free = main_avail - main_size, cross_free = cross_avail - cross_size;
                float main_off = 0.0f;
                if (jc == JustifyContent::Center || jc == JustifyContent::SpaceAround || jc == JustifyContent::SpaceEvenly) main_off = main_free * 0.5f;
                else if (jc == JustifyContent::FlexEnd) main_off = main_free;
                if (reversed != (is_row && prtl)) main_off = main_free - main_off;

                const AlignItems al = used_align(plain_align((ost.align_self != AlignItems::Auto) ? ost.align_self : pbox.style->align_items), 0.0f, pbox.style->flex_wrap == FlexWrap::WrapReverse);
                float cross_off = 0.0f;
                if (al == AlignItems::Center) cross_off = cross_free * 0.5f;
                else if (al == AlignItems::FlexEnd) cross_off = cross_free;
                if (!is_row && prtl) cross_off = cross_free - cross_off;

                if (auto_x) nx = pbox.content_box.x + (is_row ? main_off : cross_off) + ob->mar_l;
                if (auto_y) ny = pbox.content_box.y + (is_row ? cross_off : main_off) + ob->mar_t;
            }

            // CSS Grid 9: in a grid box as if it were the only item
            if (pbox.style->display == Display::Grid || pbox.style->display == Display::InlineGrid) {
                auto shift = [](AlignItems self, AlignItems items, float space) {
                    const AlignItems al = used_align(plain_align(self != AlignItems::Auto ? self : items), 0.0f);
                    return al == AlignItems::Center ? space * 0.5f : al == AlignItems::FlexEnd ? space : 0.0f;
                };
                Rect area = pbox.content_box;
                if (pbox.style->position != Position::Static) { // as in its padding box, for a fixed one too
                    area = pbox.padding_box();
                    if (pbox.grid_tracks) area = grid_area_of(pbox, *base, area);
                }
                if (auto_x) {
                    const AlignItems al = justify_at(plain_align(ost.justify_self != AlignItems::Auto ? ost.justify_self : pbox.style->justify_items), 0.0f, pbox.style->direction == Direction::Rtl);
                    nx = area.x + ob->mar_l + shift(al, al, area.w - ob->border_box.w - ob->mar_l - ob->mar_r);
                }
                if (auto_y) ny = area.y + ob->mar_t + shift(ost.align_self, pbox.style->align_items, area.h - ob->border_box.h - ob->mar_t - ob->mar_b);
            }

            // CSS 2.1 10.3.7 and 10.6.4: automatic margins take the space that is left between both insets
            const bool rtl = (block ? block->style : pbox.style)->direction == Direction::Rtl;
            const auto place = [](const Length& before, const Length& after, AlignItems self, float space, bool centers, bool from_end) {
                if (before.is_auto() && after.is_auto()) return centers || space > 0.0f ? space * 0.5f : from_end ? space : 0.0f;
                if (before.is_auto()) return space;
                const AlignItems al = after.is_auto() ? AlignItems::Auto : used_align(plain_align(self), 0.0f);
                return al == AlignItems::Center ? space * 0.5f : al == AlignItems::FlexEnd ? space : 0.0f;
            };
            const float w = ob->border_box.w, h = ob->border_box.h;
            if (!ost.left.is_auto()) {
                nx = ref_x + in_l + ob->mar_l;
                if (in_x) nx += place(ost.margin.left, ost.margin.right, justify_at(plain_align(ost.justify_self), 0.0f, rtl), ref_w - in_l - in_r - w - ob->mar_l - ob->mar_r, false, rtl);
            } else if (!ost.right.is_auto()) {
                nx = ref_x + ref_w - in_r - w - ob->mar_r;
            }
            if (!ost.top.is_auto()) {
                ny = ref_y + in_t + ob->mar_t;
                if (in_y) ny += place(ost.margin.top, ost.margin.bottom, ost.align_self, ref_h - in_t - in_b - h - ob->mar_t - ob->mar_b, true, false);
            } else if (!ost.bottom.is_auto()) {
                ny = ref_y + ref_h - in_b - h - ob->mar_b;
            }
            if (align_x) nx = ob->mar_l + aligned_at(rtl && plain_align(ost.justify_self) != AlignItems::Auto ? justify_at(plain_align(ost.justify_self), 0.0f, true) : ost.justify_self, ost.anchor->center_x, spot->found, spot->tracks.left, spot->tracks.right, ref_x + in_l, room, w + ob->mar_l + ob->mar_r, spot->anchor.x + spot->anchor.w * 0.5f);
            if (align_y) ny = ob->mar_t + aligned_at(ost.align_self, ost.anchor->center_y, spot->found, spot->tracks.top, spot->tracks.bottom, ref_y + in_t, ref_h - in_t - in_b, h + ob->mar_t + ob->mar_b, spot->anchor.y + spot->anchor.h * 0.5f);
            offset_tree(*ob, nx - ob->border_box.x, ny - ob->border_box.y);
            if (again) break;
            const auto inside = [](float at, float size, float from, float room_there) { return at > from - 0.1f && at + size < from + room_there + 0.1f; };
            if ((auto_x || inside(nx - ob->mar_l, w + ob->mar_l + ob->mar_r, ref_x + in_l, ref_w - in_l - in_r)) &&
                (auto_y || inside(ny - ob->mar_t, h + ob->mar_t + ob->mar_b, ref_y + in_t, ref_h - in_t - in_b))) break;
            }
            if (!ob) continue;
            if (anchors_known) find_anchors(*ob, is_fixed_pass, anchors);

            item.parent_box->children.push_back(std::move(ob));
            if (std::find(touched.begin(), touched.end(), item.parent_box) == touched.end())
                touched.push_back(item.parent_box);
        }
        for (LayoutBox* p : touched) {
            if (p->children.size() > 1) {
                const LayoutBox* lead = p->baseline_child < p->children.size() ? p->children[p->baseline_child].get() : nullptr;
                std::stable_sort(p->children.begin(), p->children.end(),
                                 [](const std::unique_ptr<LayoutBox>& a, const std::unique_ptr<LayoutBox>& b) {
                                     return a->dom_order < b->dom_order;
                                 });
                for (size_t i = 0; lead && i < p->children.size(); ++i) if (p->children[i].get() == lead) p->baseline_child = i;
            }
        }
    }

    std::unique_ptr<LayoutBox> layout_element_fixed_w(const Node* node, float forced_border_w, float containing_h, float x, float y) {
        return layout_element_impl(node, forced_border_w, containing_h, x, y, false, forced_border_w);
    }

    std::unique_ptr<LayoutBox> layout_element(const Node* node, float containing_w, float containing_h, float x, float y, bool shrink_to_fit) {
        return layout_element_impl(node, containing_w, containing_h, x, y, shrink_to_fit, -1.0f);
    }

    // CSS Sizing 3 5.1: as wide as there is room, but not below the widest part that cannot be broken
    __attribute__((noinline)) float fit_content_width(const Node* node, float room) {
        const float w = compute_intrinsic_width(node, room);
        return w < room - 0.5f || style_of(node).display == Display::Table ? w : std::max(w, compute_min_content_width(node, room));
    }

    std::unique_ptr<LayoutBox> layout_pseudo_box(const Node* owner, const ComputedStyle& pst, float containing_w, float containing_h, float x, float y,
                                                 FloatList* bfc_floats = nullptr) {
        if (pst.display == Display::None || !pst.has_content) return nullptr;
        const bool after = style_of(owner).shown_after().get() == &pst;
        const Node* made = stand_in_for(owner, pst, after, false);
        if (bfc_floats) return layout_element_impl(made, containing_w, containing_h, x, y, false, -1.0f, -1.0f, bfc_floats);
        return layout_element(made, containing_w, containing_h, x, y, !is_block_level(pst.display));
    }

    static void renumber(LayoutBox& box, uint32_t by) {
        if (box.dom_order) box.dom_order += by; // a box around loose table parts has none
        for (auto& ch : box.children) renumber(*ch, by);
    }

    size_t waiting() const { return (cur_pending_abs ? cur_pending_abs->size() : 0) + (cur_pending_fixed ? cur_pending_fixed->size() : 0); }

    // Whether the height of the containing block has a part in the layout of a block. What is in the block has that of the block itself.
    static bool needs_room_h(const Node* node, const ComputedStyle& st) {
        return (st.display != Display::Block && st.display != Display::ListItem) || has_pct_height(st) || has_pct_offset(st) || !node->owner_doc || node->owner_doc->quirks;
    }
    bool fits_again(const LayoutBox& old, const Node* node, float w, float h) const {
        const LayoutBox::Origin& was = old.origin;
        if (!old.closed || old.robbed || !old.plain || was.w != w || old.border_box.w != was.box.w || old.border_box.h != was.box.h) return false;
        if (was.h != h && needs_room_h(node, style_of(node))) return false;
        return !old.open_items || (old.style->display == Display::ListItem && was.ordinal == list_ordinal(node) &&
                                   std::none_of(old.children.begin(), old.children.end(), [](const auto& ch) { return ch->open_items; }));
    }

    // The box that a block in the flow of its parent had in the last layout, if it would become the same one. If not, `before` is for
    // close_block(): how many boxes out of flow wait, or kNotAlone. Neither is inlined, as the callers are on the stack once for each level.
    static constexpr size_t kNotAlone = SIZE_MAX;
    __attribute__((noinline)) std::unique_ptr<LayoutBox> kept_block(const Node* node, float w, float h, float x, float y, const FloatList& floats, size_t& before) {
        before = floats.empty() && !first_letter && !cur_clamp && !across && !notes_lines && !line_trim ? waiting() : kNotAlone;
        if (before == kNotAlone || in_taken) return nullptr;
        LayoutBox* from = spare(node);
        if (!from || !fits_again(*from, node, w, h)) {
            if (!last || doc->layout_changed(node)) return nullptr;
            const Node* const around = node->parent;
            if (!around || around->shadow_host || around->shadow_root) return nullptr;
            for (const Node* p = around; p; p = style_of(p).display == Display::Contents ? p->parent : nullptr) if (p->layout_mark == (doc->layout_round | 1u)) return nullptr;
            const auto it = last->box_index->find(node);
            if (it == last->box_index->end()) return nullptr;
            from = const_cast<LayoutBox*>(it->second);
            if (!fits_again(*from, node, w, h)) return nullptr;
        }
        LayoutBox& old = *from;
        auto box = take(old);
        box->origin.h = h;
        move_kept(*box, static_cast<double>(x) - box->origin.x + box->origin.box.x, static_cast<double>(y) - box->origin.y + box->origin.box.y);
        if (const uint32_t order = order_of(node); order != box->dom_order) renumber(*box, order - box->dom_order);
        return box;
    }

    // Notes what a new box was made from, for the next layout
    __attribute__((noinline)) void close_block(LayoutBox* box, const Node* node, float w, float h, float x, float y, const FloatList& floats, size_t before) const {
        if (!box || before == kNotAlone || !floats.empty() || waiting() != before) return;
        box->origin = {x, y, w, h, box->border_box, box->style->display == Display::ListItem ? list_ordinal(node) : 0};
        box->closed = true;
    }

    // Whether the box itself is made by layout_element_impl() alone, and from nothing but its own style and place
    static bool is_plain(const LayoutBox& b) {
        const ComputedStyle& st = *b.style;
        if (st.has_any_transform() || st.makes_3d_space() || st.position == Position::Sticky || st.position == Position::Fixed || st.anchor || st.refers_to_svg() ||
            st.content_visibility != ContentVisibility::Visible) return false;
        if (b.slice || b.next_part || b.spans_columns || b.top_layer || b.in_picture || b.marks || !b.line_spans.empty() || !b.column_rules.empty()) return false;
        if (!b.node || !b.node->is_element() || b.generated) return true;
        if (has_scroll_overflow(st) || b.node->shadow_root) return false;
        for (const std::string_view tag : {"iframe", "video", "audio", "canvas", "object", "embed", "svg", "slot"}) if (b.node->tag == tag) return false;
        return true;
    }

    // Of a scroller at the start of its content
    static void measure_scroll_size(LayoutBox& box) {
        const Rect port = box.padding_box(), all = box.scrolled_extent();
        const bool some = all.w > 0.0f || all.h > 0.0f;
        const float over_x = !some ? 0.0f : box.scrolls_back_x() ? port.x - all.x : all.x + all.w - port.x - port.w;
        const float over_y = !some ? 0.0f : box.scrolls_back_y() ? port.y - all.y : all.y + all.h - port.y - port.h;
        box.scroll_w = port.w + std::max(0.0f, over_x);
        box.scroll_h = port.h + std::max(0.0f, over_y);
    }

    // After its children
    static void sum_up(LayoutBox& b) {
        b.plain = is_plain(b);
        b.open_items = b.style->display == Display::ListItem;
        const bool list = b.node && b.node->is_element() && (b.node->tag == "ol" || b.node->tag == "ul" || b.node->tag == "menu");
        for (const auto& ch : b.children) {
            b.plain &= ch->plain;
            b.open_items |= ch->open_items && !list;
        }
    }

    std::unique_ptr<LayoutBox> layout_element_impl(const Node* node, float containing_w, float containing_h, float x, float y,
                                                   bool shrink_to_fit, float forced_border_w,
                                                   float forced_border_h = -1.0f,
                                                   FloatList* bfc_floats = nullptr) {
        const SubgridTracks* subgrid = pending_subgrid;
        pending_subgrid = nullptr;
        float room_w = std::exchange(oof_room, -1.0f);
        if (room_w < 0.0f) room_w = containing_w;
        if (!node) return nullptr;
        const StyleRef& shared = shared_style(node);
        const ComputedStyle& st = *shared;
        if (st.display == Display::None) return nullptr;
        ++laid_out;
        struct InTaken {
            bool& now;
            const bool outer;
            ~InTaken() { now = outer; }
        } const in{in_taken, in_taken};
        in_taken = in_taken || (!taken.empty() && taken.count(node));

        auto box = std::make_unique<LayoutBox>();
        box->node = node;
        box->style = shared;
        box->dom_order = order_of(node);
        box->text_trim = static_cast<uint8_t>(std::exchange(line_trim, 0) | st.text_box_trim);
        resolve_edges(*box, containing_w);

        float border_w = 0.0f;
        const float horiz_pb = box->pad_l + box->pad_r + st.border_left + st.border_right;
        const float vert_pb = box->pad_t + box->pad_b + st.border_top + st.border_bottom;
        const bool has_forced_w = (forced_border_w >= 0.0f);
        const auto room_of = [&](const Length& l) { return l.unit == Length::Unit::Stretch ? room_w : containing_w; };

        const bool is_replaced = node->is_element() && (is_img(node) || node->tag == "video" || node->tag == "canvas" || node->tag == "iframe" || node->tag == "svg");
        const bool by_height = !is_replaced && has_ratio_width(node, st);
        // CSS Writing Modes 4, 7.3: vertical lines lie along the width, which is as large as all of them; that of the page itself fills the window
        const bool by_lines = st.writing_mode != WritingMode::HorizontalTb && (st.display == Display::Block || st.display == Display::ListItem) && st.width.is_auto() &&
                              !has_forced_w && !by_height && !is_replaced && !is_control(node) && !node->is_root_or_body();
        if (has_forced_w) {
            border_w = forced_width_clamp(node, forced_border_w, st, containing_w, room_w);
        } else if (st.width.is_intrinsic()) {
            float avail_w = std::max(0.0f, room_w - box->mar_l - box->mar_r);
            const Length::Unit by = st.width.unit;
            border_w = by == Length::Unit::MaxContent || is_replaced ? compute_intrinsic_width(node, avail_w, 0, true)
                     : by == Length::Unit::MinContent ? compute_min_content_width(node, avail_w) : fit_content_width(node, avail_w);
        } else if (!st.width.is_auto()) {
            float w = width_of(st, st.width, room_of(st.width));
            border_w = (st.box_sizing == BoxSizing::BorderBox) ? w : (w + horiz_pb);
        } else if (const bool pinned = forced_border_h >= 0.0f && (st.position == Position::Absolute || st.position == Position::Fixed);
                   by_height && (pinned || has_definite_h(st.height, containing_h))) {
            const float h = pinned ? forced_border_h - vert_pb
                                   : within_min_max_h(*box, std::max(0.0f, height_of(*box, st.height, containing_h) - (st.box_sizing == BoxSizing::BorderBox ? vert_pb : 0.0f)), containing_h);
            border_w = ratio_width(st, h, horiz_pb, vert_pb);
            if (has_auto_min_w(st)) border_w = std::max(border_w, ratio_floor(node, room_w - box->mar_l - box->mar_r));
        } else if (is_replaced) {
            // CSS 2.1 §10.3.4 / CSS Images L3 §5.3: replaced elements with `width: auto`
            // use intrinsic width (or height * aspect ratio), while an SVG with only a viewBox
            // (intrinsic aspect ratio only) fits its containing block.
            float iw = 0.0f, ih = 0.0f;
            bool ratio_only = false;
            const bool ratio = natural_size(node, iw, ih, ratio_only);
            if (ratio_only && !has_definite_h(st.height, containing_h)) {
                const float room = std::max(0.0f, room_w - box->mar_l - box->mar_r - horiz_pb);
                ih *= room / std::max(iw, 1e-6f);
                iw = room;
            }
            if (ratio && iw > 0.0f && ih > 0.0f) iw = picture_width(node, st, iw, ih, containing_w, containing_h, horiz_pb, vert_pb);
            border_w = (iw > 0.0f || node->shows_image) ? (iw + horiz_pb)
                                   : (shrink_to_fit ? 0.0f : std::max(0.0f, containing_w - box->mar_l - box->mar_r));
        } else if (shrink_to_fit || by_lines || fits_content(node) || st.display == Display::Table) {
            border_w = fit_content_width(node, std::max(0.0f, room_w - box->mar_l - box->mar_r));
        } else {
            border_w = std::max(0.0f, containing_w - box->mar_l - box->mar_r);
        }
        if (by_height && !has_forced_w) border_w = within_ratio_limits(node, st, border_w, containing_h, containing_w, horiz_pb, vert_pb);

        if (!has_forced_w) {
            if (!st.max_width.is_auto()) {
                float mw = st.max_width.is_intrinsic() ? width_by_content(node, st.max_width, room_w - box->mar_l - box->mar_r) : (width_of(st, st.max_width, room_of(st.max_width)) +
                       (st.box_sizing == BoxSizing::ContentBox ? horiz_pb : 0.0f));
                border_w = std::min(border_w, mw);
            }
            if (!st.min_width.is_auto()) {
                float mw = st.min_width.is_intrinsic() ? width_by_content(node, st.min_width, room_w - box->mar_l - box->mar_r) : (width_of(st, st.min_width, room_of(st.min_width)) +
                       (st.box_sizing == BoxSizing::ContentBox ? horiz_pb : 0.0f));
                border_w = std::max(border_w, mw);
            }
            if (st.display == Display::Table && !(st.table_layout_fixed && !st.width.is_auto()))
                border_w = std::max(border_w, table_min_width(node, st, std::max(0.0f, border_w - horiz_pb)) + horiz_pb);
        }
        border_w = std::max(border_w, horiz_pb);

        float bx = x + box->mar_l;
        if (!has_forced_w && !shrink_to_fit && st.margin.left.is_auto() && st.margin.right.is_auto() && border_w < containing_w) {
            bx = x + (containing_w - border_w) * 0.5f;
        } else if (!has_forced_w && !shrink_to_fit && st.margin.left.is_auto() && border_w + box->mar_r < containing_w) {
            bx = x + (containing_w - border_w - box->mar_r);
        } else if (const Node* p = node->parent; p && p->is_element() && !has_forced_w && !shrink_to_fit && (!st.margin.right.is_auto() || border_w + box->mar_l > containing_w)) {
            bx += align_shift(style_of(p), containing_w - border_w - box->mar_l - box->mar_r);
        }
        float by = y + box->mar_t;

        float content_w = std::max(0.0f, border_w - horiz_pb);
        float content_x = bx + st.border_left + box->pad_l;
        float content_y = by + st.border_top + box->pad_t;

        box->border_box = {bx, by, border_w, 0.0f};
        box->content_box = {content_x, content_y, content_w, 0.0f};

        float child_ch = -1.0f;
        if (forced_border_h >= 0.0f) {
            child_ch = std::max(0.0f, forced_border_h - vert_pb);
        } else if (has_definite_h(st.height, containing_h)) {
            float dh = height_of(*box, st.height, std::max(0.0f, containing_h));
            child_ch = (st.box_sizing == BoxSizing::BorderBox) ? std::max(0.0f, dh - vert_pb) : dh;
            child_ch = within_min_max_h(*box, child_ch, containing_h);
        }
        // CSS Sizing 4, 5.1: the height by the ratio is definite, but the box still grows with its content
        const bool grid = st.display == Display::Grid || st.display == Display::InlineGrid, flex = st.display == Display::Flex || st.display == Display::InlineFlex;
        const bool by_ratio = child_ch < 0.0f && !is_replaced && (st.display == Display::Block || st.display == Display::ListItem || st.display == Display::InlineBlock ||
                                                                 grid || (flex && !grows_over_ratio(st)));
        if (by_ratio) child_ch = ratio_height(*box, st);
        if (by_ratio && child_ch >= 0.0f) child_ch = within_min_max_h(*box, child_ch, containing_h);
        const bool ratio_h = by_ratio && child_ch >= 0.0f;
        if (high_by_content == node && !flex) {
            high_by_content = nullptr;
            if (!grid && !is_replaced) child_ch = -1.0f;
        }
        // Quirks 3.5-3.7: percentages look past boxes of automatic height up to the window, which html and body fill
        const bool quirky_h = child_ch < 0.0f && st.height.is_auto() && containing_h >= 0.0f && node->owner_doc && node->owner_doc->quirks &&
                              !is_out_of_flow(st) && (st.display == Display::Block || st.display == Display::ListItem || st.display == Display::InlineBlock);
        const bool fills = quirky_h && st.float_mode == FloatMode::None && node->is_root_or_body();
        if (quirky_h) child_ch = fills ? std::max(0.0f, containing_h - box->mar_t - box->mar_b - vert_pb) : containing_h;

        // CSS 2.1 §10.1: any positioned element establishes the absolute containing block for
        // all positioned descendants (including grandchildren nested inside static children).
        // Defer their layout until THIS containing block's final dimensions are known.
        // Transforms and filters do so for fixed ones, too (CSS Transforms 2, 3; Filter Effects 1, 5)
        const bool is_fixed_cb = contains_fixed(node, st);
        const bool is_abs_cb = is_fixed_cb || st.position != Position::Static;
        std::vector<PendingOof> local_pending_abs;
        std::vector<PendingOof>* saved_pending_abs = cur_pending_abs;
        if (is_abs_cb) cur_pending_abs = &local_pending_abs;
        std::vector<PendingOof>* saved_pending_fixed = cur_pending_fixed;
        if (is_fixed_cb) cur_pending_fixed = &local_pending_abs;
        const std::array<size_t, 2> first_waiting = waiting_boxes();

        std::vector<DeferredOof> deferred_out_of_flow;
        bool pseudos_placed = false; // those out of flow
        const bool slider = node->is_element() && node->tag == "input" && ascii_ieq(node->attr("type"), "range");
        const bool has_flow = is_checkbox(node) || slider || is_file_field(node); // other fields show their text only
        float lines_h = 0.0f; // of the text in a <textarea>, which is as high as its rows
        if (node->is_element() && node->tag == "svg") {
            float iw = 0, ih = 0;
            bool ratio_only = false;
            const bool ratio = natural_size(node, iw, ih, ratio_only);
            bool def_h = has_definite_h(st.height, containing_h);
            const float rw = content_w;
            float rh = def_h ? height_of(*box, st.height, std::max(0.0f, containing_h)) : (ratio ? rw * (ih / iw) : ih);
            if (def_h && st.box_sizing == BoxSizing::BorderBox) rh = std::max(0.0f, rh - vert_pb);
            box->content_box.w = rw;
            box->border_box.w = rw + horiz_pb;
            box->content_box.h = rh;
            // Inline <svg> rasterization is deferred until finalize_box() (or on-demand at paint/tile-raster
            // for below-the-fold SVGs) so intermediate flex/grid measurement passes never waste CPU rasterizing.
        } else if (node->is_element() && (is_img(node) || node->tag == "video" || node->tag == "canvas" || node->tag == "iframe")) {
            [&]() NOINLINE_LAMBDA {
            if (auto img = find_img_for(node)) box->image = std::move(img);
            float w = 0.0f, h = 0.0f;
            bool ratio_only = false;
            const bool ratio = natural_size(node, w, h, ratio_only);
            if (has_definite_h(st.height, containing_h)) {
                h = std::max(0.0f, height_of(*box, st.height, std::max(0.0f, containing_h)) - (st.box_sizing == BoxSizing::BorderBox ? vert_pb : 0.0f));
            } else if (ratio && w > 0.0f) {
                h = st.aspect_ratio > 0.0f && st.ratio_of_border_box() ? ratio_height(*box, st) : content_w * h / w;
            }
            box->content_box.h = h;
            }();
        } else if (node->is_element() && !has_flow && (node->tag == "input" || node->tag == "textarea" || node->tag == "select")) {
            [&]() NOINLINE_LAMBDA {
            if (node->tag == "select") {
                int rows = node->list_rows();
                const bool menu = rows == 0 && !st.appearance_none;
                const float lh = menu || rows > 0 ? normal_line_height(metrics_of(st)) : line_height_of(st);
                const float row_h = rows > 0 ? lh + 1.0f : lh;
                const float inset = rows > 0 ? 2.0f : menu ? 4.0f : 0.0f;
                std::vector<std::string> labels;
                if (rows > 0) labels = node->option_labels();
                else labels.push_back(node->selected_option_label());
                if (rows > 0 && st.field_by_content) rows = std::max(1, static_cast<int>(labels.size()));
                if (rows > 0 && labels.size() > static_cast<size_t>(rows)) labels.resize(static_cast<size_t>(rows));
                float label_y = content_y + (menu ? 1.0f : 0.0f);
                for (std::string& label : labels) {
                    InlineRun r;
                    r.node = node;
                    r.text = apply_text_transform(std::move(label), st.text_transform);
                    const float room = select_room(node, st);
                    r.rect = {content_x + (st.direction == Direction::Rtl ? room - inset : inset), label_y, std::max(0.0f, content_w - room), lh};
                    label_y += row_h;
                    if (r.text.empty()) continue;
                    r.color = st.color;
                    r.ink = st.text_ink;
                    r.font_size = st.font_size;
                    r.font_weight = st.font_weight;
                    r.font_italic = st.font_italic;
                    r.letter_spacing = st.letter_spacing;
                    r.word_spacing = st.word_spacing;
                    r.font_family = st.font_family;
                    r.font_families = st.font_families;
                    r.visible = st.visible;
                    set_line(r, st.direction);
                    box->inline_runs.push_back(std::move(r));
                }
                box->content_box.h = rows > 0 ? row_h * static_cast<float>(rows) : lh + (menu ? 2.0f : 0.0f);
            } else {
                if (is_input_button(node)) return layout_button_text(*box, node, content_x, content_y, content_w);
                if (is_color_field(node)) {
                    box->content_box.h = line_height_of(st);
                    return;
                }
                const bool area = node->tag == "textarea";
                const FieldText field(*node, st, fonts, content_w);
                const ComputedStyle& shown = field.style();
                Color text_col = shown.color;
                if (field.placeholder && &shown == &st) text_col = kPlaceholderColor;
                else if (field.placeholder) text_col.a = static_cast<uint8_t>(std::lround(static_cast<float>(text_col.a) * (shown.visible ? shown.opacity : 0.0f)));
                // An <input> has no scroll container around its text, which is only as far to the left as it must be
                const float left = area ? 0.0f : std::clamp(node->scroll_left, 0.0f, std::max(0.0f, field.end() + 2.0f - content_w));
                for (const FieldText::Part& line : field.parts()) {
                    const float at = static_cast<float>(line.line) * field.line_h;
                    InlineRun r;
                    r.node = node;
                    r.text = field.shown.substr(line.from, line.to - line.from);
                    r.rect = {content_x + line.x - left, content_y + field.top + at, line.w, field.line_h};
                    r.color = text_col;
                    r.font_size = shown.font_size;
                    r.font_weight = shown.font_weight;
                    r.font_italic = shown.font_italic;
                    r.flow = field.flow(line.from);
                    r.letter_spacing = shown.letter_spacing;
                    r.word_spacing = shown.word_spacing;
                    r.font_family = shown.font_family;
                    r.font_families = shown.font_families;
                    r.visible = st.visible;
                    box->inline_runs.push_back(std::move(r));
                }
                if (node->focused && !node->has_attr("disabled")) {
                    box->marks = std::make_unique<LayoutBox::FieldMarks>();
                    box->marks->selected = field.marks(std::min(node->selection_anchor, node->caret), std::max(node->selection_anchor, node->caret));
                    if (node->selection_anchor == node->caret) box->marks->caret = field.caret(node->caret);
                    move_marks(*box, content_x - left, content_y);
                }
                // HTML 4.10.11: as high as its rows, whatever it contains
                float rows = area ? 2.0f : 1.0f;
                if (area && (!parse_float(node->attr("rows"), rows) || rows < 1.0f)) rows = 2.0f;
                box->content_box.h = area && st.field_by_content ? field.line_h * static_cast<float>(field.lines.size()) : line_height_of(st) * std::floor(rows);
                if (area) lines_h = field.line_h * static_cast<float>(field.lines.size());
            }
            }();
        } else if (is_gauge(node)) {
            // its content is only for browsers that do not know it
        } else if (stack_low()) {
            truncated = true; // the box stays, without its content
        } else if (skips_contents(node, st) && !lays_out_far(node, st)) {
            pseudos_placed = true; // not placed at all
        } else if (st.display == Display::Flex || st.display == Display::InlineFlex) {
            layout_flex(*box, content_x, content_y, content_w, child_ch, deferred_out_of_flow, containing_h);
        } else if (st.display == Display::Grid || st.display == Display::InlineGrid) {
            const bool known_h = ratio_h || forced_border_h >= 0.0f || has_definite_h(st.height, containing_h);
            const auto limit = [&](const Length& l, float none) {
                return !has_definite_h(l, containing_h) ? none : std::max(0.0f, height_of(*box, l, std::max(0.0f, containing_h)) - (st.box_sizing == BoxSizing::BorderBox ? vert_pb : 0.0f));
            };
            layout_grid(*box, content_x, content_y, content_w, known_h ? child_ch : -1.0f, limit(st.min_height, 0.0f), limit(st.max_height, std::numeric_limits<float>::infinity()), deferred_out_of_flow, subgrid);
        } else if (st.display == Display::Table) {
            layout_table_of(*box, node, content_x, content_y, content_w, child_ch, containing_h);
        } else if (const int columns = st.display == Display::Block || st.display == Display::InlineBlock || st.display == Display::ListItem || st.display == Display::TableCell
                                           ? column_count_of(st, content_w) : 1; columns > 1) {
            const bool known_h = ratio_h || forced_border_h >= 0.0f || has_definite_h(st.height, containing_h);
            const float limit = known_h ? child_ch : has_definite_h(st.max_height, containing_h)
                ? std::max(0.0f, height_of(*box, st.max_height, std::max(0.0f, containing_h)) - (st.box_sizing == BoxSizing::BorderBox ? vert_pb : 0.0f)) : -1.0f;
            layout_columns(*box, node, columns, child_ch, limit, deferred_out_of_flow);
            pseudos_placed = true;
        } else if (st.writing_mode != WritingMode::HorizontalTb) {
            [&]() NOINLINE_LAMBDA {
            // CSS Writing Modes L3: vertical-rl / vertical-lr block & inline vertical flow
            const bool is_rl = (st.writing_mode == WritingMode::VerticalRl);
            std::vector<const Node*> raw_children;
            collect_flow_children(node, raw_children);
            float cursor_x = is_rl ? (content_x + content_w) : content_x;
            float max_used_h = 0.0f;
            float total_used_w = 0.0f;
            const float col_limit_h = (child_ch > 0.0f && !quirky_h && !ratio_h) ? child_ch : 1e6f;

            auto emit_vertical_text = [&](const Node* tnode, std::string_view txt, const ComputedStyle& tst) {
                std::string clean = trim(collapse_whitespace(txt));
                if (clean.empty()) return;
                clean = apply_text_transform(std::move(clean), tst.text_transform);
                const float col_w_step = std::max(8.0f, line_height_of(tst));
                const float char_h_step = std::max(8.0f, tst.font_size * 1.15f);
                float cy = content_y;
                float cx = is_rl ? (cursor_x - col_w_step) : cursor_x;
                bool started = false;
                utf8::decode_shown(clean.data(), clean.size(), [&](uint32_t cp) {
                    if (started && cy + char_h_step > content_y + col_limit_h + 0.5f) {
                        cy = content_y;
                        cursor_x += is_rl ? -col_w_step : col_w_step;
                        cx = is_rl ? (cursor_x - col_w_step) : cursor_x;
                        total_used_w += col_w_step;
                    }
                    if (!started) { started = true; total_used_w += col_w_step; }
                    std::string ch_utf8;
                    append_utf8(ch_utf8, cp);
                    InlineRun r;
                    r.node = tnode;
                    r.text = std::move(ch_utf8);
                    r.rect = {cx, cy, col_w_step, char_h_step};
                    r.color = tst.color;
                    r.ink = tst.text_ink;
                    r.font_size = tst.font_size;
                    r.font_weight = tst.font_weight;
                    r.font_italic = tst.font_italic;
                    r.font_family = tst.font_family;
                    r.font_families = tst.font_families;
                    r.lines = lines_of(tnode, nullptr);
                    r.visible = tst.visible;
                    box->inline_runs.push_back(std::move(r));
                    cy += char_h_step;
                    max_used_h = std::max(max_used_h, cy - content_y);
                });
                if (started) cursor_x += is_rl ? -col_w_step : col_w_step;
            };

            std::function<void(const Node*)> walk_vert_inline = [&](const Node* in) {
                if (in->is_text()) {
                    emit_vertical_text(in->parent ? in->parent : node, in->text, text_style(in));
                } else if (in->is_element()) {
                    const auto& ist = style_of(in);
                    if (ist.display == Display::None) return;
                    for (const auto& gc : in->children) walk_vert_inline(gc.get());
                }
            };

            for (const Node* ch : raw_children) {
                if (ch->is_element()) {
                    const auto& cst = style_of(ch);
                    if (cst.display == Display::None) continue;
                    if (is_out_of_flow(cst)) { deferred_out_of_flow.push_back({ch, 0.0f, 0.0f}); continue; }
                    if (is_block_level(cst.display)) {
                        auto cbox = layout_element(ch, content_w, child_ch, 0.0f, 0.0f, cst.width.is_auto());
                        if (cbox) {
                            float cw = cbox->border_box.w + cbox->mar_l + cbox->mar_r;
                            float bx_pos = is_rl ? (cursor_x - cw + cbox->mar_l) : (cursor_x + cbox->mar_l);
                            float by_pos = content_y + cbox->mar_t;
                            place_at(*cbox, bx_pos, by_pos);
                            cursor_x += is_rl ? -cw : cw;
                            total_used_w += cw;
                            max_used_h = std::max(max_used_h, cbox->border_box.h + cbox->mar_t + cbox->mar_b);
                            box->children.push_back(std::move(cbox));
                        }
                        continue;
                    }
                }
                walk_vert_inline(ch);
            }
            box->content_box.h = max_used_h;
            if (by_lines || (shrink_to_fit && st.width.is_auto() && !by_height && !has_forced_w && total_used_w > 0.0f)) {
                float w = total_used_w;
                const auto limit = [&](const Length& l) { return width_of(st, l, room_of(l)) - (st.box_sizing == BoxSizing::BorderBox ? horiz_pb : 0.0f); };
                if (!st.max_width.is_auto() && !st.max_width.is_intrinsic()) w = std::min(w, limit(st.max_width));
                if (!st.min_width.is_auto() && !st.min_width.is_intrinsic()) w = std::max(w, limit(st.min_width));
                w = std::max(0.0f, w);
                box->content_box.w = w;
                box->border_box.w = w + horiz_pb;
                if (is_rl) {
                    float shift_x = content_x + w - total_used_w - cursor_x;
                    if (shift_x != 0.0f) {
                        for (auto& r : box->inline_runs) r.rect.x += shift_x;
                        for (auto& ch : box->children) offset_tree(*ch, shift_x, 0.0f);
                    }
                }
            }
            if (const float dx = aligns_content(st) ? content_shift(st.align_content, box->content_box.w - total_used_w) * (is_rl ? -1.0f : 1.0f) : 0.0f; dx != 0.0f) {
                for (auto& r : box->inline_runs) r.rect.x += dx;
                for (auto& ch : box->children) offset_tree(*ch, dx, 0.0f);
                for (auto& oof : deferred_out_of_flow) oof.static_dx += dx;
                move_static(*box, first_waiting, dx, 0.0f);
            }
            }();
        } else {
            // CSS 2.1 9.4.1, 9.5: blocks without a context of their own share the floats
            const bool bfc = !bfc_floats || is_bfc_root(node, st);
            std::vector<const Node*> raw_children;
            collect_flow_children(node, raw_children);
            BlockFlow flow(*this, *box, bfc ? nullptr : bfc_floats, child_ch);
            LineClamp clamp{st.used_line_clamp()};
            const bool clamps = clamp.left > 0 && std::any_of(raw_children.begin(), raw_children.end(), [&](const Node* ch) { return flow.is_block(ch); });
            LineClamp* const outer_clamp = std::exchange(cur_clamp, clamps ? &clamp : bfc ? nullptr : cur_clamp);
            const Rect* const outer_across = std::exchange(across, bfc ? nullptr : across);
            const Node* legend = node->tag == "fieldset" ? layout_legend(*box, raw_children, flow.cur_y) : nullptr;
            if (box->text_trim) flow.begin_trim(raw_children);
            flow.begin();
            for (size_t ci = 0; ci < raw_children.size(); ++ci) {
                const Node* ch = raw_children[ci];
                if (ch == legend || (ch->is_element() && style_of(ch).display == Display::None)) continue;
                if (flow.is_loose_table_part(ch)) flow.add_table_parts(raw_children, ci);
                else if (flow.divides(ch)) flow.divide(ch, deferred_out_of_flow);
                else if (!flow.is_block(ch)) flow.add(ch, deferred_out_of_flow);
                else if (flow.is_across(ch)) flow.add_across(ch);
                else {
                    const BlockPlace at = flow.place_of(ch);
                    const float top = at.top - at.own;
                    size_t before;
                    auto cbox = kept_block(ch, at.w, child_ch, at.x, top, flow.floats, before);
                    if (!cbox) {
                        cbox = layout_element_impl(ch, at.w, child_ch, at.x, top, false, -1.0f, -1.0f, &flow.floats);
                        close_block(cbox.get(), ch, at.w, child_ch, at.x, top, flow.floats, before);
                    }
                    if (cbox) flow.add_block(std::move(cbox), at);
                }
            }
            flow.end(!bfc && box->pad_b == 0.0f && st.border_bottom == 0.0f && forced_border_h < 0.0f && !has_definite_h(st.height, containing_h));
            cur_clamp = outer_clamp;
            across = outer_across;
            if (clamp.in) box->content_box.h = std::min(box->content_box.h, clamp.in->content_box.y + clamp.bottom - box->content_box.y);
            pseudos_placed = true;
        }

        if (slider) {
            box->content_box.h = 16.0f;
            if (st.shown_before() || st.shown_after()) move_to_ends(*box);
        }
        else if (is_checkbox(node) && !st.appearance_none) box->content_box.h = kCheckSize * st.zoom;
        else if (is_file_field(node)) fit_file_name(*box);

        if (const float h = contained_h(node, st); h >= 0.0f) box->content_box.h = h;
        const float natural_h = box->content_box.h;
        finish_height(*box, containing_h, forced_border_h, fills ? child_ch : 0.0f);
        if (lines_h > 0.0f) box->flow_h = lines_h;
        const float placed_h = box->content_box.h;
        if (placed_h != natural_h && (st.writing_mode == WritingMode::HorizontalTb || is_control(node)) && !is_flex_or_grid(st.display) && !is_table_part(st.display) && st.display != Display::Table && !replaced(node) &&
            (is_control(node) ? !is_checkbox(node) && !is_file_field(node) : aligns_content(st))) place_content(*box, natural_h, deferred_out_of_flow, first_waiting);

        // Enqueue direct out-of-flow children and ::before/::after pseudo-elements into their
        // true containing block's pending list (this box if positioned, else nearest positioned ancestor).
        for (const DeferredOof& oof : deferred_out_of_flow) {
            const auto& ost = style_of(oof.node);
            PendingOof entry{box.get(), oof.node, oof.static_dx, oof.static_dy, oof.right};
            if (ost.position == Position::Fixed) {
                if (cur_pending_fixed) cur_pending_fixed->push_back(entry);
            } else {
                if (cur_pending_abs) cur_pending_abs->push_back(entry);
            }
        }
        auto enqueue_oof_pseudo = [&](const std::shared_ptr<ComputedStyle>& pst, bool after) NOINLINE_LAMBDA {
            if (!pst || !is_out_of_flow(*pst) || !pst->has_content || (node->is_element() && !has_generated(node))) return;
            PendingOof entry{box.get(), stand_in_for(node, *pst, after, false), 0.0f, 0.0f};
            if (pst->position == Position::Fixed) {
                if (cur_pending_fixed) cur_pending_fixed->push_back(entry);
            } else {
                if (cur_pending_abs) cur_pending_abs->push_back(entry);
            }
        };
        if (!pseudos_placed && st.display != Display::Table) {
            enqueue_oof_pseudo(st.shown_before(), false);
            enqueue_oof_pseudo(st.shown_after(), true);
        }

        cur_pending_abs = saved_pending_abs;
        cur_pending_fixed = saved_pending_fixed;
        // Resolve all `position: absolute` descendants whose containing block is THIS box now that
        // our final padding box (after height/min-height/max-height) is complete (CSS 2.1 §10.1).
        if (is_abs_cb && !local_pending_abs.empty()) {
            box->has_abs_children = true;
            const Rect abs_cb{
                box->border_box.x + st.border_left,
                box->border_box.y + st.border_top,
                std::max(0.0f, box->border_box.w - st.border_left - st.border_right),
                std::max(0.0f, box->border_box.h - st.border_top - st.border_bottom)
            };
            resolve_pending_oof(local_pending_abs, abs_cb, false, box.get());
        }

        // CSS Overflow L3: compute overflow content extents (scroll_w/scroll_h) and apply
        // sub-container scroll offset (-node->scroll_left, -node->scroll_top) to children & inline runs
        if (has_scroll_overflow(st) && node->is_element() && !node->is_root_or_body()) {
            [&]() NOINLINE_LAMBDA {
            measure_scroll_size(*box);
            const Rect range = box->scroll_range();
            const float sx = std::clamp(node->scroll_left, range.x, range.x + range.w);
            const float sy = std::clamp(node->scroll_top, range.y, range.y + range.h);
            box->scroll_left = sx;
            box->scroll_top = sy;
            if (sx != 0.0f || sy != 0.0f) {
                for (auto& run : box->inline_runs) {
                    run.rect.x -= sx;
                    run.rect.y -= sy;
                }
                move_marks(*box, -sx, -sy);
                for (auto& ch : box->children) {
                    if (ch->style->position != Position::Fixed)
                        offset_tree(*ch, -sx, -sy);
                }
            }
            }();
        }

        if (st.position == Position::Relative) {
            offset_relative(*box, st, containing_w, containing_h);
        }

        return box;
    }

    // SVG 2, 12.3: the HTML in an <svg> has a box in that of the <svg>, with the matrix to it as its transform
    void place_foreign(LayoutBox& box) {
        if (box.node && box.node->is_element() && box.node->tag == "svg" && box.children.empty()) {
            const Rect& in = box.content_box;
            const ComputedStyle& st = box.style;
            for (const SvgForeign& f : svg_foreign_objects({box.node, in.w, in.h, true, true, false, svg_colors(st), st.custom_props}, &fonts)) {
                std::vector<PendingOof> pending;
                auto* const abs = std::exchange(cur_pending_abs, &pending);
                auto* const fixed = std::exchange(cur_pending_fixed, &pending);
                auto b = layout_element_impl(f.node, f.at.w, f.at.h, 0.0f, 0.0f, false, f.at.w, f.at.h);
                cur_pending_abs = abs;
                cur_pending_fixed = fixed;
                if (!b) continue;
                resolve_pending_oof(pending, b->padding_box(), false);
                offset_tree(*b, in.x + f.at.x - b->border_box.x, in.y + f.at.y - b->border_box.y);
                ComputedStyle& own = b->style.edit();
                own.clear_transform();
                own.opacity = 1.0f; // the <svg> draws these effects
                own.filters.reset();
                own.mask = {};
                own.clip_path = ClipPath{};
                TransformOp op;
                op.kind = TransformOp::Kind::Matrix;
                std::copy(std::begin(f.to), std::end(f.to), op.v);
                own.transforms.push_back(std::move(op));
                own.transform_origin_x = Length::px(-f.at.x);
                own.transform_origin_y = Length::px(-f.at.y);
                b->in_picture = f.cut;
                box.children.push_back(std::move(b));
            }
        }
        for (auto& ch : box.children) place_foreign(*ch);
    }

    // CSS Transforms L1: apply pure translations in layout after all parent positioning is finalized;
    // non-translation 2D affine transforms (rotate/scale/skew/matrix) are emitted via PushTransform in paint.
    void apply_transforms(LayoutBox& box) const {
        const auto& st = *box.style;
        if (st.has_any_transform()) {
            const Rect& r = box.border_box;
            const Mat4 m = st.transform_matrix(r.x, r.y, r.w, r.h);
            if (ComputedStyle::is_pure_translation(m)) {
                const float dx = static_cast<float>(m.m[0][3]), dy = static_cast<float>(m.m[1][3]);
                offset_tree(box, dx, dy);
                box.moved_x = dx;
                box.moved_y = dy;
            }
        }
        for (auto& ch : box.children) apply_transforms(*ch);
    }

    // Moves position: sticky boxes in `scroller`, or notes how they follow the page. `block` contains the box; `pinned`: an ancestor sticks
    void place_sticky(LayoutBox& box, const LayoutBox* block, const LayoutBox* scroller, bool pinned) const {
        const ComputedStyle& st = box.style;
        if (st.position == Position::Fixed) {
            scroller = nullptr;
            pinned = true;
        }
        if (st.position == Position::Sticky && block && (scroller || !pinned)) {
            const Rect view = scroller ? scroller->content_box : Rect{0.0f, 0.0f, vw, vh};
            Rect area = block->content_box;
            if (block == scroller) {
                area = {view.x - scroller->scroll_left + scroller->scroll_range().x, view.y - scroller->scroll_top + scroller->scroll_range().y, scroller->scroll_w - scroller->pad_l - scroller->pad_r,
                        scroller->scroll_h - scroller->pad_t - scroller->pad_b};
            }
            auto axis = [&](const Length& near, const Length& far, float pos, float size, float from, float to, float extent) {
                StickyRange r;
                r.orig = pos;
                if (!near.is_auto()) r.near = len(near, extent, st.font_size);
                if (!far.is_auto()) r.far = extent - len(far, extent, st.font_size) - size;
                r.min = std::min(pos, from);
                r.max = std::max(pos, to - size);
                return r;
            };
            const Rect& b = box.border_box;
            const StickyRange y = axis(st.top, st.bottom, b.y, b.h, area.y + box.mar_t, area.y + area.h - box.mar_b, view.h);
            if (scroller) {
                const StickyRange x = axis(st.left, st.right, b.x, b.w, area.x + box.mar_l, area.x + area.w - box.mar_r, view.w);
                const float dx = x.at(view.x) - b.x, dy = y.at(view.y) - b.y;
                if (dx != 0.0f || dy != 0.0f) offset_tree(box, dx, dy);
            } else if (y.sticks() && y.max - y.min > 0.01f) { // one that fills its block leaves it to the boxes in it
                box.sticky = y;
                box.is_sticky = pinned = true;
            }
        }
        // No containing blocks; an inline box may hold blocks
        const bool part = st.display == Display::TableRow || st.display == Display::TableRowGroup || st.display == Display::Inline;
        const bool scrolls = has_scroll_overflow(st) && box.node && !box.node->is_root_or_body();
        for (auto& ch : box.children) place_sticky(*ch, part && block ? block : &box, scrolls ? &box : scroller, pinned);
    }

    float forced_width_clamp(const Node* node, float w, const ComputedStyle& st, float ref, float room) {
        const auto room_of = [&](const Length& l) { return l.unit == Length::Unit::Stretch ? room : ref; };
        float hpb = (st.box_sizing == BoxSizing::ContentBox)
            ? (std::max(0.0f, len(st.padding.left, ref, st.font_size)) +
               std::max(0.0f, len(st.padding.right, ref, st.font_size)) +
               st.border_left + st.border_right)
            : 0.0f;
        if (!st.max_width.is_auto() && !st.max_width.is_intrinsic())
            w = std::min(w, width_of(st, st.max_width, room_of(st.max_width)) + hpb);
        else if (st.max_width.is_intrinsic()) w = std::min(w, width_by_content(node, st.max_width, ref));
        if (!st.min_width.is_auto() && !st.min_width.is_intrinsic())
            w = std::max(w, width_of(st, st.min_width, room_of(st.min_width)) + hpb);
        else if (st.min_width.is_intrinsic()) w = std::max(w, width_by_content(node, st.min_width, ref));
        return w;
    }
};

bool clipped_away(const LayoutBox& b, float px, float py) {
    const ClipPath::Kind kind = b.style->clip_path->kind;
    if (kind == ClipPath::Kind::None) return false;
    if (kind != ClipPath::Kind::Url) return !b.clip_outline().contains(px, py);
    if (!b.clip_mask) return false;
    const Image* const im = b.clip_mask->image.get();
    const Rect& at = b.clip_mask->at;
    const float x = px - b.border_box.x - at.x, y = py - b.border_box.y - at.y;
    if (!im || x < 0.0f || y < 0.0f || x >= at.w || y >= at.h) return true;
    const size_t col = static_cast<size_t>(x / at.w * static_cast<float>(im->width)), row = static_cast<size_t>(y / at.h * static_cast<float>(im->height));
    return im->rgba[(row * static_cast<size_t>(im->width) + col) * 4u + 3u] < 128;
}

} // namespace

namespace {

bool hit_is_flex_or_grid(const LayoutBox& box) {
    Display d = box.style->display;
    return d == Display::Flex || d == Display::InlineFlex ||
           d == Display::Grid || d == Display::InlineGrid;
}

// Mirrors src/gfx/paint.cc establishes_stacking_context() so hit-testing matches CSS 2.1 Appendix E paint order.
bool hit_establishes_stacking_context(const LayoutBox& box, bool is_root, bool parent_flex_or_grid) {
    if (is_root) return true;
    const auto& st = *box.style;
    if (st.position == Position::Fixed || st.position == Position::Sticky) return true;
    if (!st.z_index_auto && (st.position != Position::Static || parent_flex_or_grid)) return true;
    if (st.opacity < 1.0f || st.isolate || st.mix_blend_mode != BlendMode::Normal ||
        st.backdrop_filters || st.clip_path->kind != ClipPath::Kind::None ||
        st.filters || st.mask)
        return true;
    return has_3d_context(box);
}

struct HitClip {
    Rect rect;
    bool clip_x = false;
    bool clip_y = false;
    bool applies_to_abs = false;
    const LayoutBox* round = nullptr;
};

// CSS Backgrounds 3, 4.3: a pointer does not hit what is outside of the curves
bool outside_corners(const LayoutBox& b, float px, float py) {
    if (!b.style->corners) return false;
    const Rect& r = b.border_box;
    const CornerRadii c = b.style->resolve_border_radii(r.w, r.h).fitted(r.w, r.h);
    const auto outside = [](float dx, float dy, float rx, float ry) {
        if (dx >= rx || dy >= ry) return false;
        const float x = 1.0f - dx / rx, y = 1.0f - dy / ry;
        return x * x + y * y > 1.0f;
    };
    const float left = px - r.x, top = py - r.y, right = r.x + r.w - px, bottom = r.y + r.h - py;
    return outside(left, top, c.tl, c.tl_y) || outside(right, top, c.tr, c.tr_y) || outside(right, bottom, c.br, c.br_y) || outside(left, bottom, c.bl, c.bl_y);
}

bool hit_clipped_by(const HitClip& c, float px, float py) {
    if (c.clip_x && (px < c.rect.x || px > c.rect.x + c.rect.w)) return true;
    if (c.clip_y && (py < c.rect.y || py > c.rect.y + c.rect.h)) return true;
    return c.round && outside_corners(*c.round, px, py);
}

bool hit_box_clip(const LayoutBox& b, HitClip& out, bool is_pos) {
    const bool is_root_or_body = b.node && b.node->is_root_or_body();
    const bool fallback_both = (b.style->overflow_x == Overflow::Visible && b.style->overflow_y == Overflow::Visible &&
                                b.style->overflow != Overflow::Visible);
    out.clip_x = fallback_both || (b.style->overflow_x != Overflow::Visible);
    // CSS Overflow L3 §3.2: overflow on <html>/<body> propagates to the viewport rather than
    // clipping document content (e.g. YouTube's `body { height: 0; overflow-y: scroll }`).
    out.clip_y = !is_root_or_body && (fallback_both || (b.style->overflow_y != Overflow::Visible));
    if (!out.clip_x && !out.clip_y) return false;
    const Rect edge = b.clip_edge();
    const float x = std::min(edge.x, b.border_box.x), y = std::min(edge.y, b.border_box.y);
    out.rect = {x, y, std::max(edge.x + edge.w, b.border_box.x + b.border_box.w) - x, std::max(edge.y + edge.h, b.border_box.y + b.border_box.h) - y};
    out.applies_to_abs = is_pos;
    out.round = out.clip_x && out.clip_y && b.style->corners && out.rect.w <= b.border_box.w && out.rect.h <= b.border_box.h ? &b : nullptr;
    return true;
}

bool hit_point_blocked_by_clips(const std::vector<HitClip>& clips, Position pos, float px, float py) {
    if (pos == Position::Fixed) return false;
    for (const auto& c : clips) {
        if (pos == Position::Absolute && !c.applies_to_abs) continue;
        if (hit_clipped_by(c, px, py)) return true;
    }
    return false;
}

bool hit_visual_bounds_may_hit(const LayoutBox& b, float px, float py, float sx, float sy, bool in_fixed) {
    if (has_3d_context(b) || b.is_sticky) return true;
    const Rect& vb = b.visual_bounds;
    if (px >= vb.x && px <= vb.x + vb.w && py >= vb.y && py <= vb.y + vb.h) return true;
    if (!in_fixed && (sx != 0.0f || sy != 0.0f)) {
        const float fx = px - sx;
        const float fy = py - sy;
        if (fx >= vb.x && fx <= vb.x + vb.w && fy >= vb.y && fy <= vb.y + vb.h) return true;
    }
    return false;
}

constexpr size_t kHitFan = 16;

const LayoutBox* nth_painted(const LayoutBox& box, size_t i) {
    const bool sorted = box.children_need_sort && box.hit_order && box.hit_order->size() == box.children.size();
    return box.children[sorted ? (*box.hit_order)[box.children.size() - 1 - i] : i].get();
}

const std::vector<std::vector<LayoutBox::HitArea>>& hit_areas_of(const LayoutBox& box) {
    if (box.hit_areas) return *box.hit_areas;
    using Area = LayoutBox::HitArea;
    constexpr float kAll = std::numeric_limits<float>::infinity();
    auto levels = std::make_unique<std::vector<std::vector<Area>>>();
    const auto add_level = [&](size_t n, auto&& area) {
        std::vector<Area> level((n + kHitFan - 1) / kHitFan, Area{kAll, kAll, -kAll, -kAll});
        for (size_t i = 0; i < n; ++i) {
            Area& all = level[i / kHitFan];
            const Area a = area(i);
            all = {std::min(all.l, a.l), std::min(all.t, a.t), std::max(all.r, a.r), std::max(all.b, a.b)};
        }
        levels->push_back(std::move(level));
    };
    add_level(box.children.size(), [&](size_t i) {
        const LayoutBox* ch = nth_painted(box, i);
        if (!ch) return Area{kAll, kAll, -kAll, -kAll};
        if (has_3d_context(*ch) || ch->is_sticky) return Area{-kAll, -kAll, kAll, kAll}; // as in hit_visual_bounds_may_hit()
        const Rect& v = ch->visual_bounds;
        return Area{v.x, v.y, v.x + v.w, v.y + v.h};
    });
    while (levels->back().size() > kHitFan) {
        const std::vector<Area> below = levels->back();
        add_level(below.size(), [&](size_t i) { return below[i]; });
    }
    box.hit_areas = std::move(levels);
    return *box.hit_areas;
}

// Calls fn for the children that can be at the point, and some others, from the first or the last painted one until it returns true
template <typename Fn>
bool hit_for_each_child(const LayoutBox& box, float px, float py, float sx, float sy, bool in_fixed, bool from_top, Fn&& fn) {
    const size_t n = box.children.size();
    if (n <= 2 * kHitFan) {
        for (size_t i = 0; i < n; ++i) if (fn(nth_painted(box, from_top ? n - 1 - i : i))) return true;
        return false;
    }
    const auto& levels = hit_areas_of(box);
    const auto in = [](const LayoutBox::HitArea& a, float x, float y) { return x >= a.l && x <= a.r && y >= a.t && y <= a.b; };
    const auto walk = [&](const auto& self, size_t level, size_t first, size_t count) -> bool { // level 0: children
        for (size_t k = 0; k < count; ++k) {
            const size_t i = first + (from_top ? count - 1 - k : k);
            if (level == 0) {
                if (fn(nth_painted(box, i))) return true;
                continue;
            }
            const LayoutBox::HitArea& a = levels[level - 1][i];
            if (!in(a, px, py) && (in_fixed || !in(a, px - sx, py - sy))) continue;
            const size_t below = level == 1 ? n : levels[level - 2].size();
            if (self(self, level - 1, i * kHitFan, std::min(kHitFan, below - i * kHitFan))) return true;
        }
        return false;
    };
    return walk(walk, levels.size(), 0, levels.back().size());
}

struct HitLayer {
    const LayoutBox* box = nullptr;
    int z_index = 0;
    uint32_t seq = 0;
    bool is_sc = false;
    bool enter_fixed = false;
};

// The picture of an <svg> asks for these itself, as shapes can be over them
bool is_foreign_part(const LayoutBox& parent, const LayoutBox& ch) {
    return parent.node && parent.node->tag == "svg" && ch.node && ch.node->tag == "foreignobject";
}

void collect_hit_layers(const LayoutBox& parent, float px, float py, float sx, float sy,
                        bool in_fixed, bool holds_fixed, // the view is not the containing block of fixed boxes
                        std::vector<HitClip>& active_clips, uint32_t& seq,
                        std::vector<HitLayer>& neg_sc, std::vector<HitLayer>& zero_pos,
                        std::vector<HitLayer>& pos_sc) {
    if (stack_low()) return;
    const bool pfg = hit_is_flex_or_grid(parent);
    hit_for_each_child(parent, px, py, sx, sy, in_fixed, false, [&](const LayoutBox* ch) -> bool {
        if (!ch || ch->style->visually_hidden || ch->top_layer || is_foreign_part(parent, *ch)) return false;
        if (!hit_visual_bounds_may_hit(*ch, px, py, sx, sy, in_fixed)) return false;

        const auto& cst = *ch->style;
        const uint32_t cur_seq = seq++;
        const bool is_root_fixed = (!in_fixed && !holds_fixed && cst.position == Position::Fixed);
        const float test_x = is_root_fixed ? (px - sx) : px;
        const float test_y = is_root_fixed ? (py - sy) : py;

        if (is_root_fixed) {
            int z = cst.z_index_auto ? 0 : cst.z_index;
            HitLayer item{ch, z, cur_seq, true, true};
            if (z < 0) neg_sc.push_back(item);
            else if (z > 0) pos_sc.push_back(item);
            else zero_pos.push_back(item);
            return false;
        }
        if (hit_establishes_stacking_context(*ch, false, pfg)) {
            if (hit_point_blocked_by_clips(active_clips, cst.position, test_x, test_y)) return false;
            int z = cst.z_index_auto ? 0 : cst.z_index;
            HitLayer item{ch, z, cur_seq, true, false};
            if (z < 0) neg_sc.push_back(item);
            else if (z > 0) pos_sc.push_back(item);
            else zero_pos.push_back(item);
            return false;
        }
        if (cst.position != Position::Static) {
            if (!hit_point_blocked_by_clips(active_clips, cst.position, test_x, test_y)) {
                zero_pos.push_back({ch, 0, cur_seq, false, false});
            }
        }

        // Propagate overflow clips in-place (mirroring paint.cc collect_sc_layers)
        const bool ch_pos = (cst.position != Position::Static);
        const size_t prev_clip_count = active_clips.size();
        uint64_t cleared_abs_mask = 0;
        std::vector<size_t> cleared_abs_overflow;
        if (ch_pos && prev_clip_count > 0) {
            for (size_t ci = 0; ci < prev_clip_count; ++ci) {
                if (!active_clips[ci].applies_to_abs) {
                    active_clips[ci].applies_to_abs = true;
                    if (ci < 64) cleared_abs_mask |= (uint64_t(1) << ci);
                    else cleared_abs_overflow.push_back(ci);
                }
            }
        }
        HitClip self_clip{};
        const bool ch_clips = hit_box_clip(*ch, self_clip, ch_pos);
        if (ch_clips) active_clips.push_back(self_clip);

        collect_hit_layers(*ch, px, py, sx, sy, in_fixed, holds_fixed,
                           active_clips, seq, neg_sc, zero_pos, pos_sc);

        if (ch_clips) active_clips.pop_back();
        if (cleared_abs_mask != 0) {
            for (size_t ci = 0; ci < prev_clip_count && ci < 64; ++ci) {
                if (cleared_abs_mask & (uint64_t(1) << ci)) active_clips[ci].applies_to_abs = false;
            }
        }
        for (size_t ci : cleared_abs_overflow) active_clips[ci].applies_to_abs = false;
        return false;
    });
}

// Takes a hit as the result, or with a list notes it there and goes on to what is below
using HitList = std::vector<const Node*>;
const Node* take_hit(const Node* n, HitList* all) {
    if (n && n->is_transition_part()) n = n->owner_doc->document_element();
    if (!all) return n;
    if (n && std::find(all->begin(), all->end(), n) == all->end()) all->push_back(n);
    return nullptr;
}

struct HitAsk {
    HitList* all;
    const LayoutBox::InsideSvg* svg;
};

const Node* hit_test_self_runs(const LayoutBox& box, float px, float py, const HitAsk& ask) {
    if (!box.style->visible || box.style->pointer_events_none) return nullptr;
    for (size_t i = box.inline_runs.size(); i-- > 0;) {
        if (!box.inline_runs[i].text_rect().contains(px, py)) continue;
        if (!ask.all) return box.inline_runs[i].node;
        for (const Node* n = box.inline_runs[i].node; n && n != box.node; n = n->parent) take_hit(n, ask.all);
    }
    return nullptr;
}

const Node* hit_test_sc(const LayoutBox& box, float px, float py, float sx, float sy, bool in_fixed, bool holds_fixed, bool is_root, const HitAsk& ask, PlanePart part = PlanePart::None);

const Node* hit_test_self_box(const LayoutBox& box, float px, float py, const HitAsk& ask) {
    const auto foreign = [&](const Node* n) -> const Node* {
        for (const auto& ch : box.children) if (ch->node == n) return hit_test_sc(*ch, px, py, 0.0f, 0.0f, true, true, false, ask);
        return nullptr;
    };
    if (ask.svg && box.node && box.node->tag == "svg" && !box.style->visually_hidden &&
        ((box.style->overflow_x == Overflow::Visible && box.style->overflow_y == Overflow::Visible) || (box.content_box.contains(px, py) && !outside_corners(box, px, py))))
        if (const Node* hit = (*ask.svg)(box, px - box.content_box.x, py - box.content_box.y, ask.all, foreign)) return hit;
    if (!box.style->visible || box.style->pointer_events_none) return nullptr;
    if (box.border_box.contains(px, py) && !outside_corners(box, px, py)) return take_hit(box.node, ask.all);
    return nullptr;
}

const Node* hit_test_normal_flow_children(const LayoutBox& parent, float px, float py, const HitAsk& ask) {
    if (stack_low()) return nullptr;
    const bool pfg = hit_is_flex_or_grid(parent);
    const Node* found = nullptr;
    hit_for_each_child(parent, px, py, 0.0f, 0.0f, true, true, [&](const LayoutBox* ch) -> bool {
        if (!ch || ch->style->visually_hidden) return false;
        const auto& cst = *ch->style;
        if (cst.position != Position::Static || hit_establishes_stacking_context(*ch, false, pfg)) return false;
        if (!hit_visual_bounds_may_hit(*ch, px, py, 0.0f, 0.0f, true)) return false;
        if (clipped_away(*ch, px, py)) return false;
        HitClip hc{};
        if (hit_box_clip(*ch, hc, false) && hit_clipped_by(hc, px, py)) return false;

        if (const Node* hit = hit_test_normal_flow_children(*ch, px, py, ask)) { found = hit; return true; }
        if (const Node* hit = hit_test_self_runs(*ch, px, py, ask)) { found = hit; return true; }
        if (const Node* hit = hit_test_self_box(*ch, px, py, ask)) { found = hit; return true; }
        return false;
    });
    return found;
}

const Node* hit_test_sc(const LayoutBox& box, float px, float py, float sx, float sy,
                        bool in_fixed, bool holds_fixed, bool is_root, const HitAsk& ask, PlanePart part) {
    const bool as_plane = part != PlanePart::None;
    if (box.style->visually_hidden || stack_low() || (box.node && box.node->in_transition)) return nullptr;
    const bool enter_fixed = (!in_fixed && is_root && box.style->position == Position::Fixed);
    if (enter_fixed) {
        px -= sx;
        py -= sy;
        in_fixed = true;
    }
    if (box.is_sticky) py -= box.sticky.at(sy) - box.sticky.orig;
    if (!as_plane && box.style->shares_3d_space()) {
        const std::vector<Plane3d> planes = planes_of(box);
        for (size_t i = planes.size(); i-- > 0;) {
            Planar back;
            float x = px, y = py;
            if (!Planar(planes[i].m).invert(back) || !back.map(x, y)) continue;
            if (const Node* hit = hit_test_sc(*planes[i].box, x, y, sx, sy, in_fixed, holds_fixed, is_root && planes[i].box == &box, ask, planes[i].part)) return hit;
        }
        return nullptr;
    }
    if (!as_plane && has_3d_context(box)) {
        const Mat4 m = box_matrix(box);
        if (box.style->backface_hidden && m.shows_back()) return nullptr;
        if (const Planar to(m); to != Planar()) {
            Planar back;
            if (!to.invert(back) || !back.map(px, py)) return nullptr;
        }
    }
    if (clipped_away(box, px, py)) return nullptr;
    if (!hit_visual_bounds_may_hit(box, px, py, sx, sy, in_fixed)) return nullptr;

    HitClip self_clip{};
    const bool has_self_clip = hit_box_clip(box, self_clip, box.style->position != Position::Static);
    const bool self_clipped = has_self_clip && hit_clipped_by(self_clip, px, py);

    // Fixed descendants escape the clip unless they belong to this box
    const bool is_fixed_cb = box.node && contains_fixed(box.node, box.style);
    if (self_clipped && is_fixed_cb) return nullptr;
    holds_fixed |= is_fixed_cb;

    if (part == PlanePart::Background) return self_clipped ? nullptr : hit_test_self_box(box, px, py, ask);
    if (!box.children.empty()) {
        std::vector<HitClip> active_clips;
        if (has_self_clip) active_clips.push_back(self_clip);
        std::vector<HitLayer> neg_sc, zero_pos, pos_sc;
        uint32_t seq = 0;
        collect_hit_layers(box, px, py, sx, sy, in_fixed, holds_fixed,
                           active_clips, seq, neg_sc, zero_pos, pos_sc);
        if (as_plane && box.style->shares_3d_space())
            for (auto* list : {&neg_sc, &zero_pos, &pos_sc})
                list->erase(std::remove_if(list->begin(), list->end(), [](const HitLayer& l) { return is_plane(*l.box); }), list->end());

        auto by_z_desc = [](const HitLayer& a, const HitLayer& b) {
            if (a.z_index != b.z_index) return a.z_index > b.z_index;
            return a.seq > b.seq;
        };
        auto test_layer = [&](const HitLayer& l) -> const Node* {
            const float lx = l.enter_fixed ? (px - sx) : px;
            const float ly = l.enter_fixed ? (py - sy) : py;
            const bool lfixed = in_fixed || l.enter_fixed;
            if (l.is_sc) {
                return hit_test_sc(*l.box, lx, ly, sx, sy, lfixed, holds_fixed, false, ask);
            }
            // Non-stacking-context positioned element (e.g. position: relative/absolute; z-index: auto):
            // its stacking-context descendants were already hoisted into this SC; test normal flow + self.
            HitClip lc{};
            if (hit_box_clip(*l.box, lc, true) && hit_clipped_by(lc, lx, ly)) return nullptr;
            if (const Node* hit = hit_test_normal_flow_children(*l.box, lx, ly, ask)) return hit;
            if (const Node* hit = hit_test_self_runs(*l.box, lx, ly, ask)) return hit;
            return hit_test_self_box(*l.box, lx, ly, ask);
        };

        // 1. Positive z-index stacking contexts (highest z, latest paint order first)
        if (pos_sc.size() > 1) std::stable_sort(pos_sc.begin(), pos_sc.end(), by_z_desc);
        for (const auto& l : pos_sc) {
            if (const Node* hit = test_layer(l)) return hit;
        }
        // 2. z-index: 0 / auto positioned elements & stacking contexts (latest paint order first)
        for (size_t i = zero_pos.size(); i-- > 0;) {
            if (const Node* hit = test_layer(zero_pos[i])) return hit;
        }
        // 3. Normal-flow descendants & own inline runs (skipped if self overflow clips point)
        if (!self_clipped) {
            if (const Node* hit = hit_test_normal_flow_children(box, px, py, ask)) return hit;
            if (const Node* hit = hit_test_self_runs(box, px, py, ask)) return hit;
        }
        // 4. Negative z-index stacking contexts (highest z e.g. -1 before -2, latest paint order first)
        if (neg_sc.size() > 1) std::stable_sort(neg_sc.begin(), neg_sc.end(), by_z_desc);
        for (const auto& l : neg_sc) {
            if (const Node* hit = test_layer(l)) return hit;
        }
    } else if (!self_clipped) {
        if (const Node* hit = hit_test_self_runs(box, px, py, ask)) return hit;
    }

    // 5. Own border box (background/border sits behind negative-z children in Appendix E)
    if (!self_clipped && part != PlanePart::Content) return hit_test_self_box(box, px, py, ask);
    return nullptr;
}

} // namespace

std::vector<const LayoutBox*> LayoutBox::top_layer_boxes() const {
    std::vector<const LayoutBox*> out;
    for (const auto& ch : children) if (ch->top_layer) out.push_back(ch.get());
    std::sort(out.begin(), out.end(), [](const LayoutBox* a, const LayoutBox* b) { return a->top_layer < b->top_layer; });
    return out;
}

const Node* LayoutBox::hit_test(float px, float py, float scroll_x, float scroll_y, std::vector<const Node*>* all, const InsideSvg* svg) const {
    const HitAsk ask{all, svg};
    if (node && node->owner_doc && node->owner_doc->transition && node->owner_doc->transition->holds) return take_hit(node, all);
    const std::vector<const LayoutBox*> top = top_layer_boxes();
    // HTML 6.3.1: a modal dialog makes everything else inert
    const Node* modal = nullptr;
    for (const LayoutBox* b : top) if (b->node && b->node->tag == "dialog" && !b->node->has_attr("popover")) modal = b->node;
    const auto inside = [&](const Node* n) {
        while (n && n != modal) n = n->parent ? n->parent : n->shadow_host;
        return n != nullptr;
    };
    for (size_t i = top.size(); i-- > 0;) {
        if (modal && !inside(top[i]->node)) continue;
        const bool fixed = top[i]->style->position == Position::Fixed;
        if (const Node* hit = hit_test_sc(*top[i], fixed ? px - scroll_x : px, fixed ? py - scroll_y : py, scroll_x, scroll_y, true, false, false, ask)) return hit;
    }
    if (node && node->in_transition) return take_hit(node, all);
    if (modal) return take_hit(node, all);
    return hit_test_sc(*this, px, py, scroll_x, scroll_y, false, false, true, ask);
}

// An inline element that shows or contains more than its text gets a box on each of its lines
bool needs_inline_box(const ComputedStyle& st) {
    for (const Length* pad : {&st.padding.top, &st.padding.right, &st.padding.bottom, &st.padding.left})
        if (pad->value != 0.0f || pad->calc_pct != 0.0f) return true;
    return !st.background.transparent() || st.bg || st.mask || st.border_image ||
           st.border_top > 0.0f || st.border_right > 0.0f || st.border_bottom > 0.0f || st.border_left > 0.0f ||
           (st.outline_width > 0.0f && st.outline_style != BorderStyle::None) || st.shown_before() || st.shown_after() || st.position != Position::Static || st.opacity < 1.0f || st.filters || !st.shadows.empty() || (st.anchor && !st.anchor->names.empty());
}

void undecorated(ComputedStyle& s) {
    s.background = Color::clear();
    s.bg = {};
    s.mask = {};
    s.border_image = {};
    s.shadows.clear();
    s.border_top = s.border_right = s.border_bottom = s.border_left = 0.0f;
    s.padding = s.margin = Edges{};
    s.corners = {};
    s.backdrop_filters.reset();
    s.clip_path = ClipPath{};
    s.clear_transform();
    s.overflow = s.overflow_x = s.overflow_y = Overflow::Visible;
    s.before_style.reset();
    s.after_style.reset();
}

float measure_run(std::string_view text, const InlineRun& run, FontEngine& fonts) {
    const TextFlow flow = text.size() == run.text.size() ? run.flow : TextFlow{run.flow.direction};
    const float w = fonts.measure_text(text, run.font_family, run.font_size, run.font_weight, run.font_italic, run.font_families.get(), flow);
    return run.spacing().any() ? w + run.spacing().of(text) : w;
}

// CSS Text 3 4.2
float tab_width(const ComputedStyle& st, float space, float from) {
    const float stop = st.tab_size_px ? st.tab_size : st.tab_size * space;
    if (stop <= 0.0f) return 0.0f;
    const float w = stop - std::fmod(std::max(0.0f, from), stop);
    return w < space * 0.5f ? w + stop : w;
}

float used_line_height(const ComputedStyle& st, FontEngine& fonts) {
    if (st.line_height_px >= 0.0f) return st.line_height_px;
    if (st.line_height >= 0.0f) return st.font_size * st.line_height;
    return normal_line_height(st, fonts);
}

float normal_line_height(const ComputedStyle& st, FontEngine& fonts) {
    if (st.font_size <= 0.0f) return 0.0f;
    return normal_line_height(fonts.metrics(st.font_family, st.font_size, st.font_weight, st.font_italic, st.font_families.get()));
}

float normal_line_height(const FontMetrics& m) {
    return std::round(m.ascent) + std::round(m.descent) + std::max(0.0f, m.line_height - m.ascent - m.descent);
}

bool LayoutBox::node_rect(const Node* target, Rect& out, std::vector<Rect>* lines, bool whole) const {
    const auto unite = [](Rect& out, const Rect& r, bool found) {
        const float x1 = found ? std::max(out.x + out.w, r.x + r.w) : r.x + r.w, y1 = found ? std::max(out.y + out.h, r.y + r.h) : r.y + r.h;
        out.x = found ? std::min(out.x, r.x) : r.x;
        out.y = found ? std::min(out.y, r.y) : r.y;
        out.w = x1 - out.x;
        out.h = y1 - out.y;
    };
    const LayoutBox* own = find_box(target);
    if (own && !own->inline_fragment) {
        out = own->border_box;
        if (own->next_part) {
            if (lines) lines->push_back(out);
            for (const LayoutBox* p = own->next_part; p; p = p->next_part) {
                if (out.empty() || !p->border_box.empty()) unite(out, p->border_box, !out.empty()); // CSSOM View 6
                if (lines) lines->push_back(p->border_box);
            }
            return true;
        }
        for (const auto& ch : own->children) { // captions belong to the box of a table
            if (own->style->display != Display::Table || ch->style->display != Display::TableCaption) continue;
            const float top = std::min(out.y, ch->border_box.y - ch->mar_t);
            out.h = std::max(out.y + out.h, ch->border_box.y + ch->border_box.h + ch->mar_b) - top;
            out.y = top;
        }
        if (lines) lines->push_back(out);
        return true;
    }
    // An inline element: all of its lines, in the box of its block
    const LayoutBox* block = nullptr;
    for (const Node* n = target; n && (!block || block->inline_fragment); n = n->parent ? n->parent : n->shadow_host) block = find_box(n);
    if (!block) return false;
    // The cells are in the box of the table, not in those of its rows
    while (block->parent && (block->style->display == Display::TableRow || block->style->display == Display::TableRowGroup)) block = block->parent;
    const bool flat = target->tree_root()->shadow_host != nullptr; // what is in a slot of it has another parent
    auto inside = [&](const Node* n) {
        while (n && n != target && n != block->node) n = flat ? flat_parent(n) : n->parent ? n->parent : n->shadow_host;
        return n == target;
    };
    bool found = false;
    auto add = [&](const Rect& r) {
        if (!found || whole || out.empty() || !r.empty()) unite(out, r, found && (whole || !out.empty())); // CSSOM View 6: those without a size do not count
        found = true;
        if (!lines) return;
        // The same line: they overlap by more than half of the lower one
        Rect* last = lines->empty() ? nullptr : &lines->back();
        const float common = last ? std::min(last->y + last->h, r.y + r.h) - std::max(last->y, r.y) : 0.0f;
        if (!last || own || common <= std::min(last->h, r.h) * 0.5f) lines->push_back(r);
        else if (last->w <= 0.0f) *last = r;
        else if (r.w > 0.0f && r.x < last->x + last->w + 0.5f && r.x + r.w > last->x - 0.5f) unite(*last, r, true);
        else if (r.w > 0.0f) lines->push_back(r); // other text is between them
    };
    // An element has a line before and after each group of blocks in it, if only an empty one
    bool on_line = false;
    const LayoutBox* blocks = nullptr;
    const auto add_empty = [&](const LayoutBox& b, bool under) {
        const TextAlign align = used_text_align(block->style->text_align, block->style->direction);
        const float at = align == TextAlign::Center ? 0.5f : align == TextAlign::Right ? 1.0f : 0.0f;
        add({b.border_box.x + b.border_box.w * at, b.border_box.y + (under ? b.border_box.h : 0.0f), 0.0f, 0.0f});
    };
    std::vector<const LayoutBox*> todo;
    for (const LayoutBox* p = block; p; p = p->next_part) todo.push_back(p);
    std::reverse(todo.begin(), todo.end());
    while (!todo.empty()) {
        const LayoutBox* b = todo.back();
        todo.pop_back();
        if (!own) for (const InlineRun& run : b->inline_runs) {
            const Node* from = run.node;
            if (flat && run.slotted) {
                const auto text = std::find_if(from->children.begin(), from->children.end(), [](const auto& ch) { return ch->is_text(); });
                if (text != from->children.end()) from = flat_parent(text->get());
            }
            if (!inside(from)) continue;
            add(run.text_rect());
        }
        const size_t next = todo.size();
        for (const auto& ch : b->children) {
            if (own || ch->block_part ? ch->inline_fragment && ch->node == target : ch->node != block->node && inside(ch->node)) {
                if (ch->block_part && !on_line) add_empty(*ch, false);
                on_line = !ch->block_part;
                blocks = ch->block_part ? ch.get() : nullptr;
                add(ch->border_box);
            }
            else if (ch->inline_fragment || ch->node == block->node || ch->style->display == Display::TableRow || ch->style->display == Display::TableRowGroup) todo.push_back(ch.get());
        }
        std::reverse(todo.begin() + static_cast<std::ptrdiff_t>(next), todo.end());
    }
    if (blocks) add_empty(*blocks, true);
    return found;
}

bool update_containers(Document& doc, const LayoutBox& root, bool& fresh) {
    fresh = false;
    if (!doc.has_containers) return false;
    std::unordered_map<const Node*, Document::ContainerSize> now;
    std::vector<const LayoutBox*> todo{&root};
    bool changed = false;
    while (!todo.empty()) {
        const LayoutBox& b = *todo.back();
        todo.pop_back();
        for (const auto& ch : b.children) todo.push_back(ch.get());
        if (b.style->container_type == ContainerType::Normal || !b.node || !b.node->is_element() || b.inline_fragment) continue;
        const Document::ContainerSize size{b.content_box.w, b.content_box.h};
        const auto was = doc.containers.find(b.node);
        const bool same = was != doc.containers.end() && std::fabs(was->second.w - size.w) < 0.01f &&
                          (b.style->container_type != ContainerType::Size || std::fabs(was->second.h - size.h) < 0.01f);
        if (!now.emplace(b.node, size).second || same) continue;
        doc.mark_style_dirty(const_cast<Node*>(b.node), false); // the restyle marks what moves
        changed = true;
        fresh |= was == doc.containers.end();
    }
    doc.containers = std::move(now);
    return changed;
}

namespace {

struct Extent {
    float l = std::numeric_limits<float>::max(), t = l, r = -l, b = -l;

    bool any() const { return l <= r; }
    void add(float x0, float y0, float x1, float y1) {
        l = std::min(l, x0);
        t = std::min(t, y0);
        r = std::max(r, x1);
        b = std::max(b, y1);
    }
    void add(const Rect& x) { if (!x.empty()) add(x.x, x.y, x.x + x.w, x.y + x.h); }
    void join(const Extent& x) { if (x.any()) add(x.l, x.t, x.r, x.b); }
    Rect rect() const { return any() ? Rect{l, t, r - l, b - t} : Rect{}; }
};

bool holds_fixed(const LayoutBox& b) { return b.node && contains_fixed(b.node, b.style); }
bool holds_absolute(const LayoutBox& b) { return b.node && (b.style->position != Position::Static || contains_fixed(b.node, b.style)); }

// Boxes out of flow count where their containing block is; `wanted` if that can be a box that is looked at
struct OutOfFlow { bool absolute_wanted, fixed_wanted; Extent absolute{}, fixed{}; };

// CSS Overflow 2.2: what the content of a box takes up with that of its descendants; boxes without a size take nothing
void add_overflow(const LayoutBox& box, Extent& to, OutOfFlow& out) {
    if (stack_low()) return;
    for (const InlineRun& run : box.inline_runs) to.add({run.rect.x, run.rect.y, run.rect.w - run.hang, run.rect.h});
    for (const auto& ch : box.children) {
        const ComputedStyle& st = ch->style;
        if ((st.position == Position::Fixed && !out.fixed_wanted) || (st.position == Position::Absolute && !out.absolute_wanted)) continue;
        Extent own;
        const bool contained = st.overflow_x == st.overflow_y && st.overflow != st.overflow_x;
        const bool open_x = st.overflow_x == Overflow::Visible && !contained, open_y = st.overflow_y == Overflow::Visible && !contained;
        const bool absolute = holds_absolute(*ch), fixed = holds_fixed(*ch);
        if (open_x || open_y || (!absolute && out.absolute_wanted) || (!fixed && out.fixed_wanted)) {
            OutOfFlow in{absolute || out.absolute_wanted, fixed || out.fixed_wanted};
            add_overflow(*ch, own, in);
            (absolute ? own : out.absolute).join(in.absolute);
            (fixed ? own : out.fixed).join(in.fixed);
        }
        if (own.any()) {
            const Rect port = ch->clip_edge();
            if (!open_x) own.l = std::max(own.l, port.x), own.r = std::min(own.r, port.x + port.w);
            if (!open_y) own.t = std::max(own.t, port.y), own.b = std::min(own.b, port.y + port.h);
            if (own.l > own.r || own.t > own.b) own = {};
        }
        const Rect& edge = ch->border_box;
        if (own.any()) own.add(edge.x, edge.y, edge.x + edge.w, edge.y + edge.h);
        else own.add(edge);
        if (!own.any()) continue;
        Rect r = own.rect();
        if (st.has_any_transform()) {
            const Rect& bb = ch->border_box;
            const Mat4 m = st.transform_matrix(bb.x, bb.y, bb.w, bb.h);
            if (ComputedStyle::is_pure_translation(m)) { // may be in the positions already
                r.x += static_cast<float>(m.m[0][3]) - ch->moved_x;
                r.y += static_cast<float>(m.m[1][3]) - ch->moved_y;
            } else {
                r = Planar(box_matrix(*ch)).bounds(r);
            }
        }
        (st.position == Position::Fixed ? out.fixed : st.position == Position::Absolute ? out.absolute : to).add(r);
    }
}

void add_overflow(const LayoutBox& box, Extent& to) {
    OutOfFlow out{holds_absolute(box), holds_fixed(box)};
    add_overflow(box, to, out);
    to.join(out.absolute);
    to.join(out.fixed);
}

// The places of the children in the flow with their margins; for those a scroller also has its padding at the end
void add_flow(const LayoutBox& box, const Node* of, Extent& to) {
    for (const InlineRun& run : box.inline_runs) to.add({run.rect.x, run.rect.y, run.rect.w - run.hang, run.rect.h});
    for (const auto& ch : box.children) {
        if (ch->inline_fragment || !ch->node || ch->node == of) {
            add_flow(*ch, of, to);
            const float y = ch->content_box.y - ch->rel_y; // its edges are in the line, above and below they are not
            if (ch->inline_fragment) to.add(ch->border_box.x - ch->rel_x, y, ch->border_box.x - ch->rel_x + ch->border_box.w, y);
            continue;
        }
        if (ch->style->position == Position::Absolute || ch->style->position == Position::Fixed) continue;
        const Rect& c = ch->border_box;
        const float x = c.x - ch->rel_x, y = c.y - ch->rel_y;
        to.add(x - ch->mar_l, y - ch->mar_t, x + c.w + ch->mar_r, y + c.h + ch->mar_b);
    }
}

} // namespace

Rect LayoutBox::content_extent() const {
    Extent all;
    add_overflow(*this, all);
    return all.rect();
}

Rect LayoutBox::scrolled_extent() const {
    Extent flow, all;
    add_flow(*this, node, flow);
    const bool lines = style->display != Display::Flex && style->display != Display::InlineFlex && style->display != Display::Grid && style->display != Display::InlineGrid;
    if (lines && flow_h > 0.0f) flow.add(content_box.x, content_box.y, content_box.x, content_box.y + flow_h);
    if (flow.any()) {
        if (scrolls_back_x()) flow.l -= pad_l;
        else flow.r += pad_r;
        if (scrolls_back_y()) flow.t -= pad_t;
        else flow.b += pad_b;
        all = flow;
    }
    add_overflow(*this, all);
    return all.rect();
}

Rect LayoutBox::clip_edge() const {
    Rect r = padding_box();
    const std::string* margin = style->svg.find("overflow-clip-margin");
    const bool contained = style->overflow_x == Overflow::Visible && style->overflow_y == Overflow::Visible && style->overflow != Overflow::Visible;
    if (!margin || !(contained || (style->overflow_x == Overflow::Clip && style->overflow_y == Overflow::Clip))) return r;
    if (margin->starts_with("content-box")) r = content_box;
    else if (margin->starts_with("border-box")) r = border_box;
    const size_t at = margin->rfind(' ');
    float by = 0.0f;
    scan_css_number(std::string_view(*margin).substr(at == std::string::npos ? 0 : at + 1), by);
    return {r.x - by, r.y - by, r.w + 2.0f * by, r.h + 2.0f * by};
}

Rect LayoutBox::padding_box() const {
    return {border_box.x + style->border_left, border_box.y + style->border_top, std::max(0.0f, border_box.w - style->border_left - style->border_right),
            std::max(0.0f, border_box.h - style->border_top - style->border_bottom)};
}

ClipOutline LayoutBox::clip_outline() const {
    using Box = ClipPath::Box;
    const ComputedStyle& st = *style;
    const ClipPath& cp = *st.clip_path;
    const Rect& b = border_box;
    Rect box = b;
    if (cp.box == Box::Padding) box = padding_box();
    else if (cp.box == Box::Content || cp.box == Box::Fill) box = content_box;
    else if (cp.box == Box::Margin) box = {b.x - mar_l, b.y - mar_t, b.w + mar_l + mar_r, b.h + mar_t + mar_b};
    CornerRadii radii;
    if (cp.kind == ClipPath::Kind::Box && st.corners) {
        const float t = b.y - box.y, l = b.x - box.x, r = box.x + box.w - b.x - b.w, d = box.y + box.h - b.y - b.h;
        radii = st.resolve_border_radii(b.w, b.h);
        if (cp.box != Box::Margin) {
            radii = radii.grown(t, r, d, l);
        } else { // CSS Shapes 1, 5: small radii grow by less
            const auto grow = [](float& radius, float by) {
                const float k = by > 0.0f && radius < by ? 1.0f + std::pow(radius / by - 1.0f, 3.0f) : 1.0f;
                radius = std::max(0.0f, radius + by * k);
            };
            grow(radii.tl, l), grow(radii.bl, l), grow(radii.tr, r), grow(radii.br, r);
            grow(radii.tl_y, t), grow(radii.tr_y, t), grow(radii.bl_y, d), grow(radii.br_y, d);
        }
    }
    return brwsr::clip_outline(cp, box, st.font_size, 1.0f, radii);
}

bool contains_fixed(const Node* n, const ComputedStyle& st) {
    return !n->is_root_element() && st.contains_fixed();
}

Rect LayoutBox::containing_block(float vw, float vh) const {
    const Position pos = style->position;
    const LayoutBox* up = parent;
    for (; up; up = up->parent) {
        if (pos == Position::Sticky ? up->style->overflow_x != Overflow::Visible || up->style->overflow_y != Overflow::Visible
            : pos == Position::Absolute || pos == Position::Fixed ? up->node && (contains_fixed(up->node, up->style) || (pos == Position::Absolute && up->style->position != Position::Static))
                                                                  : !up->inline_fragment && !up->block_part) break;
    }
    if (!up || (pos == Position::Sticky && !up->parent)) return {0.0f, 0.0f, vw, vh};
    return pos == Position::Absolute || pos == Position::Fixed ? up->padding_box() : up->content_box;
}

Rect LayoutBox::scroll_range() const {
    const Rect port = padding_box();
    const auto over = [](Overflow o, float inner, float outer) {
        return o == Overflow::Visible || o == Overflow::Clip ? 0.0f : std::max(0.0f, std::round(inner) - std::round(outer));
    };
    const float w = over(style->overflow_x, scroll_w, port.w), h = over(style->overflow_y, scroll_h, port.h);
    return {scrolls_back_x() ? -w : 0.0f, scrolls_back_y() ? -h : 0.0f, w, h};
}

Rect LayoutBox::resize_grip(bool& x, bool& y) const {
    using Resize = ComputedStyle::Resize;
    const Resize r = style->resize;
    const bool sideways = style->writing_mode != WritingMode::HorizontalTb;
    x = r == Resize::Both || r == Resize::Horizontal || r == (sideways ? Resize::Block : Resize::Inline);
    y = r == Resize::Both || r == Resize::Vertical || r == (sideways ? Resize::Inline : Resize::Block);
    if ((!x && !y) || !node || inline_fragment || !style->visible || style->overflow_y == Overflow::Visible || style->overflow_y == Overflow::Clip) return {};
    constexpr float kGrip = 15.0f;
    const Rect port = padding_box();
    const float w = std::min(kGrip, port.w), h = std::min(kGrip, port.h);
    return {style->direction == Direction::Rtl && !sideways ? port.x : port.x + port.w - w, port.y + port.h - h, w, h};
}

// The content begins at the right from right to left, and where the items or lines of a flex box are turned round
bool LayoutBox::scrolls_back_x() const {
    const bool flex = style->display == Display::Flex || style->display == Display::InlineFlex;
    const bool row = style->flex_dir == FlexDir::Row || style->flex_dir == FlexDir::RowReverse;
    const bool turned = flex && (row ? style->flex_dir == FlexDir::RowReverse : style->flex_wrap == FlexWrap::WrapReverse);
    return turned != (style->direction == Direction::Rtl);
}

bool LayoutBox::scrolls_back_y() const {
    const bool flex = style->display == Display::Flex || style->display == Display::InlineFlex;
    const bool row = style->flex_dir == FlexDir::Row || style->flex_dir == FlexDir::RowReverse;
    return flex && (row ? style->flex_wrap == FlexWrap::WrapReverse : style->flex_dir == FlexDir::ColumnReverse);
}

bool LayoutBox::screen_rect(const Node* target, Rect& out, std::vector<Rect>* lines) const {
    if (!node_rect(target, out, lines)) return false;
    to_screen(target, out, lines);
    return true;
}

void LayoutBox::to_screen(const Node* target, Rect& all, std::vector<Rect>* rects) const {
    const LayoutBox* box = nullptr;
    for (const Node* n = target; n && !box; n = n->parent ? n->parent : n->shadow_host) box = find_box(n);
    if (!box) return;
    const Planar to = page_mapping(*box);
    if (to == Planar()) return;
    const auto map = [&](Rect& r) {
        const Rect from = r;
        r = to.bounds(from);
        if (!r.empty()) return;
        float x = from.x, y = from.y; // without a size it still has a place
        if (to.map(x, y)) r.x = x, r.y = y;
    };
    map(all);
    if (rects) for (Rect& r : *rects) map(r);
}

void move_tree(LayoutBox& box, float dx, float dy) { LayoutCtx::offset_tree(box, dx, dy); }

void join_parts(const std::vector<LayoutBox*>& parts, bool vertical) {
    if (parts.size() < 2) return;
    BoxSlice s;
    const LayoutBox &first = *parts.front(), &last = *parts.back();
    s.vertical = vertical;
    s.border_start = vertical ? first.style->border_top : first.style->border_left;
    s.border_end = vertical ? last.style->border_bottom : last.style->border_right;
    s.pad_start = vertical ? first.pad_t : first.pad_l;
    s.pad_end = vertical ? last.pad_b : last.pad_r;
    for (const LayoutBox* p : parts) s.total += vertical ? p->border_box.h : p->border_box.w;
    for (LayoutBox* p : parts) {
        p->slice = std::make_unique<BoxSlice>(s);
        s.before += vertical ? p->border_box.h : p->border_box.w;
    }
}

void cut_corners(ComputedStyle& st, bool top, bool right, bool bottom, bool left) {
    if (!st.corners) return;
    CornerStyle c = st.corners.get();
    const bool cut[4] = {top || left, top || right, bottom || right, bottom || left};
    for (size_t i = 0; i < 4; ++i) if (cut[i]) c.x[i] = c.y[i] = Length::px(0.0f);
    st.corners.set(c);
}

namespace {
// While a layout uses the last one: the content of boxes that it drops, as the index of the last one points into it
thread_local std::vector<std::unique_ptr<LayoutBox>>* g_dropped = nullptr;

struct KeepsDropped {
    std::vector<std::unique_ptr<LayoutBox>> boxes;
    std::vector<std::unique_ptr<LayoutBox>>* const outer = g_dropped;
    explicit KeepsDropped(bool on) { if (on) g_dropped = &boxes; }
    KeepsDropped(const KeepsDropped&) = delete;
    ~KeepsDropped() { g_dropped = outer; }
};
} // namespace

LayoutBox::~LayoutBox() {
    if (g_dropped) {
        for (auto& child : children) if (child) g_dropped->push_back(std::move(child));
        return;
    }
    // Scripts replace deep trees from a stack that is nearly used up
    std::vector<std::unique_ptr<LayoutBox>> work;
    const auto take = [&work](LayoutBox& box) {
        for (auto& child : box.children)
            if (child && !child->children.empty()) work.push_back(std::move(child));
    };
    take(*this);
    while (!work.empty()) {
        const std::unique_ptr<LayoutBox> box = std::move(work.back());
        work.pop_back();
        take(*box);
        box->children.clear();
    }
}

const LayoutBox* LayoutBox::find_box(const Node* target) const {
    if (!target) return nullptr;
    if (box_index && !box_index->empty()) {
        auto it = box_index->find(target);
        return (it != box_index->end()) ? it->second : nullptr;
    }
    if (node == target) return this;
    for (const auto& ch : children) {
        if (const LayoutBox* found = ch->find_box(target)) return found;
    }
    return nullptr;
}

const LayoutBox* LayoutBox::find_generated(const Node* owner, bool after) const {
    if (!box_index) return nullptr;
    const auto it = box_index->generated.find(owner);
    return it != box_index->generated.end() ? it->second[after] : nullptr;
}

// The picture keeps its address while it stays the same, as the cache goes by that
static void draw_foreign_parts(LayoutBox& svg, FontEngine& fonts) {
    for (const auto& ch : svg.children) {
        if (!ch->in_picture || !ch->node) continue;
        float w = svg.content_box.w, h = svg.content_box.h;
        fit_svg_picture(w, h);
        const Rect area{svg.content_box.x, svg.content_box.y, svg.content_box.w, svg.content_box.h};
        auto img = draw_box_picture(*ch, area, static_cast<int>(w), static_cast<int>(h), fonts);
        auto& kept = const_cast<Node*>(ch->node)->media_image;
        if (!img || !kept || kept->width != img->width || kept->height != img->height || kept->rgba != img->rgba) kept = std::move(img);
    }
}

void draw_svg_box(LayoutBox& b, FontEngine& fonts, SvgDrawing how) {
    if (!b.node || !b.style->visible || b.style->visually_hidden || b.content_box.w < 1.0f || b.content_box.h < 1.0f) return;
    const int tw = static_cast<int>(std::lround(std::min(b.content_box.w, 1e6f))), th = static_cast<int>(std::lround(std::min(b.content_box.h, 1e6f)));
    const SvgColors colors = svg_colors(b.style);
    const bool open = b.style->overflow_x == Overflow::Visible && b.style->overflow_y == Overflow::Visible;
    if (how != SvgDrawing::Later) {
        b.image = rasterize_svg_cached(b.node, tw, th, open, colors, b.style->custom_props, fonts, how == SvgDrawing::Now);
        return;
    }
    const SvgCacheKey key{hash_svg(b.node, b.style->custom_props.get(), fonts), tw, th, open, colors};
    if (auto cached = lookup_svg_cached(key)) {
        b.image = std::move(cached);
        return;
    }
    auto spec = std::make_shared<DeferredSvgSpec>();
    spec->node = clone_svg_subtree_detached(b.node);
    if (!spec->node) return;
    spec->target_w = tw;
    spec->target_h = th;
    spec->open = open;
    spec->colors = colors;
    spec->vars = b.style->custom_props;
    auto stub = std::make_shared<Image>();
    if (open) stub->svg_reach = svg_reach(b.node, tw, th, colors, &fonts, b.style->custom_props);
    stub->width = tw + stub->svg_reach.left + stub->svg_reach.right;
    stub->height = th + stub->svg_reach.top + stub->svg_reach.bottom;
    stub->deferred_svg = std::move(spec);
    stub->has_deferred_svg.store(true, std::memory_order_release);
    b.image = std::move(stub);
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_svg_cache_mu);
#endif
    if (!g_svg_cache) g_svg_cache = new SvgRasterCache();
    g_svg_cache->note_later(key, b.image);
}

const Node* outer_svg(const Node* n) {
    const Node* svg = nullptr;
    for (; n && n->is_element(); n = n->parent) if (n->tag == "svg") svg = n;
    return svg;
}

SvgUsers svg_users(const LayoutBox& root, const FontEngine& fonts) {
    SvgUsers out;
    std::unordered_set<const Node*> targets;
    std::vector<const LayoutBox*> todo{&root};
    while (!todo.empty()) {
        const LayoutBox* b = todo.back();
        todo.pop_back();
        for (const auto& ch : b->children) todo.push_back(ch.get());
        if (!b->node || !b->node->is_element()) continue;
        targets.clear();
        const bool picture = b->node->tag == "svg";
        if (picture) hash_svg(b->node, b->style->custom_props.get(), fonts, nullptr, &targets);
        if (b->style->mask)
            for (const FillImage& i : b->style->mask->images)
                if (const Node* m = i.element.empty() ? nullptr : b->node->owner_doc->get_element_by_id(i.element)) out.masks.insert(outer_svg(m));
        for (const Node* t : targets)
            if (const Node* of = outer_svg(t); of && of != b->node) out.by_svg[of].insert(b->node);
    }
    return out;
}

void clear_svg_raster_cache() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(g_svg_cache_mu);
#endif
    if (g_svg_cache) g_svg_cache->clear();
}

bool materialize_deferred_svg(Image& img, FontEngine& fonts) {
    if (!img.has_deferred_svg.load(std::memory_order_acquire)) {
        return img.valid();
    }
    std::shared_ptr<const DeferredSvgSpec> spec;
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(img.pixels_mu);
#endif
        if (!img.has_deferred_svg.load(std::memory_order_relaxed)) {
            return img.valid_unlocked();
        }
        spec = img.deferred_svg;
    }
    if (!spec || !spec->node || spec->target_w <= 0 || spec->target_h <= 0) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(img.pixels_mu);
#endif
        img.deferred_svg.reset();
        img.has_deferred_svg.store(false, std::memory_order_release);
        return img.valid_unlocked();
    }
    auto rastered = rasterize_svg_cached(spec->node.get(), spec->target_w, spec->target_h, spec->open, spec->colors, spec->vars, fonts);
    if (!rastered || !rastered->valid()) return false;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(img.pixels_mu);
#endif
    if (img.has_deferred_svg.load(std::memory_order_relaxed)) {
        img.width = rastered->width;
        img.height = rastered->height;
        img.svg_reach = rastered->svg_reach;
        img.rgba = rastered->rgba;
        img.deferred_svg.reset();
        img.content_version.fetch_add(1u, std::memory_order_release);
        img.has_deferred_svg.store(false, std::memory_order_release);
    }
    return img.valid_unlocked();
}

Rect LayoutBox::picture_rect() const {
    const SvgReach r = image ? image->svg_reach : SvgReach{};
    if (r == SvgReach{}) return content_box;
    const float kx = content_box.w / static_cast<float>(std::max(1, image->width - r.left - r.right));
    const float ky = content_box.h / static_cast<float>(std::max(1, image->height - r.top - r.bottom));
    return {content_box.x - static_cast<float>(r.left) * kx, content_box.y - static_cast<float>(r.top) * ky,
            static_cast<float>(image->width) * kx, static_cast<float>(image->height) * ky};
}

std::string layout_difference(const LayoutBox& a, const LayoutBox& b) {
    // Two to four steps of a float where the box is, as both layouts round there
    const float steps = std::max(std::fabs(a.border_box.x) + a.border_box.w, std::fabs(a.border_box.y) + a.border_box.h) / (1 << 22);
    const auto near = [steps](float x, float y) { return std::fabs(x - y) <= 0.01f + steps || x == y; };
    const auto same = [&](const Rect& x, const Rect& y) { return near(x.x, y.x) && near(x.y, y.y) && near(x.w, y.w) && near(x.h, y.h); };
    const auto sums = [&](const MarginSet& x, const MarginSet& y) { return near(x.pos, y.pos) && near(x.neg, y.neg); };
    const auto value = [](const auto& x, const auto& y) { return x == y || (x && y && *x == *y); };
    const auto runs = [&](const InlineRun& x, const InlineRun& y) {
        return x.node == y.node && x.text == y.text && same(x.rect, y.rect) && near(x.text_h, y.text_h) && x.color == y.color && x.background == y.background && near(x.pad_x, y.pad_x) &&
               near(x.pad_y, y.pad_y) && x.opacity == y.opacity && x.font_size == y.font_size && x.font_weight == y.font_weight && x.font_italic == y.font_italic && x.font_family == y.font_family &&
               value(x.font_families, y.font_families) && x.letter_spacing == y.letter_spacing && x.word_spacing == y.word_spacing && near(x.hang, y.hang) && value(x.ink, y.ink) &&
               x.lines == y.lines && x.visible == y.visible;
    };
    // Each layout has a picture of its own for an <svg> that is drawn later
    const auto later = [](const Image* x) -> std::shared_ptr<const DeferredSvgSpec> {
        if (!x) return nullptr;
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(x->pixels_mu);
#endif
        return x->deferred_svg;
    };
    const auto picture = [&](const Image* x, const Image* y) {
        if (x == y) return true;
        const auto p = later(x), q = later(y);
        return p && q && p->target_w == q->target_w && p->target_h == q->target_h && p->open == q->open && p->vars == q->vars;
    };
    const char* what = nullptr;
    const auto check = [&](bool ok, const char* name) { if (!ok && !what) what = name; };
    check(a.node == b.node && a.generated == b.generated, "node");
    check(compare_styles(*a.style, *b.style) == StyleChange::None, "style");
    check(same(a.border_box, b.border_box), "border_box");
    check(same(a.content_box, b.content_box), "content_box");
    check(near(a.pad_t, b.pad_t) && near(a.pad_r, b.pad_r) && near(a.pad_b, b.pad_b) && near(a.pad_l, b.pad_l), "padding");
    check(near(a.mar_t, b.mar_t) && near(a.mar_r, b.mar_r) && near(a.mar_b, b.mar_b) && near(a.mar_l, b.mar_l), "margin");
    check(sums(a.top_mar, b.top_mar) && sums(a.bot_mar, b.bot_mar) && a.collapses == b.collapses, "margins that meet");
    check(near(a.flow_h, b.flow_h) && near(a.frame_top, b.frame_top) && near(a.frame_gap_x, b.frame_gap_x) && near(a.frame_gap_w, b.frame_gap_w), "flow");
    check(near(a.scroll_w, b.scroll_w) && near(a.scroll_h, b.scroll_h) && near(a.scroll_left, b.scroll_left) && near(a.scroll_top, b.scroll_top), "scrolling");
    check(near(a.rel_x, b.rel_x) && near(a.rel_y, b.rel_y) && near(a.moved_x, b.moved_x) && near(a.moved_y, b.moved_y) && a.is_sticky == b.is_sticky, "moves");
    check(near(a.reach_r, b.reach_r) && near(a.reach_b, b.reach_b) && same(a.visual_bounds, b.visual_bounds), "bounds");
    check(a.baselines.any == b.baselines.any && near(a.baselines.first, b.baselines.first) && near(a.baselines.last, b.baselines.last) && a.baseline_child == b.baseline_child, "baselines");
    check(picture(a.image.get(), b.image.get()) && a.bg_images == b.bg_images && a.mask_images == b.mask_images && value(a.clip_mask, b.clip_mask) && a.border_image == b.border_image, "images");
    check(value(a.hit_order, b.hit_order) && a.top_layer == b.top_layer && a.dom_order == b.dom_order, "order");
    check(a.has_abs_children == b.has_abs_children && a.text_trim == b.text_trim && a.inline_fragment == b.inline_fragment && a.block_part == b.block_part && a.lasting == b.lasting, "kind");
    check(a.inline_runs.size() == b.inline_runs.size() && std::equal(a.inline_runs.begin(), a.inline_runs.end(), b.inline_runs.begin(), runs), "text");
    const auto sizes = [&](const std::vector<float>& x, const std::vector<float>& y) { return std::equal(x.begin(), x.end(), y.begin(), y.end(), near); };
    const auto *g = a.grid_tracks.get(), *h = b.grid_tracks.get();
    check(g && h ? sizes(g->cols, h->cols) && sizes(g->rows, h->rows) && sizes(g->col_at, h->col_at) && sizes(g->row_at, h->row_at) : g == h, "grid");
    check(a.children.size() == b.children.size(), "children");
    if (what) {
        const Node* const n = a.node ? a.node : b.node;
        const auto at = [](const Rect& r) { return " [" + std::to_string(r.x) + "," + std::to_string(r.y) + " " + std::to_string(r.w) + "x" + std::to_string(r.h) + "]"; };
        return "<" + (n && n->is_element() ? n->tag + "#" + std::string(n->id_attr()) : std::string("text")) + ">: " + what + at(a.border_box) + at(b.border_box);
    }
    for (size_t i = 0; i < a.children.size(); ++i) if (std::string found = layout_difference(*a.children[i], *b.children[i]); !found.empty()) return found;
    return {};
}

bool attach_svg_masks(const Document& doc, const ImageCache& images) {
    bool changed = false;
    std::erase_if(doc._svg_masks, [&](const std::weak_ptr<SvgMaskPictures>& ref) {
        const auto mask = ref.lock();
        if (!mask) return true;
        for (size_t i = 0; i < mask->urls.size(); ++i) {
            const auto it = images.find(mask->urls[i]);
            auto image = it != images.end() && it->second && it->second->has_content() ? it->second : nullptr;
            changed = changed || image != mask->images[i];
            mask->images[i] = std::move(image);
        }
        return false;
    });
    return changed;
}

void LayoutBox::attach_fill_images(const ImageCache& images) {
    auto attach = [&](const FillStyleRef& fill, std::vector<std::shared_ptr<Image>>& to, ImageCors cors) {
        if (!fill) { to.clear(); return; }
        to.resize(fill->images.size());
        for (size_t i = 0; i < to.size(); ++i) {
            if (!fill->images[i].element.empty()) continue; // drawn by the layout
            to[i] = nullptr;
            const auto it = images.find(image_key(fill->images[i].url, cors));
            if (it != images.end() && it->second && it->second->has_content()) to[i] = it->second;
        }
    };
    attach(style->bg, bg_images, ImageCors::None);
    attach(style->mask, mask_images, ImageCors::Anonymous);
    border_image = nullptr;
    if (!style->border_image) return;
    const auto it = images.find(style->border_image.p->source.url);
    if (it != images.end() && it->second && it->second->has_content()) border_image = it->second;
}

namespace {

// visual_bounds and the reach of a box from its own and those of its children
void update_bounds(LayoutBox& b) {
    constexpr float kNone = std::numeric_limits<float>::lowest();
    const bool root = !b.parent;
    const bool counts = root || b.style->position != Position::Fixed;
    const bool root_or_body = root || (b.node && b.node->is_root_or_body());
    const bool clips_y = !root_or_body && (b.style->overflow_y != Overflow::Visible || b.style->overflow != Overflow::Visible);
    b.reach_r = b.reach_b = kNone;
    auto reach = [&](float r, float bottom) {
        b.reach_r = std::max(b.reach_r, r);
        b.reach_b = std::max(b.reach_b, bottom);
    };
    float x0 = b.border_box.x, y0 = b.border_box.y;
    float x1 = x0 + b.border_box.w, y1 = y0 + b.border_box.h;
    if (counts && b.border_box.w > 0.0f && b.border_box.h > 0.0f) reach(x1, y1);
    auto include = [&](float l, float t, float r, float bottom) {
        x0 = std::min(x0, l);
        y0 = std::min(y0, t);
        x1 = std::max(x1, r);
        y1 = std::max(y1, bottom);
    };
    if (const Rect p = b.picture_rect(); b.image) include(p.x, p.y, p.x + p.w, p.y + p.h);
    for (const InlineRun& run : b.inline_runs) {
        const Rect& r = run.rect;
        include(r.x, r.y, r.x + r.w, r.y + r.h);
        if (counts && run.visible) reach(r.x + r.w - run.hang, r.y + r.h);
    }
    for (const auto& ch : b.children) {
        const Rect& v = ch->visual_bounds;
        // Conservative bounds when the child has a transform
        const float more_w = ch->style->has_any_transform() ? v.w : 0.0f, more_h = ch->style->has_any_transform() ? v.h : 0.0f;
        include(v.x - more_w, v.y - more_h, v.x + v.w + more_w, v.y + v.h + more_h);
        auto include_mapped = [&](const Mat4& m, const Rect& from) {
            const Rect r = Planar(m).bounds(from);
            if (!r.empty()) include(r.x, r.y, r.x + r.w, r.y + r.h);
        };
        if (ch->style->shares_3d_space() && !is_plane(*ch)) for (const Plane3d& p : planes_of(*ch)) include_mapped(p.m, p.box->visual_bounds);
        else if (has_3d_context(*ch)) include_mapped(box_matrix(*ch), v);
        if (counts && !clips_y) reach(ch->reach_r, ch->reach_b);
    }
    b.visual_bounds = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    b.hit_areas.reset();
    if (root) {
        b.scroll_w = std::max(b.border_box.w, b.reach_r - b.border_box.x);
        b.scroll_h = std::max(b.border_box.h, b.reach_b - b.border_box.y);
    }
}

void shift_bounds(LayoutBox& b, float dx, float dy) {
    b.hit_areas.reset();
    b.visual_bounds.x += dx;
    b.visual_bounds.y += dy;
    b.reach_r += dx;
    b.reach_b += dy;
    for (float* y : {&b.sticky.orig, &b.sticky.min, &b.sticky.max}) *y += dy;
    for (auto& ch : b.children) shift_bounds(*ch, dx, dy);
}

} // namespace

namespace {
// Of an axis where one side alone is set, before and after: its two values
std::pair<const Length*, const Length*> inset_of(const Length& start, const Length& end, const Length& new_start, const Length& new_end) {
    if (!start.is_auto() && !new_start.is_auto() && end.is_auto() && new_end.is_auto()) return {&start, &new_start};
    if (start.is_auto() && new_start.is_auto() && !end.is_auto() && !new_end.is_auto()) return {&end, &new_end};
    return {};
}

struct View {
    float w = 0.0f, h = 0.0f, font = 16.0f;
    explicit View(const LayoutBox& box) {
        const LayoutBox* root = &box;
        while (root->parent) root = root->parent;
        w = root->origin.w;
        h = root->origin.h;
        font = root->style->root_size();
    }
    float px(const Length& l, float base, const ComputedStyle& st) const { return l.resolve(base, st.font_size, font, w, h); }
};

bool stays_inside(const LayoutBox& b) {
    if (b.style->position == Position::Fixed || b.style->position == Position::Sticky || b.style->anchor || b.next_part || b.slice || stack_low()) return false;
    return std::all_of(b.children.begin(), b.children.end(), [](const auto& ch) { return stays_inside(*ch); });
}

void place_by_insets(LayoutBox& box) {
    const ComputedStyle& st = *box.style;
    const View view(box);
    const Rect in = box.containing_block(view.w, view.h);
    float x = box.border_box.x, y = box.border_box.y;
    if (!st.left.is_auto()) x = in.x + view.px(st.left, in.w, st) + box.mar_l + box.moved_x;
    else if (!st.right.is_auto()) x = in.x + in.w - view.px(st.right, in.w, st) - box.border_box.w - box.mar_r + box.moved_x;
    if (!st.top.is_auto()) y = in.y + view.px(st.top, in.h, st) + box.mar_t + box.moved_y;
    else if (!st.bottom.is_auto()) y = in.y + in.h - view.px(st.bottom, in.h, st) - box.border_box.h - box.mar_b + box.moved_y;
    const float dx = x - box.border_box.x, dy = y - box.border_box.y;
    LayoutCtx::move_kept(box, x, y);
    shift_bounds(box, dx, dy);
}
} // namespace

bool moves_by_insets(const LayoutBox& box, const ComputedStyle& to) {
    const ComputedStyle& from = *box.style;
    if (from.position != Position::Absolute && from.position != Position::Fixed) return false;
    ComputedStyle rest = from;
    rest.left = to.left;
    rest.right = to.right;
    rest.top = to.top;
    rest.bottom = to.bottom;
    if (compare_styles(rest, to) != StyleChange::None) return false;
    if (!box.parent || !box.node || box.node->top_layer || box.top_layer || box.generated || box.inline_fragment || from.anchor || from.refers_to_svg() || box.next_part || box.slice) return false;
    const bool fixed = from.position == Position::Fixed;
    if (!std::all_of(box.children.begin(), box.children.end(), [](const auto& ch) { return stays_inside(*ch); })) return false;
    bool inside = true; // of the containing block
    for (const LayoutBox* p = box.parent; p; p = p->parent) {
        const ComputedStyle& st = *p->style;
        if (st.column_count > 0 || !st.column_width.is_auto() || p->next_part || p->slice || p->in_picture) return false;
        if (p->parent && p->node && !p->node->is_root_or_body() && LayoutCtx::has_scroll_overflow(st) &&
            (p->scroll_left != 0.0f || p->scroll_top != 0.0f || p->node->scroll_left != 0.0f || p->node->scroll_top != 0.0f)) return false;
        if (!inside) continue;
        if (p->inline_fragment || p->block_part || st.display == Display::Grid || st.display == Display::InlineGrid) return false;
        inside = !(p->node && (contains_fixed(p->node, st) || (!fixed && st.position != Position::Static)));
    }
    const View view(box);
    const Rect in = box.containing_block(view.w, view.h);
    if (!(from.left == to.left && from.right == to.right)) {
        const auto side = inset_of(from.left, from.right, to.left, to.right);
        if (!side.first) return false;
        // The width by the content, if there is room for it
        const float room = in.w - std::max(view.px(*side.first, in.w, from), view.px(*side.second, in.w, from));
        if ((from.width.is_auto() || from.width.is_intrinsic()) && box.border_box.w + box.mar_l + box.mar_r > room - 0.5f) return false;
    }
    return (from.top == to.top && from.bottom == to.bottom) || inset_of(from.top, from.bottom, to.top, to.bottom).first;
}

void move_boxes(const std::vector<BoxMove>& moves) {
    std::vector<std::pair<size_t, LayoutBox*>> around; // with the depth
    std::unordered_set<const LayoutBox*> seen;
    for (const BoxMove& m : moves) {
        if (m.placed) {
            place_by_insets(*m.box);
        } else {
            LayoutCtx::offset_tree(*m.box, m.dx, m.dy);
            shift_bounds(*m.box, m.dx, m.dy);
            m.box->moved_x += m.dx;
            m.box->moved_y += m.dy;
        }
        size_t depth = 0;
        for (const LayoutBox* p = m.box->parent; p; p = p->parent) ++depth;
        for (LayoutBox* p = m.box; p && seen.insert(p).second; p = p->parent) around.emplace_back(depth--, p);
    }
    std::sort(around.begin(), around.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    const bool placed = std::any_of(moves.begin(), moves.end(), [](const BoxMove& m) { return m.placed; });
    for (const auto& [depth, box] : around) {
        update_bounds(*box);
        if (placed && box->parent && box->node && box->node->is_element() && !box->node->is_root_or_body() && LayoutCtx::has_scroll_overflow(box->style)) LayoutCtx::measure_scroll_size(*box);
    }
}

std::unique_ptr<LayoutBox> compute_layout(const Document& doc,
                                          const StyleMap& styles,
                                          FontEngine& fonts,
                                          const ImageCache& images,
                                          float viewport_w,
                                          float viewport_h,
                                          LayoutBox* last, bool afresh) {
    std::vector<PendingOof> root_pending_abs;
    std::vector<PendingOof> root_pending_fixed;
    LayoutCtx ctx{styles, fonts, images, viewport_w, viewport_h, 16.0f, {}, {}, &root_pending_abs, &root_pending_fixed, nullptr, {}, {}, {}, {}, {}, {}, 0, false};
    ctx.afresh = afresh;
    Node* root_elem = doc.document_element();
    if (!root_elem) return nullptr;

    uint32_t next_ord = 1;
    {
        std::vector<std::pair<const Node*, bool>> ord_stack;
        ord_stack.reserve(256);
        ord_stack.emplace_back(root_elem, false);
        while (!ord_stack.empty()) {
            const auto [n, exiting] = ord_stack.back();
            ord_stack.pop_back();
            if (!n) continue;
            const uint32_t nid = n->id;
            if (exiting) {
                ctx.dom_order_end.set(nid, next_ord++);
                continue;
            }
            ctx.dom_order.set(nid, next_ord++);
            ord_stack.emplace_back(n, true);
            for (size_t i = n->children.size(); i-- > 0;) {
                ord_stack.emplace_back(n->children[i].get(), false);
            }
            if (n->shadow_root) {
                for (size_t i = n->shadow_root->children.size(); i-- > 0;) {
                    ord_stack.emplace_back(n->shadow_root->children[i].get(), false);
                }
            }
        }
    }

    ctx.root_font = ctx.style_of(root_elem).root_size();
    ctx.doc = &doc;
    attach_svg_masks(doc, images);
    if (last && last->box_index && !last->truncated && last->origin.w == viewport_w && last->origin.h == viewport_h && last->style->root_size() == ctx.root_font) ctx.last = last;
    ctx.page_x = doc.page_x;
    ctx.page_y = doc.page_y;
    const KeepsDropped dropped(!afresh);
    auto root_box = ctx.layout_element(root_elem, viewport_w, viewport_h, 0.0f, 0.0f, false);
    if (root_box) {
        if (root_box->border_box.h < viewport_h) {
            root_box->border_box.h = viewport_h;
            root_box->content_box.h = std::max(root_box->content_box.h, viewport_h);
        }
        const Rect icb{0.0f, 0.0f, viewport_w, viewport_h};
        if (!root_pending_abs.empty()) ctx.resolve_pending_oof(root_pending_abs, icb, false, root_box.get());
        if (!root_pending_fixed.empty()) ctx.resolve_pending_oof(root_pending_fixed, icb, true, root_box.get());
        ctx.place_top_layer(*root_box, icb);
        doc.anchored_to_page = ctx.follows_page;
        ctx.place_foreign(*root_box);
        ctx.release_stand_ins(*root_box);
        ctx.apply_transforms(*root_box);
        ctx.place_sticky(*root_box, nullptr, nullptr, false);

        // Precompute O(1) Node->LayoutBox index ONLY on root_box (saves 56B per non-root LayoutBox),
        // visual bounding boxes, zero-allocation hit-test order, AND viewport scrollable extents in ONE pass.
        root_box->box_index = std::make_unique<BoxIndex>();
        auto& bidx = *root_box->box_index;
        bidx.reserve(styles.size());
        const auto flex_order = [](const LayoutBox& b) { return b.style->position == Position::Absolute || b.style->position == Position::Fixed ? 0 : b.style->order; };
        std::unordered_map<const Node*, std::shared_ptr<const Node>> filter_copies;
        const auto filter_of = [&](const Node* n, const LayoutBox& b) {
            auto& copy = filter_copies[n];
            if (!copy) copy = clone_svg_subtree_detached(n);
            const auto of = styles.find(n);
            auto ref = std::make_shared<SvgFilterRef>();
            ref->filter = copy;
            ref->current = of != styles.end() ? of->second.color : b.style->color;
            const Rect& r = b.border_box;
            ref->reach = svg_filter_reach(*n, {{}, 0.0f, 0.0f, r.w, r.h, r.w, r.h});
            ref->hash = hash_svg(n, nullptr, fonts) * 31u + ref->current.to_rgba32();
            return std::shared_ptr<const SvgFilterRef>(std::move(ref));
        };
        std::function<void(LayoutBox&)> finalize_box = [&](LayoutBox& b) {
            if (b.node && (b.generated == LayoutBox::Before || b.generated == LayoutBox::After)) {
                const LayoutBox*& of = bidx.generated[b.node][b.generated == LayoutBox::After];
                if (!of) of = &b;
            } else if (b.node && bidx.find(b.node) == bidx.end()) {
                bidx.emplace(b.node, &b);
            }
            b.attach_fill_images(images);
            if (b.image && b.image->svg_doc) b.image->svg_doc->use_fonts(&fonts);
            if (b.border_image && b.border_image->svg_doc) b.border_image->svg_doc->use_fonts(&fonts);
            for (const auto* list : {&b.bg_images, &b.mask_images}) for (const auto& img : *list) if (img && img->svg_doc) img->svg_doc->use_fonts(&fonts);
            bool need_sort = false;
            const bool pfg = (b.style->display == Display::Flex || b.style->display == Display::InlineFlex ||
                              b.style->display == Display::Grid || b.style->display == Display::InlineGrid);
            for (size_t i = 0; i < b.children.size(); ++i) {
                LayoutBox& ch = *b.children[i];
                ch.parent = &b;
                finalize_box(ch);
                if (i == 0 || need_sort) continue;
                const LayoutBox& prev = *b.children[i - 1];
                const int o = pfg ? flex_order(ch) : 0, before = pfg ? flex_order(prev) : 0;
                need_sort = o != before ? o < before : ch.dom_order < prev.dom_order;
            }
            if (b.node && b.node->is_element() && b.node->tag == "svg" && !b.image &&
                b.style->visible && !b.style->visually_hidden &&
                b.content_box.w >= 1.0f && b.content_box.h >= 1.0f) {
                const bool near_fold = b.border_box.y < viewport_h * 1.5f || b.style->position == Position::Fixed || b.is_sticky;
                draw_foreign_parts(b, fonts);
                draw_svg_box(b, fonts, near_fold ? SvgDrawing::Now : SvgDrawing::Later);
            }
            LayoutCtx::sum_up(b);
            b.children_need_sort = need_sort;
            if (need_sort) { // the order of painting, backwards; layers are sorted where they are collected
                auto ho = std::make_unique<std::vector<uint32_t>>(b.children.size());
                for (size_t i = 0; i < b.children.size(); ++i) (*ho)[i] = static_cast<uint32_t>(i);
                std::stable_sort(ho->begin(), ho->end(), [&](uint32_t a, uint32_t c) {
                    const LayoutBox &ba = *b.children[a], &bc = *b.children[c];
                    if (const int oa = pfg ? flex_order(ba) : 0, oc = pfg ? flex_order(bc) : 0; oa != oc) return oa > oc;
                    return ba.dom_order != bc.dom_order ? ba.dom_order > bc.dom_order : a > c;
                });
                b.hit_order = std::move(ho);
            }
            update_bounds(b);
            if (b.style->refers_to_svg() && b.node && b.node->owner_doc) {
                const auto use_of = [&](const Node* n) {
                    SvgMaskUse use;
                    use.mask = n;
                    use.box = {0.0f, 0.0f, b.border_box.w, b.border_box.h};
                    use.limit = {b.visual_bounds.x - b.border_box.x, b.visual_bounds.y - b.border_box.y, b.visual_bounds.w, b.visual_bounds.h};
                    if (const auto of = styles.find(n); of != styles.end()) {
                        use.current = of->second.color;
                        use.vars = of->second.custom_props;
                    }
                    return use;
                };
                const auto masks_as = [&](std::string_view id, std::string_view tag) {
                    const Node* const n = b.node->owner_doc->get_element_by_id(id);
                    return n && n->tag == tag ? n : nullptr;
                };
                b.svg_filters.clear();
                float spread = b.style->filters ? filter_outset(*b.style->filters) : 0.0f;
                for (const auto* list : {&b.style->filters, &b.style->backdrop_filters}) {
                    if (*list) for (const FilterOp& f : **list) {
                        if (f.kind != FilterOp::Kind::Url) continue;
                        const std::string_view id = f.url;
                        const Node* n = id.starts_with("#") ? masks_as(id.substr(1), "filter") : nullptr;
                        // As in Blink, one without primitives leaves boxes alone
                        if (n && std::none_of(n->children.begin(), n->children.end(), [](const auto& c) { return c->is_element() && c->tag.starts_with("fe"); })) n = nullptr;
                        b.svg_filters.push_back(n ? filter_of(n, b) : nullptr);
                        if (n && list == &b.style->filters) spread += b.svg_filters.back()->reach;
                    }
                }
                const size_t masks = b.style->mask.refers() ? b.mask_images.size() : 0;
                b.mask_areas.assign(masks, {});
                for (size_t i = 0; i < masks; ++i) {
                    const std::string& id = b.style->mask->images[i].element;
                    if (id.empty()) continue;
                    SvgMaskUse use = use_of(masks_as(id, "mask"));
                    use.mode = FillStyle::at(b.style->mask->modes, i, MaskMode::MatchSource);
                    b.mask_images[i] = draw_svg_mask_cached(use, fonts, b.mask_areas[i]);
                }
                b.clip_mask = nullptr;
                const std::string_view id = b.style->clip_path->kind == ClipPath::Kind::Url ? std::string_view(b.style->clip_path->path) : "";
                const Node* const clip = id.empty() ? nullptr : masks_as(id.substr(id.starts_with("#") ? 1 : 0), "clippath");
                if (clip) {
                    auto drawn = std::make_unique<LayoutBox::ClipMask>();
                    SvgMaskUse use = use_of(clip);
                    if (b.style->filters) { // they come before the clip
                        use.limit = {use.limit.x - spread, use.limit.y - spread, use.limit.w + 2.0f * spread, use.limit.h + 2.0f * spread};
                    }
                    drawn->image = draw_svg_mask_cached(use, fonts, drawn->at);
                    if (!drawn->image || drawn->image->width > 0) b.clip_mask = std::move(drawn);
                }
            }
        };
        finalize_box(*root_box);
        root_box->truncated = ctx.truncated;
        root_box->laid_out = ctx.laid_out;
        root_box->origin = {0.0f, 0.0f, viewport_w, viewport_h, {}, 0};
    }
    return root_box;
}

} // namespace brwsr
