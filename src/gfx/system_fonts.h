// The fonts that are installed, to find one for characters that the usual ones do not have
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

struct SystemFont {
    std::string path;
    uint32_t index = 0; // in a collection
    std::vector<std::string> families; // normalized names
    std::vector<std::string> names;    // full and PostScript name, normalized
    int  weight = 400;
    bool italic = false, mono = false;
    bool color = false;    // has pictures as glyphs
    bool variable = false; // `weight` is only its default
    std::vector<std::pair<uint32_t, uint32_t>> ranges; // characters, sorted
    size_t characters = 0;

    bool has(uint32_t cp) const;
};

// Reads the tables of one file, all fonts of a collection.
void read_system_font(const std::string& path, std::vector<SystemFont>& out);
// The best one for a character, null if there is none. Reads the font folders on the first call, not thread-safe.
const SystemFont* find_system_font(const std::vector<SystemFont>& fonts, uint32_t cp, int weight, bool italic, bool color);
// Where fonts are installed: `conf` is the fonts.conf of fontconfig, the others are $HOME, $XDG_DATA_HOME and $XDG_DATA_DIRS
std::vector<std::string> font_dirs(std::string_view conf, const std::string& home, const std::string& data_home, std::string_view data_dirs);
const std::vector<SystemFont>& system_fonts();
// Fonts of a family name, also under the names of the usual fonts that they replace.
using FontFamilies = std::unordered_map<std::string, std::vector<const SystemFont*>>;
FontFamilies font_families(const std::vector<SystemFont>& fonts);

} // namespace brwsr
