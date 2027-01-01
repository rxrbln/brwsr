// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace brwsr {

// insert() of libstdc++ moves the old bytes one by one when it has to grow, reserve() with memmove
inline void append_bytes(std::vector<uint8_t>& to, const uint8_t* data, size_t len) {
    if (len > to.capacity() - to.size()) to.reserve(std::max(to.capacity() * 2, to.size() + len));
    to.insert(to.end(), data, data + len);
}

} // namespace brwsr
