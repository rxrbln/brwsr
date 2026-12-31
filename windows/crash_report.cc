// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "platform/windows_runtime.h"
#include <windows.h>

#include <cstdint>
#include <cstdio>

namespace {

wchar_t report_path[MAX_PATH];

LONG WINAPI report_crash(EXCEPTION_POINTERS* exception) {
    if (!exception || !exception->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const auto& record = *exception->ExceptionRecord;
    MEMORY_BASIC_INFORMATION region{};
    wchar_t module[MAX_PATH]{};
    uint64_t offset = 0;
    if (VirtualQuery(record.ExceptionAddress, &region, sizeof(region)) && region.Type == MEM_IMAGE) {
        offset = reinterpret_cast<uintptr_t>(record.ExceptionAddress) -
                 reinterpret_cast<uintptr_t>(region.AllocationBase);
        if (GetModuleFileNameW(static_cast<HMODULE>(region.AllocationBase), module, MAX_PATH) >= MAX_PATH)
            module[0] = L'\0';
    }
    const wchar_t* name = L"(unknown)";
    if (*module) {
        name = module;
        for (const wchar_t* ch = module; *ch; ++ch)
            if (*ch == L'\\' || *ch == L'/') name = ch + 1;
    }
    char module_name[MAX_PATH * 3]{};
    if (!WideCharToMultiByte(CP_UTF8, 0, name, -1, module_name, sizeof(module_name), nullptr, nullptr))
        module_name[0] = '\0';
    char line[sizeof(module_name) + 80];
    int len = std::snprintf(line, sizeof(line), "brwsr exception 0x%08lx in %s at offset 0x%llx\r\n",
                            static_cast<unsigned long>(record.ExceptionCode), module_name,
                            static_cast<unsigned long long>(offset));
    HANDLE file = CreateFileW(report_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written;
        if (len > 0 && len < static_cast<int>(sizeof(line)))
            WriteFile(file, line, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(file);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void install_windows_crash_report() {
    const wchar_t name[] = L"brwsr-crash.log";
    DWORD len = GetTempPathW(MAX_PATH, report_path);
    if (!len || len + sizeof(name) / sizeof(*name) > MAX_PATH) return;
    for (size_t i = 0; i < sizeof(name) / sizeof(*name); ++i)
        report_path[len + i] = name[i];
    SetUnhandledExceptionFilter(report_crash);
}
