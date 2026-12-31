// Native WebAssembly 1.0 binary parser & stack-machine interpreter (zero external deps, big-endian safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/wasm.h"

#include "abi/endian.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace brwsr {

namespace {

// WebAssembly implementation limits to prevent OOM aborts under -fno-exceptions
constexpr uint32_t kMaxWasmTypes        = 1000000u;
constexpr uint32_t kMaxWasmTypeArity    = 1000u;
constexpr uint32_t kMaxWasmImports      = 100000u;
constexpr uint32_t kMaxWasmFuncs        = 1000000u;
constexpr uint32_t kMaxWasmTables       = 100u;
constexpr uint32_t kMaxWasmMemories     = 100u;
constexpr uint32_t kMaxWasmGlobals      = 1000000u;
constexpr uint32_t kMaxWasmExports      = 1000000u;
constexpr uint32_t kMaxWasmElemSegs     = 100000u;
constexpr uint32_t kMaxWasmDataSegs     = 100000u;
constexpr uint32_t kMaxWasmLocals       = 50000u;
constexpr uint32_t kMaxWasmTableElems   = 10000000u;
constexpr uint32_t kMaxWasmBrTable      = 1000000u;
constexpr uint32_t kMaxWasmInitMemPages = 16384u; // 1 GiB cap on initial linear memory
constexpr uint64_t kMaxWasmExecFuel     = 2000000ULL;

struct WasmFuelState {
    uint64_t steps_remaining = kMaxWasmExecFuel;
    uint32_t batch = 0;
    bool active = false;
};

#ifdef BRWSR_KRNL
static WasmFuelState g_wasm_fuel;
#else
static thread_local WasmFuelState g_wasm_fuel;
#endif

struct ScopedWasmFuel {
    WasmFuelState saved;
    bool pushed = false;
    explicit ScopedWasmFuel(int depth) {
        if (depth == 0 || !g_wasm_fuel.active) {
            saved = g_wasm_fuel;
            g_wasm_fuel = WasmFuelState{kMaxWasmExecFuel, 0u, true};
            pushed = true;
        }
    }
    ~ScopedWasmFuel() {
        if (pushed) g_wasm_fuel = saved;
    }
};

struct BinReader {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;

    bool eof() const { return pos >= len; }
    size_t rem() const { return (pos <= len) ? (len - pos) : 0; }

    bool rd_u8(uint8_t& out) {
        if (pos >= len) return false;
        out = data[pos++];
        return true;
    }

    bool rd_bytes(uint8_t* dst, size_t n) {
        if (rem() < n) return false;
        if (n) std::memcpy(dst, data + pos, n);
        pos += n;
        return true;
    }

    bool rd_u32_leb(uint32_t& out) {
        uint32_t res = 0;
        unsigned shift = 0;
        for (int i = 0; i < 5; ++i) {
            uint8_t b = 0;
            if (!rd_u8(b)) return false;
            res |= static_cast<uint32_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) {
                out = res;
                return true;
            }
            shift += 7;
        }
        return false;
    }

    bool rd_i32_leb(int32_t& out) {
        uint32_t res = 0;
        unsigned shift = 0;
        uint8_t b = 0;
        for (int i = 0; i < 5; ++i) {
            if (!rd_u8(b)) return false;
            res |= static_cast<uint32_t>(b & 0x7Fu) << shift;
            shift += 7;
            if ((b & 0x80u) == 0) {
                if (shift < 32 && (b & 0x40u)) res |= (~0u << shift);
                out = static_cast<int32_t>(res);
                return true;
            }
        }
        return false;
    }

    bool rd_i64_leb(int64_t& out) {
        uint64_t res = 0;
        unsigned shift = 0;
        uint8_t b = 0;
        for (int i = 0; i < 10; ++i) {
            if (!rd_u8(b)) return false;
            res |= static_cast<uint64_t>(b & 0x7Fu) << shift;
            shift += 7;
            if ((b & 0x80u) == 0) {
                if (shift < 64 && (b & 0x40u)) res |= (~0ULL << shift);
                out = static_cast<int64_t>(res);
                return true;
            }
        }
        return false;
    }

    bool rd_f32(float& out) {
        uint8_t b[4];
        if (!rd_bytes(b, 4)) return false;
        uint32_t bits = abi::rd_le32(b);
        std::memcpy(&out, &bits, 4);
        return true;
    }

    bool rd_f64(double& out) {
        uint8_t b[8];
        if (!rd_bytes(b, 8)) return false;
        uint64_t bits = abi::rd_le64(b);
        std::memcpy(&out, &bits, 8);
        return true;
    }

    bool rd_str(std::string& out) {
        uint32_t n = 0;
        if (!rd_u32_leb(n) || rem() < n) return false;
        out.assign(reinterpret_cast<const char*>(data + pos), n);
        pos += n;
        return true;
    }

    bool rd_valtype(WasmValType& out) {
        uint8_t b = 0;
        if (!rd_u8(b)) return false;
        if (b != 0x7F && b != 0x7E && b != 0x7D && b != 0x7C) return false;
        out = static_cast<WasmValType>(b);
        return true;
    }

    bool rd_limits(uint32_t& init, uint32_t& max_v) {
        uint8_t flags = 0;
        if (!rd_u8(flags)) return false;
        if (!rd_u32_leb(init)) return false;
        if (flags & 1u) {
            if (!rd_u32_leb(max_v)) return false;
        } else {
            max_v = std::max<uint32_t>(init, WasmMemory::kSpecMaxPages);
        }
        return true;
    }

    bool rd_const_expr(WasmVal& out) {
        uint8_t op = 0;
        if (!rd_u8(op)) return false;
        if (op == 0x41) {
            int32_t v = 0;
            if (!rd_i32_leb(v)) return false;
            out = WasmVal::make_i32(v);
        } else if (op == 0x42) {
            int64_t v = 0;
            if (!rd_i64_leb(v)) return false;
            out = WasmVal::make_i64(v);
        } else if (op == 0x43) {
            float v = 0;
            if (!rd_f32(v)) return false;
            out = WasmVal::make_f32(v);
        } else if (op == 0x44) {
            double v = 0;
            if (!rd_f64(v)) return false;
            out = WasmVal::make_f64(v);
        } else {
            return false;
        }
        uint8_t end_op = 0;
        return rd_u8(end_op) && end_op == 0x0B;
    }
};

// Skip past one instruction's immediate operands (for finding matching else/end)
bool skip_immediates(BinReader& r, uint8_t op) {
    uint32_t u = 0;
    int32_t i32 = 0;
    int64_t i64 = 0;
    float f32 = 0;
    double f64 = 0;
    uint8_t b = 0;
    switch (op) {
        case 0x02: case 0x03: case 0x04: return r.rd_u8(b); // blocktype
        case 0x0C: case 0x0D: case 0x10: return r.rd_u32_leb(u); // br, br_if, call
        case 0x0E: { // br_table
            uint32_t cnt = 0;
            if (!r.rd_u32_leb(cnt) || cnt > kMaxWasmBrTable || cnt >= r.rem()) return false;
            for (uint32_t k = 0; k <= cnt; ++k) if (!r.rd_u32_leb(u)) return false;
            return true;
        }
        case 0x11: return r.rd_u32_leb(u) && r.rd_u8(b); // call_indirect
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: return r.rd_u32_leb(u);
        case 0x3F: case 0x40: return r.rd_u8(b); // memory.size / memory.grow
        case 0x41: return r.rd_i32_leb(i32);
        case 0x42: return r.rd_i64_leb(i64);
        case 0x43: return r.rd_f32(f32);
        case 0x44: return r.rd_f64(f64);
        default:
            if (op >= 0x28 && op <= 0x3E) return r.rd_u32_leb(u) && r.rd_u32_leb(u); // memarg
            return true;
    }
}

// Precompute matching else/end offsets for every structured control block in a single O(N) pass.
void build_block_targets(WasmFuncBody& fb) {
    fb.block_targets.clear();
    struct PendingBlock { uint32_t start_pc; uint32_t else_pc; };
    std::vector<PendingBlock> stack;
    BinReader r{fb.code.data(), fb.code.size(), 0};
    while (!r.eof()) {
        uint8_t op = 0;
        if (!r.rd_u8(op)) break;
        if (op == 0x02 || op == 0x03 || op == 0x04) {
            if (!skip_immediates(r, op)) break;
            stack.push_back({static_cast<uint32_t>(r.pos), UINT32_MAX});
        } else if (op == 0x05) {
            if (!stack.empty() && stack.back().else_pc == UINT32_MAX) {
                stack.back().else_pc = static_cast<uint32_t>(r.pos);
            }
        } else if (op == 0x0B) {
            if (!stack.empty()) {
                const PendingBlock blk = stack.back();
                stack.pop_back();
                fb.block_targets[blk.start_pc] = WasmBlockTarget{blk.else_pc, static_cast<uint32_t>(r.pos)};
            }
        } else {
            if (!skip_immediates(r, op)) break;
        }
    }
}

uint32_t clz32(uint32_t x) { return x ? static_cast<uint32_t>(__builtin_clz(x)) : 32u; }
uint32_t ctz32(uint32_t x) { return x ? static_cast<uint32_t>(__builtin_ctz(x)) : 32u; }
uint32_t popcnt32(uint32_t x) { return static_cast<uint32_t>(__builtin_popcount(x)); }
uint64_t clz64(uint64_t x) { return x ? static_cast<uint64_t>(__builtin_clzll(x)) : 64u; }
uint64_t ctz64(uint64_t x) { return x ? static_cast<uint64_t>(__builtin_ctzll(x)) : 64u; }
uint64_t popcnt64(uint64_t x) { return static_cast<uint64_t>(__builtin_popcountll(x)); }

} // namespace

int32_t WasmMemory::grow(uint32_t delta) {
    uint32_t cur = pages();
    const uint64_t next_pages = static_cast<uint64_t>(cur) + static_cast<uint64_t>(delta);
    if (next_pages > static_cast<uint64_t>(max_pages) || next_pages > static_cast<uint64_t>(kSpecMaxPages)) return -1;
    const uint64_t new_bytes = next_pages * static_cast<uint64_t>(kPageSize);
    if (new_bytes > static_cast<uint64_t>(SIZE_MAX)) return -1;
    data.resize(static_cast<size_t>(new_bytes), 0);
    return static_cast<int32_t>(cur);
}

bool wasm_parse_module(const uint8_t* data, size_t len, WasmModule& out, std::string* out_error) {
    auto fail = [&](const char* msg) {
        if (out_error) *out_error = msg;
        return false;
    };
    if (!data || len < 8) return fail("Wasm binary too short");
    if (data[0] != 0x00 || data[1] != 0x61 || data[2] != 0x73 || data[3] != 0x6D)
        return fail("Invalid Wasm magic");
    if (abi::rd_le32(data + 4) != 1u) return fail("Unsupported Wasm version");

    out = WasmModule{};
    BinReader r{data, len, 8};
    uint8_t prev_sec = 0;

    while (!r.eof()) {
        uint8_t sec_id = 0;
        uint32_t sec_len = 0;
        if (!r.rd_u8(sec_id) || !r.rd_u32_leb(sec_len) || r.rem() < sec_len)
            return fail("Malformed Wasm section header");
        BinReader sr{r.data + r.pos, sec_len, 0};
        r.pos += sec_len;

        if (sec_id == 0) continue; // Custom section
        // Wasm 2.0 spec §5.5.2: DataCount section (id=12) appears between Element (9) and Code (10)
        if (sec_id == 12) {
            if (prev_sec >= 10) return fail("Out-of-order Wasm section");
        } else {
            if (sec_id <= prev_sec) return fail("Out-of-order Wasm section");
            prev_sec = sec_id;
        }

        switch (sec_id) {
            case 1: { // Type section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmTypes || count > sr.rem())
                    return fail("Bad type count");
                out.types.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                    uint8_t form = 0;
                    if (!sr.rd_u8(form) || form != 0x60) return fail("Invalid func type tag");
                    uint32_t np = 0, nr = 0;
                    if (!sr.rd_u32_leb(np) || np > kMaxWasmTypeArity || np > sr.rem())
                        return fail("Bad param count");
                    out.types[i].params.resize(np);
                    for (uint32_t j = 0; j < np; ++j)
                        if (!sr.rd_valtype(out.types[i].params[j])) return fail("Bad param type");
                    if (!sr.rd_u32_leb(nr) || nr > kMaxWasmTypeArity || nr > sr.rem())
                        return fail("Bad result count");
                    out.types[i].results.resize(nr);
                    for (uint32_t j = 0; j < nr; ++j)
                        if (!sr.rd_valtype(out.types[i].results[j])) return fail("Bad result type");
                }
                break;
            }
            case 2: { // Import section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmImports || count > sr.rem())
                    return fail("Bad import count");
                out.imports.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    WasmImport imp;
                    if (!sr.rd_str(imp.module) || !sr.rd_str(imp.name) || !sr.rd_u8(imp.kind))
                        return fail("Bad import entry");
                    if (imp.kind == 0) {
                        if (!sr.rd_u32_leb(imp.type_idx) || imp.type_idx >= out.types.size())
                            return fail("Bad import func type");
                    } else if (imp.kind == 1) {
                        uint8_t et = 0;
                        uint32_t mn = 0, mx = 0;
                        if (!sr.rd_u8(et) || !sr.rd_limits(mn, mx) || mn > kMaxWasmTableElems || mn > mx)
                            return fail("Bad import table");
                    } else if (imp.kind == 2) {
                        uint32_t mn = 0, mx = 0;
                        if (!sr.rd_limits(mn, mx) || mn > WasmMemory::kSpecMaxPages || mn > mx)
                            return fail("Bad import mem");
                        out.has_memory = true;
                        out.mem_initial_pages = mn;
                        out.mem_max_pages = std::min(mx, WasmMemory::kSpecMaxPages);
                    } else if (imp.kind == 3) {
                        WasmValType vt;
                        uint8_t mut = 0;
                        if (!sr.rd_valtype(vt) || !sr.rd_u8(mut)) return fail("Bad import global");
                    } else {
                        return fail("Unknown import kind");
                    }
                    out.imports.push_back(std::move(imp));
                }
                break;
            }
            case 3: { // Function section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmFuncs || count > sr.rem())
                    return fail("Bad func section count");
                out.func_type_indices.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                    if (!sr.rd_u32_leb(out.func_type_indices[i]) ||
                        out.func_type_indices[i] >= out.types.size())
                        return fail("Invalid func type index");
                }
                break;
            }
            case 4: { // Table section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmTables || count > sr.rem())
                    return fail("Bad table count");
                for (uint32_t i = 0; i < count; ++i) {
                    uint8_t elem_type = 0;
                    uint32_t mn = 0, mx = 0;
                    if (!sr.rd_u8(elem_type) || !sr.rd_limits(mn, mx) || mn > kMaxWasmTableElems || mn > mx)
                        return fail("Bad table entry");
                    if (i == 0) out.table_initial = mn;
                }
                break;
            }
            case 5: { // Memory section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmMemories || count > sr.rem())
                    return fail("Bad memory count");
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t mn = 0, mx = 0;
                    if (!sr.rd_limits(mn, mx) || mn > WasmMemory::kSpecMaxPages || mn > mx)
                        return fail("Bad memory limits");
                    if (i == 0) {
                        out.has_memory = true;
                        out.mem_initial_pages = mn;
                        out.mem_max_pages = std::min(mx, WasmMemory::kSpecMaxPages);
                    }
                }
                break;
            }
            case 6: { // Global section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmGlobals || count > sr.rem())
                    return fail("Bad global count");
                out.globals.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    WasmGlobalDef g;
                    uint8_t mut = 0;
                    if (!sr.rd_valtype(g.type) || !sr.rd_u8(mut) || !sr.rd_const_expr(g.init))
                        return fail("Bad global def");
                    g.mut = (mut != 0);
                    out.globals.push_back(g);
                }
                break;
            }
            case 7: { // Export section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmExports || count > sr.rem())
                    return fail("Bad export count");
                out.exports.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    WasmExport ex;
                    if (!sr.rd_str(ex.name) || !sr.rd_u8(ex.kind) || !sr.rd_u32_leb(ex.index))
                        return fail("Bad export entry");
                    out.exports.push_back(std::move(ex));
                }
                break;
            }
            case 8: { // Start section
                uint32_t idx = 0;
                if (!sr.rd_u32_leb(idx)) return fail("Bad start section");
                out.start_func = static_cast<int32_t>(idx);
                break;
            }
            case 9: { // Element section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmElemSegs || count > sr.rem())
                    return fail("Bad element count");
                out.elem_segs.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t tbl = 0, nf = 0;
                    WasmVal off;
                    if (!sr.rd_u32_leb(tbl) || !sr.rd_const_expr(off) || !sr.rd_u32_leb(nf) ||
                        nf > kMaxWasmTableElems || nf > sr.rem())
                        return fail("Bad element segment");
                    WasmElemSeg seg;
                    seg.offset = static_cast<uint32_t>(off.u.i32);
                    seg.func_indices.resize(nf);
                    for (uint32_t j = 0; j < nf; ++j)
                        if (!sr.rd_u32_leb(seg.func_indices[j])) return fail("Bad elem func index");
                    out.elem_segs.push_back(std::move(seg));
                }
                break;
            }
            case 10: { // Code section
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmFuncs || count != out.func_type_indices.size())
                    return fail("Code count mismatch");
                out.funcs.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t body_sz = 0;
                    if (!sr.rd_u32_leb(body_sz) || sr.rem() < body_sz) return fail("Bad code body size");
                    BinReader br{sr.data + sr.pos, body_sz, 0};
                    sr.pos += body_sz;
                    WasmFuncBody& fb = out.funcs[i];
                    fb.type_idx = out.func_type_indices[i];
                    uint32_t ng = 0;
                    if (!br.rd_u32_leb(ng) || ng > kMaxWasmLocals || ng > br.rem())
                        return fail("Bad local decl count");
                    uint32_t total_locals = 0;
                    for (uint32_t g = 0; g < ng; ++g) {
                        uint32_t n = 0;
                        WasmValType vt;
                        if (!br.rd_u32_leb(n) || !br.rd_valtype(vt) || n > kMaxWasmLocals - total_locals)
                            return fail("Bad local decl");
                        total_locals += n;
                        fb.locals.insert(fb.locals.end(), n, vt);
                    }
                    fb.code.assign(br.data + br.pos, br.data + br.len);
                    build_block_targets(fb);
                }
                break;
            }
            case 11: { // Data section (Wasm 1.0 active + Wasm 2.0 passive/multi-memory segments)
                uint32_t count = 0;
                if (!sr.rd_u32_leb(count) || count > kMaxWasmDataSegs || count > sr.rem())
                    return fail("Bad data segment count");
                out.data_segs.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t flags = 0, blen = 0;
                    if (!sr.rd_u32_leb(flags)) return fail("Bad data segment flags");
                    if (flags == 1u) {
                        // Passive segment: no offset expression (loaded via memory.init)
                        if (!sr.rd_u32_leb(blen) || sr.rem() < blen) return fail("Bad passive data segment");
                        sr.pos += blen;
                        continue;
                    }
                    if (flags == 2u) {
                        uint32_t mem_idx = 0;
                        if (!sr.rd_u32_leb(mem_idx)) return fail("Bad data memidx");
                    } else if (flags != 0u) {
                        return fail("Unsupported data segment flags");
                    }
                    WasmVal off;
                    if (!sr.rd_const_expr(off) || !sr.rd_u32_leb(blen) || sr.rem() < blen)
                        return fail("Bad data segment");
                    WasmDataSeg seg;
                    seg.offset = static_cast<uint32_t>(off.u.i32);
                    seg.bytes.assign(sr.data + sr.pos, sr.data + sr.pos + blen);
                    sr.pos += blen;
                    out.data_segs.push_back(std::move(seg));
                }
                break;
            }
            default:
                break;
        }
    }
    return true;
}

bool wasm_validate(const uint8_t* data, size_t len) {
    WasmModule tmp;
    return wasm_parse_module(data, len, tmp, nullptr);
}

bool WasmInstance::instantiate(std::shared_ptr<WasmModule> mod,
                               const std::unordered_map<std::string, WasmHostFunc>& host_imports,
                               std::shared_ptr<WasmMemory> external_mem,
                               std::string* out_error) {
    if (!mod) return false;
    _mod = std::move(mod);
    _imported_funcs.clear();
    _imported_func_types.clear();

    for (const auto& imp : _mod->imports) {
        if (imp.kind == 0) {
            std::string key = imp.module + "." + imp.name;
            auto it = host_imports.find(key);
            if (it == host_imports.end()) {
                if (out_error) *out_error = "Missing Wasm import: " + key;
                return false;
            }
            _imported_funcs.push_back(it->second);
            _imported_func_types.push_back(imp.type_idx);
        }
    }

    if (external_mem) {
        _mem = std::move(external_mem);
    } else if (_mod->has_memory) {
        if (_mod->mem_initial_pages > kMaxWasmInitMemPages ||
            static_cast<uint64_t>(_mod->mem_initial_pages) * static_cast<uint64_t>(WasmMemory::kPageSize) >
                static_cast<uint64_t>(SIZE_MAX)) {
            if (out_error) *out_error = "Wasm initial memory exceeds limit";
            return false;
        }
        _mem = std::make_shared<WasmMemory>(_mod->mem_initial_pages, _mod->mem_max_pages);
    } else {
        _mem = std::make_shared<WasmMemory>(0, 256);
    }

    for (const auto& seg : _mod->data_segs) {
        const uint64_t end = static_cast<uint64_t>(seg.offset) + static_cast<uint64_t>(seg.bytes.size());
        if (end > static_cast<uint64_t>(_mem->data.size())) {
            if (out_error) *out_error = "Wasm data segment out of bounds";
            return false;
        }
        if (!seg.bytes.empty())
            std::memcpy(_mem->data.data() + static_cast<size_t>(seg.offset), seg.bytes.data(), seg.bytes.size());
    }

    _globals.clear();
    for (const auto& g : _mod->globals) _globals.push_back(g.init);

    if (_mod->table_initial > kMaxWasmTableElems) {
        if (out_error) *out_error = "Wasm table exceeds limit";
        return false;
    }
    _table.assign(_mod->table_initial, UINT32_MAX);
    for (const auto& seg : _mod->elem_segs) {
        const uint64_t end = static_cast<uint64_t>(seg.offset) + static_cast<uint64_t>(seg.func_indices.size());
        if (end > static_cast<uint64_t>(_table.size())) {
            if (out_error) *out_error = "Wasm element segment out of bounds";
            return false;
        }
        for (size_t i = 0; i < seg.func_indices.size(); ++i)
            _table[static_cast<size_t>(seg.offset) + i] = seg.func_indices[i];
    }

    if (_mod->start_func >= 0) {
        std::vector<WasmVal> res;
        std::string err;
        if (!exec_func(static_cast<uint32_t>(_mod->start_func), {}, res, 0, err)) {
            if (out_error) *out_error = err;
            return false;
        }
    }
    return true;
}

bool WasmInstance::call(const std::string& export_name,
                        const std::vector<WasmVal>& args,
                        std::vector<WasmVal>& results,
                        std::string* out_error) {
    if (!_mod) return false;
    for (const auto& ex : _mod->exports) {
        if (ex.kind == 0 && ex.name == export_name) {
            return call_func_index(ex.index, args, results, out_error);
        }
    }
    if (out_error) *out_error = "Export not found: " + export_name;
    return false;
}

bool WasmInstance::call_func_index(uint32_t func_idx,
                                   const std::vector<WasmVal>& args,
                                   std::vector<WasmVal>& results,
                                   std::string* out_error) {
    std::string err;
    bool ok = exec_func(func_idx, args, results, 0, err);
    if (!ok && out_error) *out_error = err;
    return ok;
}

bool WasmInstance::exec_func(uint32_t func_idx, const std::vector<WasmVal>& args,
                             std::vector<WasmVal>& results, int depth, std::string& err) {
    if (!_mod) { err = "Wasm instance not initialized"; return false; }
    if (depth > 128) { err = "Wasm call stack overflow"; return false; }

    if (func_idx < _imported_funcs.size()) {
        return _imported_funcs[func_idx](args, results);
    }
    const size_t local_idx = func_idx - _imported_funcs.size();
    if (local_idx >= _mod->funcs.size()) { err = "Invalid Wasm function index"; return false; }

    const WasmFuncBody& fb = _mod->funcs[local_idx];
    const WasmFuncType& ft = _mod->types[fb.type_idx];

    std::vector<WasmVal> locals;
    locals.reserve(ft.params.size() + fb.locals.size());
    for (size_t i = 0; i < ft.params.size(); ++i) {
        if (i < args.size()) locals.push_back(args[i]);
        else { WasmVal z; z.type = ft.params[i]; locals.push_back(z); }
    }
    for (WasmValType vt : fb.locals) {
        WasmVal z; z.type = vt; locals.push_back(z);
    }

    struct Label {
        bool is_loop = false;
        size_t start_pc = 0;
        size_t end_pc = 0;
        size_t stack_height = 0;
        size_t arity = 0;
    };

    std::vector<WasmVal> stack;
    stack.reserve(64);
    std::vector<Label> labels;
    labels.push_back(Label{false, 0, fb.code.size(), 0, ft.results.size()});

    BinReader r{fb.code.data(), fb.code.size(), 0};
    auto pop_checked = [&](WasmVal& out) -> bool {
        if (stack.empty()) { err = "Wasm stack underflow"; return false; }
        out = stack.back();
        stack.pop_back();
        return true;
    };
    auto pop = [&]() -> WasmVal {
        WasmVal v = stack.back();
        stack.pop_back();
        return v;
    };
#define WASM_POP(v) WasmVal v; if (!pop_checked(v)) return false
#define WASM_POP2(a, b) WasmVal b, a; if (!pop_checked(b) || !pop_checked(a)) return false
    auto branch_to = [&](uint32_t rel_depth) -> bool {
        if (rel_depth >= labels.size()) { err = "Invalid branch depth"; return false; }
        const size_t target_idx = labels.size() - 1 - rel_depth;
        const Label lbl = labels[target_idx];
        const size_t keep = lbl.is_loop ? 0 : lbl.arity;
        std::vector<WasmVal> vals;
        if (keep > 0) {
            if (stack.size() < keep) { err = "Stack underflow on branch"; return false; }
            vals.assign(stack.end() - static_cast<ptrdiff_t>(keep), stack.end());
        }
        stack.resize(lbl.stack_height);
        for (const auto& v : vals) stack.push_back(v);
        if (lbl.is_loop) {
            labels.resize(target_idx + 1);
            r.pos = lbl.start_pc;
        } else {
            labels.resize(target_idx);
            r.pos = lbl.end_pc;
        }
        return true;
    };

    auto check_mem = [&](uint32_t offset, uint32_t addr, size_t width, size_t& ea) -> bool {
        uint64_t a = static_cast<uint64_t>(addr) + static_cast<uint64_t>(offset);
        if (!_mem || a + width > _mem->data.size()) {
            err = "Wasm memory access out of bounds";
            return false;
        }
        ea = static_cast<size_t>(a);
        return true;
    };

    ScopedWasmFuel fuel_scope(depth);
    WasmFuelState* fuel = &g_wasm_fuel;

    while (!r.eof()) {
        if ((++fuel->batch & 4095u) == 0u) {
            if (fuel->steps_remaining <= 4096u) {
                err = "Wasm execution step limit exceeded";
                return false;
            }
            fuel->steps_remaining -= 4096u;
        }
        uint8_t op = 0;
        if (!r.rd_u8(op)) break;

        switch (op) {
            case 0x00: err = "Wasm unreachable trap"; return false;
            case 0x01: break; // nop
            case 0x02: case 0x03: case 0x04: { // block / loop / if
                uint8_t bt = 0;
                if (!r.rd_u8(bt)) { err = "Truncated blocktype"; return false; }
                size_t arity = (bt == 0x40) ? 0 : 1;
                auto bit = fb.block_targets.find(static_cast<uint32_t>(r.pos));
                if (bit == fb.block_targets.end()) {
                    err = "Unmatched control block";
                    return false;
                }
                const size_t else_pc = (bit->second.else_pc == UINT32_MAX) ? SIZE_MAX : static_cast<size_t>(bit->second.else_pc);
                const size_t end_pc  = static_cast<size_t>(bit->second.end_pc);
                if (op == 0x04) { // if
                    if (stack.empty()) { err = "Stack underflow on if"; return false; }
                    int32_t cond = pop().u.i32;
                    if (cond != 0) {
                        labels.push_back(Label{false, r.pos, end_pc, stack.size(), arity});
                    } else if (else_pc != SIZE_MAX) {
                        labels.push_back(Label{false, else_pc, end_pc, stack.size(), arity});
                        r.pos = else_pc;
                    } else {
                        r.pos = end_pc;
                    }
                } else {
                    labels.push_back(Label{op == 0x03, r.pos, end_pc, stack.size(), arity});
                }
                break;
            }
            case 0x05: { // else (reached at end of true branch -> jump to end)
                if (labels.empty()) { err = "Unexpected else"; return false; }
                r.pos = labels.back().end_pc;
                labels.pop_back();
                break;
            }
            case 0x0B: { // end
                if (labels.empty()) break;
                labels.pop_back();
                if (labels.empty()) {
                    r.pos = fb.code.size();
                }
                break;
            }
            case 0x0C: { // br
                uint32_t d = 0;
                if (!r.rd_u32_leb(d) || !branch_to(d)) return false;
                break;
            }
            case 0x0D: { // br_if
                uint32_t d = 0;
                if (!r.rd_u32_leb(d) || stack.empty()) { err = "Bad br_if"; return false; }
                if (pop().u.i32 != 0) {
                    if (!branch_to(d)) return false;
                }
                break;
            }
            case 0x0E: { // br_table
                uint32_t cnt = 0;
                if (!r.rd_u32_leb(cnt) || cnt > kMaxWasmBrTable || cnt >= r.rem()) {
                    err = "Invalid br_table count";
                    return false;
                }
                std::vector<uint32_t> tbl(static_cast<size_t>(cnt) + 1u);
                for (uint32_t i = 0; i <= cnt; ++i) if (!r.rd_u32_leb(tbl[i])) return false;
                WASM_POP(iv);
                uint32_t idx = static_cast<uint32_t>(iv.u.i32);
                uint32_t target = (idx < cnt) ? tbl[idx] : tbl[cnt];
                if (!branch_to(target)) return false;
                break;
            }
            case 0x0F: { // return
                r.pos = fb.code.size();
                labels.clear();
                break;
            }
            case 0x10: { // call
                if (fuel->steps_remaining == 0u) { err = "Wasm execution step limit exceeded"; return false; }
                --fuel->steps_remaining;
                uint32_t fidx = 0;
                if (!r.rd_u32_leb(fidx)) return false;
                uint32_t tidx = 0;
                if (fidx < _imported_func_types.size()) {
                    tidx = _imported_func_types[fidx];
                } else {
                    size_t local_idx = fidx - _imported_funcs.size();
                    if (fidx < _imported_funcs.size() || local_idx >= _mod->funcs.size()) {
                        err = "Wasm call function index out of bounds";
                        return false;
                    }
                    tidx = _mod->funcs[local_idx].type_idx;
                }
                if (tidx >= _mod->types.size()) { err = "Wasm call type index out of bounds"; return false; }
                const WasmFuncType& cft = _mod->types[tidx];
                if (stack.size() < cft.params.size()) { err = "Stack underflow on call"; return false; }
                std::vector<WasmVal> cargs(cft.params.size());
                for (size_t i = cft.params.size(); i-- > 0;) cargs[i] = pop();
                std::vector<WasmVal> cres;
                if (!exec_func(fidx, cargs, cres, depth + 1, err)) return false;
                for (const auto& v : cres) stack.push_back(v);
                break;
            }
            case 0x11: { // call_indirect
                if (fuel->steps_remaining == 0u) { err = "Wasm execution step limit exceeded"; return false; }
                --fuel->steps_remaining;
                uint32_t tidx = 0;
                uint8_t tbl = 0;
                if (!r.rd_u32_leb(tidx) || !r.rd_u8(tbl) || tidx >= _mod->types.size()) return false;
                WASM_POP(ev);
                uint32_t eidx = static_cast<uint32_t>(ev.u.i32);
                if (eidx >= _table.size() || _table[eidx] == UINT32_MAX) {
                    err = "Undefined Wasm indirect table entry";
                    return false;
                }
                uint32_t fidx = _table[eidx];
                uint32_t callee_tidx = 0;
                if (fidx < _imported_func_types.size()) {
                    callee_tidx = _imported_func_types[fidx];
                } else {
                    size_t local_idx = fidx - _imported_funcs.size();
                    if (fidx < _imported_funcs.size() || local_idx >= _mod->funcs.size()) {
                        err = "Wasm indirect callee out of bounds";
                        return false;
                    }
                    callee_tidx = _mod->funcs[local_idx].type_idx;
                }
                if (callee_tidx >= _mod->types.size()) return false;
                const WasmFuncType& cft = _mod->types[tidx];
                const WasmFuncType& aft = _mod->types[callee_tidx];
                if (cft.params != aft.params || cft.results != aft.results) {
                    err = "Wasm indirect call type mismatch";
                    return false;
                }
                if (stack.size() < cft.params.size()) return false;
                std::vector<WasmVal> cargs(cft.params.size());
                for (size_t i = cft.params.size(); i-- > 0;) cargs[i] = pop();
                std::vector<WasmVal> cres;
                if (!exec_func(fidx, cargs, cres, depth + 1, err)) return false;
                for (const auto& v : cres) stack.push_back(v);
                break;
            }
            case 0x1A: if (stack.empty()) return false; stack.pop_back(); break; // drop
            case 0x1B: { // select
                if (stack.size() < 3) return false;
                int32_t c = pop().u.i32;
                WasmVal v2 = pop(), v1 = pop();
                stack.push_back(c ? v1 : v2);
                break;
            }
            case 0x20: { uint32_t i = 0; if (!r.rd_u32_leb(i) || i >= locals.size()) return false; stack.push_back(locals[i]); break; }
            case 0x21: { uint32_t i = 0; if (!r.rd_u32_leb(i) || i >= locals.size() || stack.empty()) return false; locals[i] = pop(); break; }
            case 0x22: { uint32_t i = 0; if (!r.rd_u32_leb(i) || i >= locals.size() || stack.empty()) return false; locals[i] = stack.back(); break; }
            case 0x23: { uint32_t i = 0; if (!r.rd_u32_leb(i) || i >= _globals.size()) return false; stack.push_back(_globals[i]); break; }
            case 0x24: { uint32_t i = 0; if (!r.rd_u32_leb(i) || i >= _globals.size() || stack.empty()) return false; _globals[i] = pop(); break; }

            // Memory loads & stores (explicit little-endian via abi::rd_le* / wr_le* for big-endian safety)
            case 0x28: case 0x29: case 0x2A: case 0x2B:
            case 0x2C: case 0x2D: case 0x2E: case 0x2F:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: {
                uint32_t align = 0, off = 0;
                if (!r.rd_u32_leb(align) || !r.rd_u32_leb(off) || stack.empty()) return false;
                uint32_t base = static_cast<uint32_t>(pop().u.i32);
                size_t ea = 0;
                const uint8_t* m = _mem ? _mem->data.data() : nullptr;
                if (op == 0x28) { if (!check_mem(off, base, 4, ea)) return false; stack.push_back(WasmVal::make_i32(static_cast<int32_t>(abi::rd_le32(m + ea)))); }
                else if (op == 0x29) { if (!check_mem(off, base, 8, ea)) return false; stack.push_back(WasmVal::make_i64(static_cast<int64_t>(abi::rd_le64(m + ea)))); }
                else if (op == 0x2A) { if (!check_mem(off, base, 4, ea)) return false; uint32_t u = abi::rd_le32(m + ea); float f; std::memcpy(&f, &u, 4); stack.push_back(WasmVal::make_f32(f)); }
                else if (op == 0x2B) { if (!check_mem(off, base, 8, ea)) return false; uint64_t u = abi::rd_le64(m + ea); double d; std::memcpy(&d, &u, 8); stack.push_back(WasmVal::make_f64(d)); }
                else if (op == 0x2C) { if (!check_mem(off, base, 1, ea)) return false; stack.push_back(WasmVal::make_i32(static_cast<int8_t>(m[ea]))); }
                else if (op == 0x2D) { if (!check_mem(off, base, 1, ea)) return false; stack.push_back(WasmVal::make_i32(m[ea])); }
                else if (op == 0x2E) { if (!check_mem(off, base, 2, ea)) return false; stack.push_back(WasmVal::make_i32(static_cast<int16_t>(abi::rd_le16(m + ea)))); }
                else if (op == 0x2F) { if (!check_mem(off, base, 2, ea)) return false; stack.push_back(WasmVal::make_i32(abi::rd_le16(m + ea))); }
                else if (op == 0x30) { if (!check_mem(off, base, 1, ea)) return false; stack.push_back(WasmVal::make_i64(static_cast<int8_t>(m[ea]))); }
                else if (op == 0x31) { if (!check_mem(off, base, 1, ea)) return false; stack.push_back(WasmVal::make_i64(m[ea])); }
                else if (op == 0x32) { if (!check_mem(off, base, 2, ea)) return false; stack.push_back(WasmVal::make_i64(static_cast<int16_t>(abi::rd_le16(m + ea)))); }
                else if (op == 0x33) { if (!check_mem(off, base, 2, ea)) return false; stack.push_back(WasmVal::make_i64(abi::rd_le16(m + ea))); }
                else if (op == 0x34) { if (!check_mem(off, base, 4, ea)) return false; stack.push_back(WasmVal::make_i64(static_cast<int32_t>(abi::rd_le32(m + ea)))); }
                else if (op == 0x35) { if (!check_mem(off, base, 4, ea)) return false; stack.push_back(WasmVal::make_i64(abi::rd_le32(m + ea))); }
                break;
            }
            case 0x36: case 0x37: case 0x38: case 0x39:
            case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E: {
                uint32_t align = 0, off = 0;
                if (!r.rd_u32_leb(align) || !r.rd_u32_leb(off) || stack.size() < 2) return false;
                WasmVal v = pop();
                uint32_t base = static_cast<uint32_t>(pop().u.i32);
                size_t ea = 0;
                uint8_t* m = _mem ? _mem->data.data() : nullptr;
                if (op == 0x36) { if (!check_mem(off, base, 4, ea)) return false; abi::wr_le32(m + ea, static_cast<uint32_t>(v.u.i32)); }
                else if (op == 0x37) { if (!check_mem(off, base, 8, ea)) return false; abi::wr_le64(m + ea, static_cast<uint64_t>(v.u.i64)); }
                else if (op == 0x38) { if (!check_mem(off, base, 4, ea)) return false; uint32_t u; std::memcpy(&u, &v.u.f32, 4); abi::wr_le32(m + ea, u); }
                else if (op == 0x39) { if (!check_mem(off, base, 8, ea)) return false; uint64_t u; std::memcpy(&u, &v.u.f64, 8); abi::wr_le64(m + ea, u); }
                else if (op == 0x3A) { if (!check_mem(off, base, 1, ea)) return false; m[ea] = static_cast<uint8_t>(v.u.i32); }
                else if (op == 0x3B) { if (!check_mem(off, base, 2, ea)) return false; abi::wr_le16(m + ea, static_cast<uint16_t>(v.u.i32)); }
                else if (op == 0x3C) { if (!check_mem(off, base, 1, ea)) return false; m[ea] = static_cast<uint8_t>(v.u.i64); }
                else if (op == 0x3D) { if (!check_mem(off, base, 2, ea)) return false; abi::wr_le16(m + ea, static_cast<uint16_t>(v.u.i64)); }
                else if (op == 0x3E) { if (!check_mem(off, base, 4, ea)) return false; abi::wr_le32(m + ea, static_cast<uint32_t>(v.u.i64)); }
                break;
            }
            case 0x3F: { uint8_t z = 0; if (!r.rd_u8(z)) return false; stack.push_back(WasmVal::make_i32(_mem ? static_cast<int32_t>(_mem->pages()) : 0)); break; }
            case 0x40: { uint8_t z = 0; if (!r.rd_u8(z) || stack.empty()) return false; int32_t d = pop().u.i32; stack.push_back(WasmVal::make_i32(_mem ? _mem->grow(static_cast<uint32_t>(d)) : -1)); break; }

            // Constants
            case 0x41: { int32_t v = 0; if (!r.rd_i32_leb(v)) return false; stack.push_back(WasmVal::make_i32(v)); break; }
            case 0x42: { int64_t v = 0; if (!r.rd_i64_leb(v)) return false; stack.push_back(WasmVal::make_i64(v)); break; }
            case 0x43: { float v = 0; if (!r.rd_f32(v)) return false; stack.push_back(WasmVal::make_f32(v)); break; }
            case 0x44: { double v = 0; if (!r.rd_f64(v)) return false; stack.push_back(WasmVal::make_f64(v)); break; }

            // i32 comparisons
            case 0x45: { WASM_POP(av); stack.push_back(WasmVal::make_i32(av.u.i32 == 0 ? 1 : 0)); break; }
            case 0x46: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i32 == bv.u.i32)); break; }
            case 0x47: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i32 != bv.u.i32)); break; }
            case 0x48: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i32 < bv.u.i32)); break; }
            case 0x49: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint32_t>(av.u.i32) < static_cast<uint32_t>(bv.u.i32))); break; }
            case 0x4A: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i32 > bv.u.i32)); break; }
            case 0x4B: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint32_t>(av.u.i32) > static_cast<uint32_t>(bv.u.i32))); break; }
            case 0x4C: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i32 <= bv.u.i32)); break; }
            case 0x4D: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint32_t>(av.u.i32) <= static_cast<uint32_t>(bv.u.i32))); break; }
            case 0x4E: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i32 >= bv.u.i32)); break; }
            case 0x4F: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint32_t>(av.u.i32) >= static_cast<uint32_t>(bv.u.i32))); break; }

            // i64 comparisons
            case 0x50: { WASM_POP(av); stack.push_back(WasmVal::make_i32(av.u.i64 == 0 ? 1 : 0)); break; }
            case 0x51: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i64 == bv.u.i64)); break; }
            case 0x52: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i64 != bv.u.i64)); break; }
            case 0x53: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i64 < bv.u.i64)); break; }
            case 0x54: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint64_t>(av.u.i64) < static_cast<uint64_t>(bv.u.i64))); break; }
            case 0x55: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i64 > bv.u.i64)); break; }
            case 0x56: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint64_t>(av.u.i64) > static_cast<uint64_t>(bv.u.i64))); break; }
            case 0x57: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i64 <= bv.u.i64)); break; }
            case 0x58: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint64_t>(av.u.i64) <= static_cast<uint64_t>(bv.u.i64))); break; }
            case 0x59: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.i64 >= bv.u.i64)); break; }
            case 0x5A: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<uint64_t>(av.u.i64) >= static_cast<uint64_t>(bv.u.i64))); break; }

            // f32 / f64 comparisons
            case 0x5B: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f32 == bv.u.f32)); break; }
            case 0x5C: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f32 != bv.u.f32)); break; }
            case 0x5D: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f32 < bv.u.f32)); break; }
            case 0x5E: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f32 > bv.u.f32)); break; }
            case 0x5F: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f32 <= bv.u.f32)); break; }
            case 0x60: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f32 >= bv.u.f32)); break; }
            case 0x61: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f64 == bv.u.f64)); break; }
            case 0x62: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f64 != bv.u.f64)); break; }
            case 0x63: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f64 < bv.u.f64)); break; }
            case 0x64: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f64 > bv.u.f64)); break; }
            case 0x65: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f64 <= bv.u.f64)); break; }
            case 0x66: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(av.u.f64 >= bv.u.f64)); break; }

            // i32 ALU
            case 0x67: { WASM_POP(av); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(clz32(static_cast<uint32_t>(av.u.i32))))); break; }
            case 0x68: { WASM_POP(av); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(ctz32(static_cast<uint32_t>(av.u.i32))))); break; }
            case 0x69: { WASM_POP(av); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(popcnt32(static_cast<uint32_t>(av.u.i32))))); break; }
            case 0x6A: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(av.u.i32) + static_cast<uint32_t>(bv.u.i32)))); break; }
            case 0x6B: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(av.u.i32) - static_cast<uint32_t>(bv.u.i32)))); break; }
            case 0x6C: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(av.u.i32) * static_cast<uint32_t>(bv.u.i32)))); break; }
            case 0x6D: { WASM_POP2(av, bv); int32_t a = av.u.i32, b = bv.u.i32; if (b == 0 || (a == INT32_MIN && b == -1)) { err = "i32.div_s trap"; return false; } stack.push_back(WasmVal::make_i32(a / b)); break; }
            case 0x6E: { WASM_POP2(av, bv); uint32_t a = av.u.i32, b = bv.u.i32; if (b == 0) { err = "i32.div_u trap"; return false; } stack.push_back(WasmVal::make_i32(static_cast<int32_t>(a / b))); break; }
            case 0x6F: { WASM_POP2(av, bv); int32_t a = av.u.i32, b = bv.u.i32; if (b == 0) { err = "i32.rem_s trap"; return false; } stack.push_back(WasmVal::make_i32((a == INT32_MIN && b == -1) ? 0 : (a % b))); break; }
            case 0x70: { WASM_POP2(av, bv); uint32_t a = av.u.i32, b = bv.u.i32; if (b == 0) { err = "i32.rem_u trap"; return false; } stack.push_back(WasmVal::make_i32(static_cast<int32_t>(a % b))); break; }
            case 0x71: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(av.u.i32) & static_cast<uint32_t>(bv.u.i32)))); break; }
            case 0x72: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(av.u.i32) | static_cast<uint32_t>(bv.u.i32)))); break; }
            case 0x73: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(av.u.i32) ^ static_cast<uint32_t>(bv.u.i32)))); break; }
            case 0x74: { WASM_POP2(av, bv); uint32_t b = bv.u.i32 & 31u, a = av.u.i32; stack.push_back(WasmVal::make_i32(static_cast<int32_t>(a << b))); break; }
            case 0x75: { WASM_POP2(av, bv); uint32_t b = bv.u.i32 & 31u; int32_t a = av.u.i32; stack.push_back(WasmVal::make_i32(a >> b)); break; }
            case 0x76: { WASM_POP2(av, bv); uint32_t b = bv.u.i32 & 31u, a = av.u.i32; stack.push_back(WasmVal::make_i32(static_cast<int32_t>(a >> b))); break; }
            case 0x77: { WASM_POP2(av, bv); uint32_t b = bv.u.i32 & 31u, a = av.u.i32; stack.push_back(WasmVal::make_i32(static_cast<int32_t>(b ? ((a << b) | (a >> (32 - b))) : a))); break; }
            case 0x78: { WASM_POP2(av, bv); uint32_t b = bv.u.i32 & 31u, a = av.u.i32; stack.push_back(WasmVal::make_i32(static_cast<int32_t>(b ? ((a >> b) | (a << (32 - b))) : a))); break; }

            // i64 ALU
            case 0x79: { WASM_POP(av); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(clz64(static_cast<uint64_t>(av.u.i64))))); break; }
            case 0x7A: { WASM_POP(av); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(ctz64(static_cast<uint64_t>(av.u.i64))))); break; }
            case 0x7B: { WASM_POP(av); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(popcnt64(static_cast<uint64_t>(av.u.i64))))); break; }
            case 0x7C: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(av.u.i64) + static_cast<uint64_t>(bv.u.i64)))); break; }
            case 0x7D: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(av.u.i64) - static_cast<uint64_t>(bv.u.i64)))); break; }
            case 0x7E: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(av.u.i64) * static_cast<uint64_t>(bv.u.i64)))); break; }
            case 0x7F: { WASM_POP2(av, bv); int64_t a = av.u.i64, b = bv.u.i64; if (b == 0 || (a == INT64_MIN && b == -1)) { err = "i64.div_s trap"; return false; } stack.push_back(WasmVal::make_i64(a / b)); break; }
            case 0x80: { WASM_POP2(av, bv); uint64_t a = av.u.i64, b = bv.u.i64; if (b == 0) { err = "i64.div_u trap"; return false; } stack.push_back(WasmVal::make_i64(static_cast<int64_t>(a / b))); break; }
            case 0x81: { WASM_POP2(av, bv); int64_t a = av.u.i64, b = bv.u.i64; if (b == 0) { err = "i64.rem_s trap"; return false; } stack.push_back(WasmVal::make_i64((a == INT64_MIN && b == -1) ? 0 : (a % b))); break; }
            case 0x82: { WASM_POP2(av, bv); uint64_t a = av.u.i64, b = bv.u.i64; if (b == 0) { err = "i64.rem_u trap"; return false; } stack.push_back(WasmVal::make_i64(static_cast<int64_t>(a % b))); break; }
            case 0x83: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(av.u.i64) & static_cast<uint64_t>(bv.u.i64)))); break; }
            case 0x84: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(av.u.i64) | static_cast<uint64_t>(bv.u.i64)))); break; }
            case 0x85: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(av.u.i64) ^ static_cast<uint64_t>(bv.u.i64)))); break; }
            case 0x86: { WASM_POP2(av, bv); uint64_t b = bv.u.i64 & 63u, a = av.u.i64; stack.push_back(WasmVal::make_i64(static_cast<int64_t>(a << b))); break; }
            case 0x87: { WASM_POP2(av, bv); uint64_t b = bv.u.i64 & 63u; int64_t a = av.u.i64; stack.push_back(WasmVal::make_i64(a >> b)); break; }
            case 0x88: { WASM_POP2(av, bv); uint64_t b = bv.u.i64 & 63u, a = av.u.i64; stack.push_back(WasmVal::make_i64(static_cast<int64_t>(a >> b))); break; }
            case 0x89: { WASM_POP2(av, bv); uint64_t b = bv.u.i64 & 63u, a = av.u.i64; stack.push_back(WasmVal::make_i64(static_cast<int64_t>(b ? ((a << b) | (a >> (64 - b))) : a))); break; }
            case 0x8A: { WASM_POP2(av, bv); uint64_t b = bv.u.i64 & 63u, a = av.u.i64; stack.push_back(WasmVal::make_i64(static_cast<int64_t>(b ? ((a >> b) | (a << (64 - b))) : a))); break; }

            // f32 ALU
            case 0x8B: { WASM_POP(av); stack.push_back(WasmVal::make_f32(std::fabs(av.u.f32))); break; }
            case 0x8C: { WASM_POP(av); stack.push_back(WasmVal::make_f32(-av.u.f32)); break; }
            case 0x8D: { WASM_POP(av); stack.push_back(WasmVal::make_f32(std::ceil(av.u.f32))); break; }
            case 0x8E: { WASM_POP(av); stack.push_back(WasmVal::make_f32(std::floor(av.u.f32))); break; }
            case 0x8F: { WASM_POP(av); stack.push_back(WasmVal::make_f32(std::trunc(av.u.f32))); break; }
            case 0x90: { WASM_POP(av); stack.push_back(WasmVal::make_f32(std::nearbyint(av.u.f32))); break; }
            case 0x91: { WASM_POP(av); stack.push_back(WasmVal::make_f32(std::sqrt(av.u.f32))); break; }
            case 0x92: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f32(av.u.f32 + bv.u.f32)); break; }
            case 0x93: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f32(av.u.f32 - bv.u.f32)); break; }
            case 0x94: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f32(av.u.f32 * bv.u.f32)); break; }
            case 0x95: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f32(av.u.f32 / bv.u.f32)); break; }
            case 0x96: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f32(std::fmin(av.u.f32, bv.u.f32))); break; }
            case 0x97: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f32(std::fmax(av.u.f32, bv.u.f32))); break; }
            case 0x98: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f32(std::copysign(av.u.f32, bv.u.f32))); break; }

            // f64 ALU
            case 0x99: { WASM_POP(av); stack.push_back(WasmVal::make_f64(std::fabs(av.u.f64))); break; }
            case 0x9A: { WASM_POP(av); stack.push_back(WasmVal::make_f64(-av.u.f64)); break; }
            case 0x9B: { WASM_POP(av); stack.push_back(WasmVal::make_f64(std::ceil(av.u.f64))); break; }
            case 0x9C: { WASM_POP(av); stack.push_back(WasmVal::make_f64(std::floor(av.u.f64))); break; }
            case 0x9D: { WASM_POP(av); stack.push_back(WasmVal::make_f64(std::trunc(av.u.f64))); break; }
            case 0x9E: { WASM_POP(av); stack.push_back(WasmVal::make_f64(std::nearbyint(av.u.f64))); break; }
            case 0x9F: { WASM_POP(av); stack.push_back(WasmVal::make_f64(std::sqrt(av.u.f64))); break; }
            case 0xA0: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f64(av.u.f64 + bv.u.f64)); break; }
            case 0xA1: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f64(av.u.f64 - bv.u.f64)); break; }
            case 0xA2: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f64(av.u.f64 * bv.u.f64)); break; }
            case 0xA3: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f64(av.u.f64 / bv.u.f64)); break; }
            case 0xA4: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f64(std::fmin(av.u.f64, bv.u.f64))); break; }
            case 0xA5: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f64(std::fmax(av.u.f64, bv.u.f64))); break; }
            case 0xA6: { WASM_POP2(av, bv); stack.push_back(WasmVal::make_f64(std::copysign(av.u.f64, bv.u.f64))); break; }

            // Conversions & reinterprets (Wasm spec §4.3.3 traps on NaN / out-of-range float truncations)
            case 0xA7: { WASM_POP(av); stack.push_back(WasmVal::make_i32(static_cast<int32_t>(av.u.i64))); break; }
            case 0xA8: { WASM_POP(av); float x = std::trunc(av.u.f32); if (!std::isfinite(x) || x < -2147483648.0f || x >= 2147483648.0f) { err = "i32.trunc_f32_s trap"; return false; } stack.push_back(WasmVal::make_i32(static_cast<int32_t>(x))); break; }
            case 0xA9: { WASM_POP(av); float x = std::trunc(av.u.f32); if (!std::isfinite(x) || x < 0.0f || x >= 4294967296.0f) { err = "i32.trunc_f32_u trap"; return false; } stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(x)))); break; }
            case 0xAA: { WASM_POP(av); double x = std::trunc(av.u.f64); if (!std::isfinite(x) || x < -2147483648.0 || x >= 2147483648.0) { err = "i32.trunc_f64_s trap"; return false; } stack.push_back(WasmVal::make_i32(static_cast<int32_t>(x))); break; }
            case 0xAB: { WASM_POP(av); double x = std::trunc(av.u.f64); if (!std::isfinite(x) || x < 0.0 || x >= 4294967296.0) { err = "i32.trunc_f64_u trap"; return false; } stack.push_back(WasmVal::make_i32(static_cast<int32_t>(static_cast<uint32_t>(x)))); break; }
            case 0xAC: { WASM_POP(av); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(av.u.i32))); break; }
            case 0xAD: { WASM_POP(av); stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint32_t>(av.u.i32)))); break; }
            case 0xAE: { WASM_POP(av); float x = std::trunc(av.u.f32); if (!std::isfinite(x) || x < -9223372036854775808.0f || x >= 9223372036854775808.0f) { err = "i64.trunc_f32_s trap"; return false; } stack.push_back(WasmVal::make_i64(static_cast<int64_t>(x))); break; }
            case 0xAF: { WASM_POP(av); float x = std::trunc(av.u.f32); if (!std::isfinite(x) || x < 0.0f || x >= 18446744073709551616.0f) { err = "i64.trunc_f32_u trap"; return false; } stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(x)))); break; }
            case 0xB0: { WASM_POP(av); double x = std::trunc(av.u.f64); if (!std::isfinite(x) || x < -9223372036854775808.0 || x >= 9223372036854775808.0) { err = "i64.trunc_f64_s trap"; return false; } stack.push_back(WasmVal::make_i64(static_cast<int64_t>(x))); break; }
            case 0xB1: { WASM_POP(av); double x = std::trunc(av.u.f64); if (!std::isfinite(x) || x < 0.0 || x >= 18446744073709551616.0) { err = "i64.trunc_f64_u trap"; return false; } stack.push_back(WasmVal::make_i64(static_cast<int64_t>(static_cast<uint64_t>(x)))); break; }
            case 0xB2: { WASM_POP(av); stack.push_back(WasmVal::make_f32(static_cast<float>(av.u.i32))); break; }
            case 0xB3: { WASM_POP(av); stack.push_back(WasmVal::make_f32(static_cast<float>(static_cast<uint32_t>(av.u.i32)))); break; }
            case 0xB4: { WASM_POP(av); stack.push_back(WasmVal::make_f32(static_cast<float>(av.u.i64))); break; }
            case 0xB5: { WASM_POP(av); stack.push_back(WasmVal::make_f32(static_cast<float>(static_cast<uint64_t>(av.u.i64)))); break; }
            case 0xB6: { WASM_POP(av); stack.push_back(WasmVal::make_f32(static_cast<float>(av.u.f64))); break; }
            case 0xB7: { WASM_POP(av); stack.push_back(WasmVal::make_f64(static_cast<double>(av.u.i32))); break; }
            case 0xB8: { WASM_POP(av); stack.push_back(WasmVal::make_f64(static_cast<double>(static_cast<uint32_t>(av.u.i32)))); break; }
            case 0xB9: { WASM_POP(av); stack.push_back(WasmVal::make_f64(static_cast<double>(av.u.i64))); break; }
            case 0xBA: { WASM_POP(av); stack.push_back(WasmVal::make_f64(static_cast<double>(static_cast<uint64_t>(av.u.i64)))); break; }
            case 0xBB: { WASM_POP(av); stack.push_back(WasmVal::make_f64(static_cast<double>(av.u.f32))); break; }
            case 0xBC: { WASM_POP(av); float f = av.u.f32; int32_t i; std::memcpy(&i, &f, 4); stack.push_back(WasmVal::make_i32(i)); break; }
            case 0xBD: { WASM_POP(av); double d = av.u.f64; int64_t i; std::memcpy(&i, &d, 8); stack.push_back(WasmVal::make_i64(i)); break; }
            case 0xBE: { WASM_POP(av); int32_t i = av.u.i32; float f; std::memcpy(&f, &i, 4); stack.push_back(WasmVal::make_f32(f)); break; }
            case 0xBF: { WASM_POP(av); int64_t i = av.u.i64; double d; std::memcpy(&d, &i, 8); stack.push_back(WasmVal::make_f64(d)); break; }
#undef WASM_POP
#undef WASM_POP2
            default:
                err = "Unsupported Wasm opcode";
                return false;
        }
    }

    results.clear();
    if (ft.results.size() > stack.size()) {
        err = "Missing Wasm return values";
        return false;
    }
    results.assign(stack.end() - static_cast<ptrdiff_t>(ft.results.size()), stack.end());
    return true;
}

} // namespace brwsr
