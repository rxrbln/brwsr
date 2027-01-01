// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <string>

struct VmSource {
    std::string text;

    // Fail on ambiguous matches instead of instrumenting the wrong VM path.
    void replace_once(const std::string& from, const std::string& to);
    bool replace_optional(const std::string& from, const std::string& to);
    void replace_all(const std::string& from, const std::string& to);
};

void add_context_hooks(VmSource& js);
