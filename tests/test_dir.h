// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <filesystem>
#include <string>
#include <system_error>
#include <unistd.h>

// Directory in the workspace, private to this process and removed on scope exit, so parallel
// test runs neither share files nor see stale results.
struct TestDir {
    std::string path;
    explicit TestDir(const char* name)
        : path("tmp/test_" + std::string(name) + "_" + std::to_string(static_cast<long>(::getpid()))) {
        clear();
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
    }
    ~TestDir() { clear(); }
    TestDir(const TestDir&) = delete;
    TestDir& operator=(const TestDir&) = delete;
    void clear() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};
