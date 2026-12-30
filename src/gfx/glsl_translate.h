// GLSL ES 1.00 / 3.00 sanitizer and Desktop GLSL 330 core translator
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

namespace glsl_detail {

inline bool is_ident_start(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalpha(u) || c == '_';
}

inline bool is_ident_char(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '_';
}

inline std::string normalize_source(std::string_view src) {
    // Strip UTF-8 BOM if present
    if (src.size() >= 3 &&
        static_cast<unsigned char>(src[0]) == 0xEF &&
        static_cast<unsigned char>(src[1]) == 0xBB &&
        static_cast<unsigned char>(src[2]) == 0xBF) {
        src.remove_prefix(3);
    }
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\r') {
            out.push_back('\n');
            if (i + 1 < src.size() && src[i + 1] == '\n') ++i;
        } else {
            out.push_back(src[i]);
        }
    }
    return out;
}

enum class TokKind {
    Whitespace,
    Comment,
    Directive,
    Ident,
    Other,
};

struct Token {
    TokKind kind = TokKind::Other;
    std::string_view text;
};

inline std::vector<Token> tokenize(std::string_view s) {
    std::vector<Token> toks;
    toks.reserve(s.size() / 4 + 16);

    size_t i = 0;
    const size_t n = s.size();
    bool at_line_start = true;

    while (i < n) {
        char c = s[i];

        // Horizontal whitespace
        if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
            size_t st = i;
            while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\f' || s[i] == '\v')) ++i;
            toks.push_back({TokKind::Whitespace, s.substr(st, i - st)});
            continue;
        }

        // Newline
        if (c == '\n') {
            toks.push_back({TokKind::Whitespace, s.substr(i, 1)});
            ++i;
            at_line_start = true;
            continue;
        }

        // Preprocessor directive at start of logical line
        if (c == '#' && at_line_start) {
            size_t st = i;
            ++i;
            while (i < n) {
                if (s[i] == '\\' && i + 1 < n && s[i + 1] == '\n') {
                    i += 2;
                    continue;
                }
                if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
                    i += 2;
                    while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
                    if (i + 1 < n) i += 2;
                    continue;
                }
                if (s[i] == '\n') break;
                ++i;
            }
            toks.push_back({TokKind::Directive, s.substr(st, i - st)});
            at_line_start = false;
            continue;
        }

        // Line comment
        if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            size_t st = i;
            i += 2;
            while (i < n && s[i] != '\n') ++i;
            toks.push_back({TokKind::Comment, s.substr(st, i - st)});
            at_line_start = false;
            continue;
        }

        // Block comment
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            size_t st = i;
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
            if (i + 1 < n) i += 2;
            else i = n;
            toks.push_back({TokKind::Comment, s.substr(st, i - st)});
            // Keep at_line_start only if comment had no non-comment before it? Safe to treat false.
            at_line_start = false;
            continue;
        }

        at_line_start = false;

        // Identifier
        if (is_ident_start(c)) {
            size_t st = i;
            ++i;
            while (i < n && is_ident_char(s[i])) ++i;
            toks.push_back({TokKind::Ident, s.substr(st, i - st)});
            continue;
        }

        // Number literal (keep 123u / 1.0e-5 together so identifiers like 'e' aren't split)
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t st = i;
            if (c == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
                i += 2;
                while (i < n && std::isxdigit(static_cast<unsigned char>(s[i]))) ++i;
            } else {
                while (i < n && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
                if (i < n && s[i] == '.') {
                    ++i;
                    while (i < n && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
                }
                if (i < n && (s[i] == 'e' || s[i] == 'E')) {
                    size_t exp_pos = i + 1;
                    if (exp_pos < n && (s[exp_pos] == '+' || s[exp_pos] == '-')) ++exp_pos;
                    if (exp_pos < n && std::isdigit(static_cast<unsigned char>(s[exp_pos]))) {
                        i = exp_pos;
                        while (i < n && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
                    }
                }
            }
            while (i < n && (s[i] == 'u' || s[i] == 'U' || s[i] == 'f' || s[i] == 'F')) ++i;
            toks.push_back({TokKind::Other, s.substr(st, i - st)});
            continue;
        }

        // Single punctuation / operator
        toks.push_back({TokKind::Other, s.substr(i, 1)});
        ++i;
    }

    return toks;
}

inline std::string_view directive_name(std::string_view dir, size_t& after_name) {
    size_t i = 0;
    if (i < dir.size() && dir[i] == '#') ++i;
    while (i < dir.size() && (dir[i] == ' ' || dir[i] == '\t')) ++i;
    size_t st = i;
    while (i < dir.size() && is_ident_char(dir[i])) ++i;
    after_name = i;
    return dir.substr(st, i - st);
}

inline int parse_version_number(std::string_view dir, size_t pos) {
    while (pos < dir.size() && (dir[pos] == ' ' || dir[pos] == '\t')) ++pos;
    int val = 0;
    bool any = false;
    while (pos < dir.size() && std::isdigit(static_cast<unsigned char>(dir[pos]))) {
        val = val * 10 + (dir[pos] - '0');
        any = true;
        ++pos;
    }
    return any ? val : 0;
}

inline bool is_es_only_extension(std::string_view dir, size_t pos) {
    while (pos < dir.size() && (dir[pos] == ' ' || dir[pos] == '\t')) ++pos;
    size_t st = pos;
    while (pos < dir.size() && is_ident_char(dir[pos])) ++pos;
    std::string_view ext = dir.substr(st, pos - st);
    return ext.starts_with("GL_OES_") ||
           ext.starts_with("GL_EXT_") ||
           ext.starts_with("GL_WEBGL_") ||
           ext.starts_with("GL_ANGLE_");
}

inline std::string_view map_ident(std::string_view id, bool is_es3, bool is_vs, bool uses_frag_data) {
    if (id == "gl_FragDepthEXT") return "gl_FragDepth";
    if (is_es3) return id;

    if (id == "attribute") return is_vs ? "in" : id;
    if (id == "varying") return is_vs ? "out" : "in";
    if (id == "texture2D" || id == "textureCube") return "texture";
    if (id == "texture2DProj") return "textureProj";
    if (id == "texture2DLod" || id == "texture2DLodEXT" ||
        id == "textureCubeLod" || id == "textureCubeLodEXT") return "textureLod";
    if (id == "texture2DProjLod" || id == "texture2DProjLodEXT") return "textureProjLod";
    if (id == "texture2DGradEXT" || id == "textureCubeGradEXT") return "textureGrad";
    if (id == "texture2DProjGradEXT") return "textureProjGrad";
    if (!is_vs) {
        if (id == "gl_FragColor") return uses_frag_data ? "_brwsr_fragData[0]" : "_brwsr_fragColor";
        if (id == "gl_FragData") return "_brwsr_fragData";
    }
    return id;
}

inline bool is_precision_qual(std::string_view id) {
    return id == "lowp" || id == "mediump" || id == "highp";
}

inline void scan_define_body(std::string_view dir, size_t pos, bool& uses_frag_color, bool& uses_frag_data) {
    // Skip whitespace, macro name, and optional parameter list (...)
    while (pos < dir.size() && (dir[pos] == ' ' || dir[pos] == '\t')) ++pos;
    while (pos < dir.size() && is_ident_char(dir[pos])) ++pos;
    if (pos < dir.size() && dir[pos] == '(') {
        while (pos < dir.size() && dir[pos] != ')') ++pos;
        if (pos < dir.size()) ++pos;
    }
    auto body_toks = tokenize(dir.substr(pos));
    for (const auto& t : body_toks) {
        if (t.kind == TokKind::Ident) {
            if (t.text == "gl_FragColor") uses_frag_color = true;
            else if (t.text == "gl_FragData") uses_frag_data = true;
        }
    }
}

inline std::string rewrite_define(std::string_view dir, size_t pos, bool is_es3, bool is_vs, bool uses_frag_data) {
    size_t p = pos;
    while (p < dir.size() && (dir[p] == ' ' || dir[p] == '\t')) ++p;
    while (p < dir.size() && is_ident_char(dir[p])) ++p;
    if (p < dir.size() && dir[p] == '(') {
        while (p < dir.size() && dir[p] != ')') ++p;
        if (p < dir.size()) ++p;
    }
    std::string out(dir.substr(0, p));
    auto body_toks = tokenize(dir.substr(p));
    bool after_dot = false;
    for (const auto& t : body_toks) {
        if (t.kind == TokKind::Whitespace || t.kind == TokKind::Comment) {
            out.append(t.text);
        } else if (t.kind == TokKind::Ident) {
            if (!after_dot && is_precision_qual(t.text)) {
                // strip precision qualifier inside macro
            } else if (!after_dot) {
                out.append(map_ident(t.text, is_es3, is_vs, uses_frag_data));
            } else {
                out.append(t.text);
            }
            after_dot = false;
        } else {
            out.append(t.text);
            after_dot = (t.text == ".");
        }
    }
    return out;
}

} // namespace glsl_detail

// Sanitize GLSL ES 1.00 / 3.00 source for native OpenGL ES 3.0 compilers:
// strips UTF-8 BOM, normalizes line endings, ensures #version is on line 1,
// and supplies a default float precision in fragment shaders if omitted.
inline std::string sanitize_glsl_es_source(std::string_view src, bool is_vertex_shader = true) {
    std::string norm = glsl_detail::normalize_source(src);
    // Strip leading blank lines / whitespace before #version so strict ES 3.00 compilers accept it
    size_t i = 0;
    while (i < norm.size() && (norm[i] == ' ' || norm[i] == '\t' || norm[i] == '\n')) ++i;
    if (i < norm.size() && norm[i] == '#') {
        size_t after = 0;
        size_t eol = norm.find('\n', i);
        std::string_view line = (eol == std::string::npos)
            ? std::string_view(norm).substr(i)
            : std::string_view(norm).substr(i, eol - i);
        if (glsl_detail::directive_name(line, after) == "version") {
            norm = norm.substr(i);
        }
    }

    if (is_vertex_shader) return norm;

    // Check if fragment shader already declares a default float precision
    auto toks = glsl_detail::tokenize(norm);
    bool has_float_prec = false;
    for (size_t t = 0; t < toks.size(); ++t) {
        if (toks[t].kind == glsl_detail::TokKind::Ident && toks[t].text == "precision") {
            // Look ahead for "float" before ";"
            for (size_t k = t + 1; k < toks.size(); ++k) {
                if (toks[k].kind == glsl_detail::TokKind::Other && toks[k].text == ";") break;
                if (toks[k].kind == glsl_detail::TokKind::Ident && toks[k].text == "float") {
                    has_float_prec = true;
                    break;
                }
            }
            if (has_float_prec) break;
        }
    }
    if (has_float_prec) return norm;

    // Insert default float precision after #version and any leading #extension lines
    size_t insert_pos = 0;
    size_t pos = 0;
    while (pos < norm.size()) {
        size_t line_start = pos;
        size_t eol = norm.find('\n', pos);
        size_t next_pos = (eol == std::string::npos) ? norm.size() : (eol + 1);
        std::string_view line(norm.data() + line_start, (eol == std::string::npos ? norm.size() : eol) - line_start);
        size_t ws = 0;
        while (ws < line.size() && (line[ws] == ' ' || line[ws] == '\t')) ++ws;
        if (ws == line.size()) {
            insert_pos = next_pos;
            pos = next_pos;
            continue;
        }
        if (line[ws] == '#') {
            size_t after = 0;
            std::string_view dn = glsl_detail::directive_name(line.substr(ws), after);
            if (dn == "version" || dn == "extension") {
                insert_pos = next_pos;
                pos = next_pos;
                continue;
            }
        }
        break;
    }

    const char* prec_block =
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n";
    std::string out;
    out.reserve(norm.size() + 96);
    out.append(norm.data(), insert_pos);
    if (insert_pos > 0 && norm[insert_pos - 1] != '\n') out.push_back('\n');
    out.append(prec_block);
    out.append(norm.data() + insert_pos, norm.size() - insert_pos);
    return out;
}

// Translate GLSL ES 1.00 or GLSL ES 3.00 shader source to Desktop GLSL 330 core.
inline std::string glsl_es_to_desktop_330(std::string_view src, bool is_vertex_shader) {
    std::string norm = glsl_detail::normalize_source(src);
    auto toks = glsl_detail::tokenize(norm);

    bool is_es3 = false;
    bool uses_frag_color = false;
    bool uses_frag_data = false;

    for (const auto& t : toks) {
        if (t.kind == glsl_detail::TokKind::Directive) {
            size_t after = 0;
            std::string_view dn = glsl_detail::directive_name(t.text, after);
            if (dn == "version") {
                if (glsl_detail::parse_version_number(t.text, after) >= 300) is_es3 = true;
            } else if (dn == "define" && !is_vertex_shader) {
                glsl_detail::scan_define_body(t.text, after, uses_frag_color, uses_frag_data);
            }
        } else if (t.kind == glsl_detail::TokKind::Ident && !is_vertex_shader) {
            if (t.text == "gl_FragColor") uses_frag_color = true;
            else if (t.text == "gl_FragData") uses_frag_data = true;
        }
    }

    std::string out;
    out.reserve(norm.size() + 128);
    out += "#version 330 core\n";
    if (!is_es3 && !is_vertex_shader) {
        if (uses_frag_data) {
            out += "out vec4 _brwsr_fragData[4];\n";
        } else if (uses_frag_color) {
            out += "out vec4 _brwsr_fragColor;\n";
        }
    }

    bool after_dot = false;
    for (size_t i = 0; i < toks.size(); ++i) {
        const auto& t = toks[i];
        if (t.kind == glsl_detail::TokKind::Whitespace || t.kind == glsl_detail::TokKind::Comment) {
            out.append(t.text);
            continue;
        }

        if (t.kind == glsl_detail::TokKind::Directive) {
            size_t after = 0;
            std::string_view dn = glsl_detail::directive_name(t.text, after);
            if (dn == "version") {
                // Already emitted #version 330 core
            } else if (dn == "extension" && glsl_detail::is_es_only_extension(t.text, after)) {
                // Strip ES-only extension directives
            } else if (dn == "define") {
                out += glsl_detail::rewrite_define(t.text, after, is_es3, is_vertex_shader, uses_frag_data);
            } else {
                out.append(t.text);
            }
            after_dot = false;
            continue;
        }

        if (t.kind == glsl_detail::TokKind::Ident) {
            if (!after_dot && t.text == "precision") {
                // Skip full precision declaration statement: precision <qual> <type>;
                while (i + 1 < toks.size()) {
                    ++i;
                    if (toks[i].kind == glsl_detail::TokKind::Whitespace && toks[i].text == "\n") {
                        out.push_back('\n');
                    } else if (toks[i].kind == glsl_detail::TokKind::Other && toks[i].text == ";") {
                        break;
                    }
                }
                after_dot = false;
                continue;
            }
            if (!after_dot && glsl_detail::is_precision_qual(t.text)) {
                // Strip standalone lowp / mediump / highp qualifier
                after_dot = false;
                continue;
            }
            if (!after_dot) {
                out.append(glsl_detail::map_ident(t.text, is_es3, is_vertex_shader, uses_frag_data));
            } else {
                out.append(t.text);
            }
            after_dot = false;
            continue;
        }

        out.append(t.text);
        after_dot = (t.text == ".");
    }

    return out;
}

} // namespace brwsr
