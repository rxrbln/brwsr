// SVG files that <use> elements of a page take parts of (SVG 2, 5.5)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/svg_file.h"
#include "core/encoding.h"
#include "core/str.h"
#include "css/style.h"
#include "html/dom.h"
#include "html/parser.h"
#include "net/security.h"

namespace brwsr {

std::string_view svg_href(const Node* n) { return trim_view(n->has_attr("href") ? n->attr("href") : n->attr("xlink:href")); }

bool is_svg_file_type(std::string_view content_type) {
    const std::string type = ascii_lower(extract_mime_essence(content_type));
    return type == "image/svg+xml" || type == "text/xml" || type == "application/xml" || type == "application/xhtml+xml";
}

std::shared_ptr<Image> load_svg_file(const uint8_t* data, size_t len, std::string url) {
    std::string_view xml(reinterpret_cast<const char*>(data), len);
    const Encoding encoding = xml_encoding(xml);
    std::string text;
    xml = decode_view(xml, encoding == Encoding::None ? Encoding::Utf8 : encoding, text);
    auto tree = std::make_shared<Document>();
    parse_xml(*tree, tree->root.get(), xml);
    if (tree->get_elements_by_tag("svg").empty()) return nullptr;
    auto doc = std::make_shared<SvgDocument>();
    std::vector<Stylesheet> sheets;
    walk_nodes(tree->root.get(), false, [&](Node* n) {
        if (!n->is_element()) return;
        if (n->tag == "style") sheets.push_back(parse_css(n->text_content()));
        if (n->tag == "use") if (const std::string_view href = svg_href(n); !href.empty() && href[0] != '#') doc->uses[n].href = href;
    });
    compute_styles(*tree, sheets, 300.0f, 150.0f); // leaves the rules in Node::svg_css
    doc->tree = std::move(tree);
    doc->url = std::move(url);
    auto out = std::make_shared<Image>();
    out->width = out->height = 1;
    out->rgba.assign(4, 0);
    out->svg_doc = std::move(doc);
    return out;
}

std::shared_ptr<const Image> svg_file_of(const Node* use, const SvgDocument* in) {
    if (!use->is_element() || use->tag != "use") return nullptr;
    std::shared_ptr<const Image> file = use->media_image;
    if (in) {
        const auto it = in->uses.find(use);
        file = it == in->uses.end() ? nullptr : it->second.file.lock();
    }
    return file && file->svg_doc && file->svg_doc->tree ? file : nullptr;
}

std::shared_ptr<Image> svg_own_page() {
    auto out = std::make_shared<Image>();
    out->svg_doc = std::make_shared<SvgDocument>(); // without a tree
    return out;
}

bool takes_svg_picture(const Node* n) { return n->tag == "image" || n->tag == "feimage"; }

bool is_own_page(const Node* use) { return use->tag == "use" && use->media_image && use->media_image->svg_doc && !use->media_image->svg_doc->tree; }

const Node* svg_file_target(const SvgDocument& file, std::string_view id) {
    if (!id.empty()) return file.tree->get_element_by_id(id);
    const auto svgs = file.tree->get_elements_by_tag("svg");
    return svgs.empty() ? nullptr : svgs[0];
}

} // namespace brwsr
