// How much memory the system has left
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/memory_profile.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace brwsr {

MemoryState memory_state() {
    struct Entry {
        std::string_view name;
        uint64_t unit;
        uint64_t MemoryState::* value;
    };
    static constexpr Entry kEntries[] = { // of Linux, and of krnl
        {"MemTotal:", 1024, &MemoryState::total}, {"MemAvailable:", 1024, &MemoryState::available},
        {"total_pages=", 4096, &MemoryState::total}, {"free_pages=", 4096, &MemoryState::available},
    };
    MemoryState now;
    FILE* const f = std::fopen("/proc/meminfo", "r");
    if (!f) return now;
    std::string text;
    char part[1024];
    while (const size_t n = std::fread(part, 1, sizeof(part), f)) text.append(part, n);
    std::fclose(f);
    for (const Entry& e : kEntries)
        if (const size_t at = text.find(e.name); at != std::string::npos) now.*e.value = std::strtoull(text.c_str() + at + e.name.size(), nullptr, 10) * e.unit;
    return now;
}

void return_free_memory() {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

} // namespace brwsr
