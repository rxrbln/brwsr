// How the answer to a request of a script arrives in parts
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

namespace brwsr {

// A request in parts gets a Head, any number of Data and an End, or a Whole if all of it was there at once; the others
// get a Whole. The End also has the data that was not taken before; with an error what came is not complete.
enum class FetchPart : uint8_t { Whole, Head, Data, End };
// Which data its owner takes: none yet, those of the next part, all that come, all together with the End
enum class FetchWant : uint8_t { None, Next, Each, Rest };

} // namespace brwsr
