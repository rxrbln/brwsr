// Standalone process. Never run the deliberate fault inside the test runner.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "platform/crash_report.h"
#include <stdint.h>
#include <stdlib.h>

[[gnu::noinline]] static int fault(volatile int* p) {
    return *p;
}

#ifdef BRWSR_KRNL
extern "C"
#endif
int main(int argc, char** argv) {
    install_crash_report();
    for (int i = 0; i < 101; ++i) report_js_error("probe", "first\nsecond\nthird", false);
    report_js_error("last", "fatal frame", true);
    return fault(reinterpret_cast<volatile int*>(argc > 1 ? strtoul(argv[1], nullptr, 0) : 0)) + 1;
}
