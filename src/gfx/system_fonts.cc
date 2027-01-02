// The fonts that are installed, to find one for characters that the usual ones do not have
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/system_fonts.h"
#include "core/str.h"
#include "css/style.h"
#include "gfx/font_file.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <memory>
#include <sys/stat.h>

namespace brwsr {

namespace {

struct FileCloser { void operator()(FILE* f) const { std::fclose(f); } };

std::vector<uint8_t> read_at(FILE* f, uint32_t off, size_t len) {
    std::vector<uint8_t> out(len);
    if (std::fseek(f, static_cast<long>(off), SEEK_SET) != 0) return {};
    out.resize(std::fread(out.data(), 1, len, f));
    return out;
}

size_t covered(const SystemFont& f, uint32_t first, uint32_t last) {
    size_t n = 0;
    for (auto r = std::lower_bound(f.ranges.begin(), f.ranges.end(), first, [](const auto& a, uint32_t c) { return a.second < c; });
         r != f.ranges.end() && r->first <= last; ++r)
        n += std::min(r->second, last) - std::max(r->first, first) + 1;
    return n;
}

// Two kinds of names of a name table, those that are plain ASCII
std::vector<std::string> names_of(const std::vector<uint8_t>& table, uint32_t kind, uint32_t other) {
    const FontBytes t{table.data(), table.size()};
    std::vector<std::string> out;
    for (uint32_t i = 0; i < t.u16(2); ++i) {
        const size_t r = 6 + size_t{i} * 12;
        const uint32_t platform = t.u16(r), id = t.u16(r + 6);
        if ((id != kind && id != other) || (platform != 0 && platform != 1 && platform != 3)) continue;
        const FontBytes text = t.sub(size_t{t.u16(4)} + t.u16(r + 10), t.u16(r + 8));
        std::string name;
        const size_t step = platform == 1 ? 1 : 2;
        for (size_t k = 0; k + step <= text.n; k += step) {
            const uint32_t c = step == 1 ? text.u8(k) : text.u16(k);
            if (c < 32 || c > 126) { name.clear(); break; }
            name += static_cast<char>(c);
        }
        name = normalize_font_family_name(name);
        if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(std::move(name));
    }
    return out;
}

void scan(const std::string& dir, int depth, std::vector<std::string>& files) {
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    while (const dirent* e = ::readdir(d)) {
        const std::string name = e->d_name, path = dir + "/" + name;
        if (name.empty() || name[0] == '.') continue;
        const std::string end = name.size() > 4 ? ascii_lower(std::string_view(name).substr(name.size() - 4)) : std::string();
        if (end == ".ttf" || end == ".otf" || end == ".ttc" || end == ".otc") { files.push_back(path); continue; }
        struct stat st{};
        if (depth < 8 && ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) scan(path, depth + 1, files);
    }
    ::closedir(d);
}

} // namespace

bool SystemFont::has(uint32_t cp) const { return covered(*this, cp, cp) != 0; }

void read_system_font(const std::string& path, std::vector<SystemFont>& out) {
    const std::unique_ptr<FILE, FileCloser> file(std::fopen(path.c_str(), "rb"));
    if (!file) return;
    std::vector<uint32_t> dirs{0};
    const std::vector<uint8_t> head = read_at(file.get(), 0, 12);
    const FontBytes h{head.data(), head.size()};
    if (h.u32(0) == 0x74746366u) { // ttcf
        const std::vector<uint8_t> list = read_at(file.get(), 12, std::min(h.u32(8), 1024u) * size_t{4});
        dirs.clear();
        for (size_t i = 0; i + 4 <= list.size(); i += 4) dirs.push_back(FontBytes{list.data(), list.size()}.u32(i));
    }
    uint32_t last_map = 0;
    for (size_t i = 0; i < dirs.size(); ++i) {
        const std::vector<uint8_t> count = read_at(file.get(), dirs[i], 6);
        const std::vector<uint8_t> dir = read_at(file.get(), dirs[i] + 12, FontBytes{count.data(), count.size()}.u16(4) * size_t{16});
        const FontBytes d{dir.data(), dir.size()};
        SystemFont f;
        f.path = path;
        f.index = static_cast<uint32_t>(i);
        bool outlines = false;
        uint32_t map = 0, map_len = 0;
        for (size_t e = 0; e + 16 <= d.n; e += 16) {
            const uint32_t name = d.u32(e), off = d.u32(e + 8), len = d.u32(e + 12);
            if (name == 0x636D6170u) { map = off; map_len = len; }                                           // cmap
            if (name == 0x676C7966u || name == 0x43464620u || name == 0x43464632u) outlines = true;         // glyf, CFF, CFF2
            if (name == 0x43424454u || name == 0x73626978u) f.color = true;                                 // CBDT, sbix
            if (name == 0x66766172u) f.variable = true;                                                     // fvar
            if (name == 0x6E616D65u) {                                                                      // name
                const std::vector<uint8_t> t = read_at(file.get(), off, std::min(len, 1u << 20));
                f.families = names_of(t, 1, 16);
                f.names = names_of(t, 4, 6);
            }
            if (name == 0x4F532F32u) {                                                                      // OS/2
                const std::vector<uint8_t> t = read_at(file.get(), off, 64);
                const FontBytes o{t.data(), t.size()};
                f.weight = static_cast<int>(o.u16(4));
                f.italic = (o.u16(62) & 0x201u) != 0;
            }
            if (name == 0x706F7374u) {                                                                      // post
                const std::vector<uint8_t> t = read_at(file.get(), off, 16);
                f.mono = FontBytes{t.data(), t.size()}.u32(12) != 0;
            }
        }
        if (!map || (!outlines && !f.color)) continue;
        // The fonts of a collection often share their characters
        if (map == last_map) {
            f.ranges = out.back().ranges;
            f.characters = out.back().characters;
        } else {
            f.ranges = cmap_coverage(read_at(file.get(), map, map_len));
            for (const auto& r : f.ranges) f.characters += r.second - r.first + 1;
        }
        if (f.ranges.empty()) continue;
        last_map = map;
        out.push_back(std::move(f));
    }
}

const SystemFont* find_system_font(const std::vector<SystemFont>& fonts, uint32_t cp, int weight, bool italic, bool color) {
    // Fonts made for a script have most of its characters, others only a few
    const uint32_t first = cp & ~0xFFu;
    size_t most = 0;
    std::vector<std::pair<const SystemFont*, size_t>> found;
    for (const SystemFont& f : fonts) {
        if (f.color != color || !f.has(cp)) continue;
        found.emplace_back(&f, covered(f, first, first | 0xFFu));
        most = std::max(most, found.back().second);
    }
    const SystemFont* best = nullptr;
    int best_score = 0;
    for (const auto& [f, n] : found) {
        if (n * 4 < most * 3) continue;
        const int score = (f->mono ? 4000 : 0) + (f->italic != italic ? 2000 : 0) + std::abs(f->weight - weight);
        if (best && (score > best_score || (score == best_score && f->characters <= best->characters))) continue;
        best = f;
        best_score = score;
    }
    return best;
}

FontFamilies font_families(const std::vector<SystemFont>& fonts) {
    FontFamilies out;
    for (const SystemFont& f : fonts) for (const std::string& name : f.families) out[name].push_back(&f);
    // Fonts with the same widths
    static constexpr const char* same[][3] = {
        {"arial", "liberation sans", "arimo"}, {"helvetica", "liberation sans", "arimo"},
        {"times new roman", "liberation serif", "tinos"}, {"times", "liberation serif", "tinos"},
        {"courier new", "liberation mono", "cousine"}, {"courier", "liberation mono", "cousine"},
        {"calibri", "carlito", "carlito"}, {"cambria", "caladea", "caladea"}, {"georgia", "gelasio", "gelasio"}};
    for (const auto& s : same) {
        for (int i = 1; i < 3 && !out.count(s[0]); ++i)
            if (const auto it = out.find(s[i]); it != out.end()) out.emplace(s[0], std::vector<const SystemFont*>(it->second));
    }
    return out;
}

std::vector<std::string> font_dirs(std::string_view conf, const std::string& home, const std::string& data_home, std::string_view data_dirs) {
    std::vector<std::string> out;
    const auto add = [&](std::string dir, const char* in = "") {
        while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
        dir += in;
        if (dir.starts_with("/") && std::find(out.begin(), out.end(), dir) == out.end()) out.push_back(std::move(dir));
    };
    for (const char* dir : {"/usr/share/fonts", "/usr/local/share/fonts"}) add(dir);
    if (!home.empty()) add(home, "/.fonts");
    if (!data_home.empty()) add(data_home, "/fonts");
    else if (!home.empty()) add(home, "/.local/share/fonts");
    for (size_t at = 0; at < data_dirs.size();) {
        const size_t end = std::min(data_dirs.find(':', at), data_dirs.size());
        if (end > at) add(std::string(data_dirs.substr(at, end - at)), "/fonts");
        at = end + 1;
    }
    for (size_t at = 0; (at = conf.find('<', at)) != std::string_view::npos;) {
        const std::string_view rest = conf.substr(at);
        const bool note = rest.starts_with("<!--");
        size_t end = rest.find(note ? "-->" : ">");
        if (end == std::string_view::npos) break;
        at += end;
        if (note || !(rest.starts_with("<dir>") || rest.starts_with("<dir ")) || rest.substr(0, end).find("xdg") != std::string_view::npos) continue;
        const std::string dir(trim_view(rest.substr(end + 1, rest.find('<', end) - end - 1)));
        if (!dir.starts_with("~")) add(dir);
        else if (!home.empty()) add(home + dir.substr(1));
    }
    return out;
}

const std::vector<SystemFont>& system_fonts() {
    static const std::vector<SystemFont>* fonts = nullptr;
    if (fonts) return *fonts;
    std::vector<std::string> dirs, files;
#if defined(_WIN32)
    char windir[MAX_PATH];
    if (const UINT len = GetWindowsDirectoryA(windir, MAX_PATH); len && len < MAX_PATH) dirs.push_back(std::string(windir, len) + "/Fonts");
#elif defined(BRWSR_KRNL)
    dirs = {"/boot/fonts", "/usr/share/fonts"};
#elif defined(__APPLE__)
    dirs = {"/System/Library/Fonts", "/Library/Fonts"};
    if (const char* home = std::getenv("HOME"); home && *home) dirs.push_back(std::string(home) + "/Library/Fonts");
#else
    const auto env = [](const char* name) { const char* v = std::getenv(name); return std::string(v ? v : ""); };
    std::string conf;
    if (const std::unique_ptr<FILE, FileCloser> file(std::fopen("/etc/fonts/fonts.conf", "rb")); file) {
        char part[4096];
        for (size_t n; (n = std::fread(part, 1, sizeof part, file.get())) > 0;) conf.append(part, n);
    }
    dirs = font_dirs(conf, env("HOME"), env("XDG_DATA_HOME"), env("XDG_DATA_DIRS"));
#endif
    for (const std::string& d : dirs) scan(d, 0, files);
    std::sort(files.begin(), files.end()); // the same choice each time
    files.erase(std::unique(files.begin(), files.end()), files.end());
    auto* list = new std::vector<SystemFont>();
    for (const std::string& f : files) read_system_font(f, *list);
    fonts = list;
    return *fonts;
}

} // namespace brwsr
