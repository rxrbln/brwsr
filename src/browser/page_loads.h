// What all files of Page that load something need
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "net/http.h"

#include <cstdint>
#include <string_view>

namespace brwsr {

inline constexpr int64_t kInitialLoadTotalBudgetMs = 60000;

int64_t mono_ms();
bool is_url_allowed_from(const Url& initiator, const Url& target);
bool is_tracker_host(std::string_view host); // ads and analytics that the block list names
void apply_crossorigin(RequestPolicy& policy, bool present, std::string_view value);

} // namespace brwsr
