// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

// String literals are also embedded in the navigator and worker scripts.
#ifdef _WIN32
#define BRWSR_DESKTOP_OS "Windows NT 10.0; Win64; x64"
#define BRWSR_NAVIGATOR_PLATFORM "Win32"
#else
#define BRWSR_DESKTOP_OS "X11; Linux x86_64"
#define BRWSR_NAVIGATOR_PLATFORM "Linux x86_64"
#endif
