// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstddef>
#include <cstdint>

#if defined(__linux__) && !defined(BRWSR_KRNL)
#include <pthread.h>
#endif

namespace brwsr {

// Address range of the current thread's stack.
struct StackRange {
    uintptr_t low = 0;
    size_t size = 0;
};

inline StackRange thread_stack_range() {
    StackRange r;
#if defined(__linux__) && !defined(BRWSR_KRNL)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* addr = nullptr;
        size_t size = 0;
        if (pthread_attr_getstack(&attr, &addr, &size) == 0) r = {reinterpret_cast<uintptr_t>(addr), size};
        pthread_attr_destroy(&attr);
    }
#endif
    if (r.size == 0) {
        // krnl reserves 8 MiB for the only thread, which is close to its top at the first call
        r.size = size_t{8} << 20;
#ifdef __rivr__
        volatile char stack_probe;
        const uintptr_t here = reinterpret_cast<uintptr_t>(&stack_probe);
#else
        const uintptr_t here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
        r.low = here > r.size ? here - r.size : 0;
    }
    return r;
}

// True when recursion that follows page content must stop: an eighth of the stack stays free
// for what the last level calls. Sanitizer frames are larger, the share is the same.
inline bool stack_low() {
    static thread_local const StackRange range = thread_stack_range();
#ifdef __rivr__
    volatile char stack_probe;
    const uintptr_t here = reinterpret_cast<uintptr_t>(&stack_probe);
#else
    const uintptr_t here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
    return here < range.low + range.size / 8;
}

} // namespace brwsr
