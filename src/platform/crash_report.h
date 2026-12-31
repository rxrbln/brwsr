// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#ifdef _WIN32
#include "platform/windows_runtime.h"
inline void report_js_error(const char* message, const char* stack, bool fatal) {
    report_windows_js_error(message, stack, fatal);
}
#else
void install_crash_report();
void report_js_error(const char* message, const char* stack, bool fatal);
#endif
