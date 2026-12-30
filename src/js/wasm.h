// Native WebAssembly 1.0 binary parser & stack-machine interpreter (zero external deps, big-endian safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace brwsr {

enum class WasmValType : uint8_t {
    I32 = 0x7F,
    I64 = 0x7E,
    F32 = 0x7D,
    F64 = 0x7C,
};

struct WasmVal {
    WasmValType type = WasmValType::I32;
    union {
        int32_t  i32;
        int64_t  i64;
        float    f32;
        double   f64;
        uint64_t raw;
    } u{0};

    static WasmVal make_i32(int32_t v) { WasmVal r; r.type = WasmValType::I32; r.u.i32 = v; return r; }
    static WasmVal make_i64(int64_t v) { WasmVal r; r.type = WasmValType::I64; r.u.i64 = v; return r; }
    static WasmVal make_f32(float v)   { WasmVal r; r.type = WasmValType::F32; r.u.f32 = v; return r; }
    static WasmVal make_f64(double v)  { WasmVal r; r.type = WasmValType::F64; r.u.f64 = v; return r; }
};

struct WasmFuncType {
    std::vector<WasmValType> params;
    std::vector<WasmValType> results;
};

struct WasmImport {
    std::string module;
    std::string name;
    uint8_t kind = 0; // 0=func, 1=table, 2=mem, 3=global
    uint32_t type_idx = 0;
};

struct WasmExport {
    std::string name;
    uint8_t kind = 0; // 0=func, 1=table, 2=mem, 3=global
    uint32_t index = 0;
};

struct WasmGlobalDef {
    WasmValType type = WasmValType::I32;
    bool mut = false;
    WasmVal init;
};

struct WasmBlockTarget {
    uint32_t else_pc = UINT32_MAX;
    uint32_t end_pc = UINT32_MAX;
};

struct WasmFuncBody {
    uint32_t type_idx = 0;
    std::vector<WasmValType> locals;
    std::vector<uint8_t> code;
    std::unordered_map<uint32_t, WasmBlockTarget> block_targets;
};

struct WasmDataSeg {
    uint32_t offset = 0;
    std::vector<uint8_t> bytes;
};

struct WasmElemSeg {
    uint32_t offset = 0;
    std::vector<uint32_t> func_indices;
};

struct WasmModule {
    std::vector<WasmFuncType> types;
    std::vector<WasmImport> imports;
    std::vector<uint32_t> func_type_indices;
    std::vector<WasmFuncBody> funcs;
    std::vector<WasmGlobalDef> globals;
    std::vector<WasmExport> exports;
    std::vector<WasmDataSeg> data_segs;
    std::vector<WasmElemSeg> elem_segs;
    uint32_t mem_initial_pages = 0;
    uint32_t mem_max_pages = 65536;
    bool has_memory = false;
    uint32_t table_initial = 0;
    int32_t start_func = -1;
};

struct WasmMemory {
    static constexpr size_t kPageSize = 65536;
    static constexpr uint32_t kSpecMaxPages = 65536; // WebAssembly 1.0/2.0 32-bit linear memory spec limit (4 GiB)
    std::vector<uint8_t> data;
    uint32_t max_pages = kSpecMaxPages;

    explicit WasmMemory(uint32_t initial_pages = 0, uint32_t max_p = kSpecMaxPages)
        : data(static_cast<size_t>(initial_pages) * kPageSize, 0), max_pages(max_p) {}

    uint32_t pages() const { return static_cast<uint32_t>(data.size() / kPageSize); }
    int32_t grow(uint32_t delta);
};

using WasmHostFunc = std::function<bool(const std::vector<WasmVal>& args, std::vector<WasmVal>& results)>;

class WasmInstance {
public:
    bool instantiate(std::shared_ptr<WasmModule> mod,
                     const std::unordered_map<std::string, WasmHostFunc>& host_imports = {},
                     std::shared_ptr<WasmMemory> external_mem = nullptr,
                     std::string* out_error = nullptr);

    bool call(const std::string& export_name,
              const std::vector<WasmVal>& args,
              std::vector<WasmVal>& results,
              std::string* out_error = nullptr);

    bool call_func_index(uint32_t func_idx,
                         const std::vector<WasmVal>& args,
                         std::vector<WasmVal>& results,
                         std::string* out_error = nullptr);

    const WasmModule* module() const { return _mod.get(); }
    std::shared_ptr<WasmMemory> memory() const { return _mem; }
    const std::vector<WasmVal>& globals() const { return _globals; }

private:
    bool exec_func(uint32_t func_idx, const std::vector<WasmVal>& args,
                   std::vector<WasmVal>& results, int depth, std::string& err);

    std::shared_ptr<WasmModule> _mod;
    std::shared_ptr<WasmMemory> _mem;
    std::vector<WasmVal> _globals;
    std::vector<uint32_t> _table;
    std::vector<WasmHostFunc> _imported_funcs;
    std::vector<uint32_t> _imported_func_types;
};

// Parse and validate a WebAssembly 1.0 binary module
bool wasm_parse_module(const uint8_t* data, size_t len, WasmModule& out, std::string* out_error = nullptr);
bool wasm_validate(const uint8_t* data, size_t len);

} // namespace brwsr
