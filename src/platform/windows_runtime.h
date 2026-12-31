// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#ifdef _WIN32
void prime_windows_rivr_tls();
void install_windows_crash_report();
void report_windows_js_error(const char* message, const char* stack, bool fatal);
#endif
