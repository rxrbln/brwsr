// SPDX-License-Identifier: GPL-2.0-only
#include "core/url.h"
#include "html/parser.h"

#include <algorithm>
#include <iostream>
#include <iterator>

namespace brwsr {
void tokenize_for_test(std::string_view html);

// Hex fields preserve NULs, newlines and invalid UTF-8 in tokenizer output.
static void field(std::string_view value) {
    static constexpr char hex[] = "0123456789abcdef";
    std::cout << '\t';
    for (unsigned char c : value) std::cout << hex[c >> 4] << hex[c & 15];
}

void record_doctype(const std::string& name, const std::string* pub,
                    const std::string* sys, bool force_quirks) {
    std::cout << "DOCTYPE";
    field(name);
    if (pub) field(*pub); else std::cout << "\t-";
    if (sys) field(*sys); else std::cout << "\t-";
    std::cout << (force_quirks ? "\t0\n" : "\t1\n");
}

void record_token(std::string_view kind, std::string_view data, const Node* elem, bool closed) {
    std::cout << kind;
    field(data);
    if (elem) {
        std::cout << (closed ? "\t1" : "\t0");
        for (const auto& [key, value] : elem->attrs) {
            field(key);
            field(value);
        }
    }
    std::cout << '\n';
}

static void dump_children(const Node& parent, const std::string& prefix) {
    for (const auto& child : parent.children) {
        std::cout << prefix;
        if (child->is_text()) {
            std::cout << '"' << child->text << "\"\n";
        } else if (child->type == NodeType::DocumentType) {
            std::cout << "<!DOCTYPE " << child->tag;
            if (!child->public_id().empty() || !child->system_id().empty())
                std::cout << " \"" << child->public_id() << "\" \"" << child->system_id() << '"';
            std::cout << ">\n";
        } else if (child->type == NodeType::Comment) {
            std::cout << "<!-- " << child->text << " -->\n";
        } else {
            std::cout << (child->ns == Node::Ns::Svg ? "<svg " : child->ns == Node::Ns::MathMl ? "<math " : "<") << child->tag << ">\n";
            auto attrs = child->attrs;
            std::sort(attrs.begin(), attrs.end());
            for (const auto& [key, value] : attrs)
                std::cout << prefix << "  " << key << "=\"" << value << "\"\n";
            dump_children(*child, prefix + "  ");
            if (child->template_content) {
                std::cout << prefix << "  content\n";
                dump_children(*child->template_content, prefix + "    ");
            }
        }
    }
}
} // namespace brwsr

int main(int argc, char** argv) {
    using namespace brwsr;
    if (argc < 2) return 2;
    std::string_view mode = argv[1];
    std::string input(std::istreambuf_iterator<char>(std::cin), {});
    if (mode == "url") {
        Url u = argc == 3 ? Url::resolve(Url::parse(argv[2]), input) : Url::parse(input);
        if (u.valid) {
            field(u.str());
            field(u.origin());
        }
    } else if (mode == "tokenizer") {
        tokenize_for_test(input);
    } else if (mode == "tree" && argc == 3) {
        Document doc;
        const std::string_view name = argv[2];
        const size_t space = name.find(' '); // "svg desc", "math mi"
        auto context = doc.create_element(name.substr(space == std::string_view::npos ? 0 : space + 1));
        if (space != std::string_view::npos) context->ns = name.starts_with("svg") ? Node::Ns::Svg : Node::Ns::MathMl;
        parse_html_fragment(doc, context.get(), input);
        dump_children(*context, "| ");
    } else if (mode == "tree") {
        dump_children(*parse_html(input)->root, "| ");
    } else {
        return 2;
    }
}
