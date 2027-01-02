// Fatal signal and embedded JavaScript diagnostics for Linux, macOS and krnl.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "platform/crash_report.h"

#include <atomic>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <string>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__) && !defined(BRWSR_KRNL)
#include <link.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/ucontext.h>
#endif

// Optional context providers must use fixed storage and never block in a signal handler.
#if __has_include("platform/crash_context.h")
#include "platform/crash_context.h"
#else
namespace crash_context {
constexpr char prefix[] = "";
template<class Emit> void dump(uintptr_t, Emit) {}
}
#endif

namespace {
int log_fd = -1;
uintptr_t load_bias;
std::atomic<unsigned> reports{0};

// No stdio, allocator, dynamic loader or symbol lookup in the signal handler.
struct Record {
    char bytes[2048];
    size_t n = 0;

    void text(const char* s) {
        while (n < sizeof(bytes) - 1 && *s) bytes[n++] = *s++;
    }
    void number(uintptr_t v, unsigned base = 10) {
        char buf[3 * sizeof(v) + 1];
        char* p = buf + sizeof(buf);
        *--p = 0;
        do {
            *--p = "0123456789abcdef"[v % base];
            v /= base;
        } while (v);
        text(p);
    }
    void hex(uintptr_t v) {
        text("0x");
        number(v, 16);
    }
    void header() {
        text(crash_context::prefix); text("time="); number(time(nullptr));
        text(" pid="); number(getpid());
#if defined(__linux__) && !defined(BRWSR_KRNL)
        text(" tid="); number(syscall(SYS_gettid));
#endif
    }
    void emit() {
        bytes[n++] = '\n';
        if (log_fd < 0 || write(log_fd, bytes, n) != static_cast<ssize_t>(n))
            (void)write(2, bytes, n);
        n = 0;
    }
};

struct Frame { uintptr_t next, caller; };

bool read_frame(uintptr_t fp, Frame& frame) {
#ifdef BRWSR_KRNL
    // krnl terminates on a nested fault. The fault PC is already on disk.
    frame = *reinterpret_cast<const Frame*>(fp);
    return true;
#elif defined(__linux__)
    // A corrupt frame pointer must not fault again in the handler.
    iovec dst{&frame, sizeof(frame)}, src{reinterpret_cast<void*>(fp), sizeof(frame)};
    return syscall(SYS_process_vm_readv, getpid(), &dst, 1, &src, 1, 0) == sizeof(frame);
#else
    (void)fp;
    (void)frame;
    return false;
#endif
}

void append_callers(Record& out, uintptr_t sp, uintptr_t fp) {
    for (unsigned i = 0; i < 48 && fp && fp >= sp && fp - sp < 8 * 1024 * 1024 &&
                         fp % alignof(Frame) == 0; ++i) {
        Frame frame;
        if (!read_frame(fp, frame) || !frame.caller) break;
        out.text(" caller="); out.hex(frame.caller);
        if (frame.next <= fp) break;
        fp = frame.next;
    }
}

void on_signal(int sig, siginfo_t* info, void* context) {
    Record out;
    out.header();
    out.text(" signal="); out.number(sig);
    if (info && info->si_code > 0 && sig != SIGABRT) {
        out.text(" fault="); out.hex(reinterpret_cast<uintptr_t>(info->si_addr));
    }
    uintptr_t pc = 0, sp = 0, fp = 0;
    if (context) {
#if defined(BRWSR_KRNL) && defined(__x86_64__)
        const auto& regs = static_cast<ucontext_t*>(context)->uc_mcontext;
        pc = regs.gregs[REG_RIP]; sp = regs.gregs[REG_RSP]; fp = regs.gregs[REG_RBP];
#elif defined(__linux__) && !defined(BRWSR_KRNL)
        [[maybe_unused]] const auto& regs = static_cast<ucontext_t*>(context)->uc_mcontext;
#if defined(__x86_64__)
        pc = regs.gregs[REG_RIP]; sp = regs.gregs[REG_RSP]; fp = regs.gregs[REG_RBP];
#elif defined(__i386__)
        pc = regs.gregs[REG_EIP]; sp = regs.gregs[REG_ESP]; fp = regs.gregs[REG_EBP];
#elif defined(__aarch64__)
        pc = regs.pc; sp = regs.sp; fp = regs.regs[29];
#endif
#elif defined(__APPLE__) && defined(__aarch64__)
        const auto* mctx = static_cast<ucontext_t*>(context)->uc_mcontext;
        if (mctx) { pc = mctx->__ss.__pc; sp = mctx->__ss.__sp; fp = mctx->__ss.__fp; }
#elif defined(__APPLE__) && defined(__x86_64__)
        const auto* mctx = static_cast<ucontext_t*>(context)->uc_mcontext;
        if (mctx) { pc = mctx->__ss.__rip; sp = mctx->__ss.__rsp; fp = mctx->__ss.__rbp; }
#endif
    }
    out.text(" bias="); out.hex(load_bias);
    out.text(" pc="); out.hex(pc);
    out.text(" sp="); out.hex(sp);
    out.text(" fp="); out.hex(fp);
#ifdef BRWSR_KRNL
    out.emit();
#endif
    crash_context::dump(pc, [](const char* line) {
        Record r;
        r.text(line);
        r.emit();
    });
    append_callers(out, sp, fp);
    if (out.n) out.emit();
#ifndef BRWSR_KRNL
    // SA_RESETHAND restored SIG_DFL. Preserve signal status and core dumps.
    if (raise(sig) == 0) return;
#endif
    _exit(128 + sig);
}
} // namespace

void install_crash_report() {
    const char* path = std::getenv("BRWSR_CRASH_LOG");
    std::string fallback;
    if (!path) {
        const char* home = std::getenv("HOME");
        if (home && *home) fallback = std::string(home) + "/.brwsr-crash.log";
#ifdef BRWSR_KRNL
        else fallback = "/tmp/brwsr-crash.log";
#endif
        path = fallback.c_str();
    } else if (!*path) return;

    if (*path) {
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd >= 0) {
            struct stat st{};
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) log_fd = fd;
            else close(fd);
        }
    }
#if defined(__linux__) && !defined(BRWSR_KRNL)
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void*) {
        load_bias = info->dlpi_addr;
        return 1;
    }, nullptr);
#elif defined(__APPLE__)
    load_bias = static_cast<uintptr_t>(_dyld_get_image_vmaddr_slide(0));
#endif
#ifndef BRWSR_KRNL
    alignas(16) static char stack[65536];
    stack_t alt{};
    alt.ss_sp = stack;
    alt.ss_size = sizeof(stack);
    stack_t current{};
    if (sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE))
        sigaltstack(&alt, nullptr);
#endif
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) {
        struct sigaction old{};
        if (sigaction(sig, nullptr, &old) == 0 && old.sa_handler == SIG_DFL)
            sigaction(sig, &action, nullptr);
    }
}

void report_js_error(const char* message, const char* stack, bool fatal) {
    if (log_fd < 0 || (!fatal && reports.fetch_add(1) >= 100)) return;
    Record header;
    header.header();
    if (fatal) {
        header.text(" bias="); header.hex(load_bias);
#if __has_builtin(__builtin_frame_address)
        uintptr_t fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
        append_callers(header, fp, fp);
#endif
    }
    header.text(fatal ? " fatal-js " : " js ");
    std::string record(header.bytes, header.n);
    record.append(message, strnlen(message, 4096));
    record += '\n';
    record.append(stack, strnlen(stack, 65536));
    record += '\n';
    crash_context::dump(0, [&](const char* line) {
        record += line;
        record += '\n';
    });
    (void)write(log_fd, record.data(), record.size());
}
