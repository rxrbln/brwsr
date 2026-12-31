// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "platform/windows_runtime.h"

#ifdef _WIN32

extern "C" int __cxa_thread_atexit(void (*)(void*), void*, void*) noexcept;
extern "C" void* __dso_handle;

namespace {
void noop_destructor(void*) {}
}

void prime_windows_rivr_tls() {
    // MinGW's POSIX thread runtime runs key destructors in registration order.
    // Register the C++ destructor key before GCC creates the emulated TLS key,
    // so the engine thread destroys its JIT objects before freeing TLS storage.
    __cxa_thread_atexit(noop_destructor, nullptr, &__dso_handle);
}

#endif
