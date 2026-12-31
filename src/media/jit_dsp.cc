// rivr SSA/SIMD JIT-compiled media DSP kernels registered into krnl/lib/media::dsp_ops()
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/jit_dsp.h"
#include "media/jit.h"

#if defined(BRWSR_HAS_RIVR_JS) && !defined(BRWSR_NO_NATIVE_JIT)

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

#include "codegen/jit.h"
#include "codegen/obj.h"
#include "codegen/target.h"
#include "comp/compile.h"
#include "comp/ir.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <memory>

namespace brwsr {

namespace {

// Helper to wire CFG edges cleanly when building rivr SSA IR
void connect(Block* from, Block* to) {
    from->succs.push(to);
    to->preds.push(from);
}

Inst* emit_load(IRFunc* f, Block* bb, Inst* addr, u8 bytes, bool is_signed, u8 ty = IT_W) {
    Inst* l = f->emitEnd(bb, Op::Load, ty, IRFunc::zeroLoc, addr);
    l->size = bytes;
    l->sign = is_signed;
    return l;
}

Inst* emit_store(IRFunc* f, Block* bb, Inst* addr, Inst* val, u8 bytes) {
    Inst* s = f->emitEnd(bb, Op::Store, IT_VOID, IRFunc::zeroLoc, addr, val);
    s->size = bytes;
    return s;
}

Inst* emit_clamp_u8(IRFunc* f, Block* bb, Inst* v, Inst* c0, Inst* c255) {
    Inst* hi = f->emitEnd(bb, Op::SMax, IT_W, IRFunc::zeroLoc, v, c0);
    return f->emitEnd(bb, Op::SMin, IT_W, IRFunc::zeroLoc, hi, c255);
}

Inst* emit_zext32(IRFunc* f, Block* bb, Inst* v, u32 word_bits) {
    if (word_bits <= 32) return v;
    Inst* e = f->emitEnd(bb, Op::ZExt, IT_W, IRFunc::zeroLoc, v);
    e->imm = 32;
    return e;
}

Inst* emit_sext32(IRFunc* f, Block* bb, Inst* v, u32 word_bits) {
    if (word_bits <= 32) return v;
    Inst* e = f->emitEnd(bb, Op::SExt, IT_W, IRFunc::zeroLoc, v);
    e->imm = 32;
    return e;
}

// Kernel 1: void media_jit_mc_bilinear_row(u8* dst, const u8* s0, const u8* s1, u32 width, i32 fx, i32 fy)
IRFunc* build_mc_bilinear_ir(IRModule& M, u32 word_bits) {
    IRFunc* f = M.A.make<IRFunc>();
    f->name = strtab.intern("media_jit_mc_bilinear_row");
    f->index = M.funcs.n;
    f->exported = true;
    f->cConv = true;
    f->nparams = 6;
    for (int i = 0; i < 6; ++i) f->paramTy.push(IT_W);
    M.funcs.push(f);

    Block* entry = f->newBlock(nullptr);
    Block* hdr   = f->newBlock(nullptr);
    Block* body  = f->newBlock(nullptr);
    Block* exit  = f->newBlock(nullptr);

    Inst* p_dst = f->emitEnd(entry, Op::Arg, IT_W); p_dst->imm = 0; p_dst->tc = 2;
    Inst* p_s0  = f->emitEnd(entry, Op::Arg, IT_W); p_s0->imm = 1;  p_s0->tc = 2;
    Inst* p_s1  = f->emitEnd(entry, Op::Arg, IT_W); p_s1->imm = 2;  p_s1->tc = 2;
    Inst* p_w   = f->emitEnd(entry, Op::Arg, IT_W); p_w->imm = 3;
    Inst* p_fx  = f->emitEnd(entry, Op::Arg, IT_W); p_fx->imm = 4;
    Inst* p_fy  = f->emitEnd(entry, Op::Arg, IT_W); p_fy->imm = 5;

    Inst* c0   = f->emitConstEnd(entry, 0);
    Inst* c1   = f->emitConstEnd(entry, 1);
    Inst* c8   = f->emitConstEnd(entry, 8);
    Inst* c16  = f->emitConstEnd(entry, 16);
    Inst* c128 = f->emitConstEnd(entry, 128);
    Inst* w_u  = emit_zext32(f, entry, p_w, word_bits);
    Inst* fx   = emit_sext32(f, entry, p_fx, word_bits);
    Inst* fy   = emit_sext32(f, entry, p_fy, word_bits);
    Inst* ifx  = f->emitEnd(entry, Op::Sub, IT_W, IRFunc::zeroLoc, c16, fx);
    Inst* ify  = f->emitEnd(entry, Op::Sub, IT_W, IRFunc::zeroLoc, c16, fy);
    Inst* w00  = f->emitEnd(entry, Op::Mul, IT_W, IRFunc::zeroLoc, ifx, ify);
    Inst* w01  = f->emitEnd(entry, Op::Mul, IT_W, IRFunc::zeroLoc, fx, ify);
    Inst* w10  = f->emitEnd(entry, Op::Mul, IT_W, IRFunc::zeroLoc, ifx, fy);
    Inst* w11  = f->emitEnd(entry, Op::Mul, IT_W, IRFunc::zeroLoc, fx, fy);
    Inst* br0  = f->emitEnd(entry, Op::Br, IT_VOID); br0->tgt[0] = hdr;
    connect(entry, hdr);

    Inst* phi_x = f->emitEnd(hdr, Op::Phi, IT_W);
    Inst* cmp   = f->emitEnd(hdr, Op::LtU, IT_W, IRFunc::zeroLoc, phi_x, w_u);
    Inst* cbr   = f->emitEnd(hdr, Op::CondBr, IT_VOID, IRFunc::zeroLoc, cmp);
    cbr->tgt[0] = body; cbr->tgt[1] = exit;
    connect(hdr, body);
    connect(hdr, exit);

    Inst* x1   = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, phi_x, c1);
    Inst* a00  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_s0, phi_x);
    Inst* a01  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_s0, x1);
    Inst* a10  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_s1, phi_x);
    Inst* a11  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_s1, x1);
    Inst* v00  = emit_load(f, body, a00, 1, false);
    Inst* v01  = emit_load(f, body, a01, 1, false);
    Inst* v10  = emit_load(f, body, a10, 1, false);
    Inst* v11  = emit_load(f, body, a11, 1, false);
    Inst* t0   = f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, w00, v00);
    Inst* t1   = f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, w01, v01);
    Inst* t2   = f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, w10, v10);
    Inst* t3   = f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, w11, v11);
    Inst* s01  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, t0, t1);
    Inst* s23  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, t2, t3);
    Inst* sum  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, s01, s23);
    Inst* rnd  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, sum, c128);
    Inst* pix  = f->emitEnd(body, Op::ShrA, IT_W, IRFunc::zeroLoc, rnd, c8);
    Inst* adst = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_dst, phi_x);
    emit_store(f, body, adst, pix, 1);
    Inst* br1  = f->emitEnd(body, Op::Br, IT_VOID); br1->tgt[0] = hdr;
    connect(body, hdr);

    phi_x->args.push(c0);
    phi_x->args.push(x1);
    c0->users.push(phi_x);
    x1->users.push(phi_x);

    f->emitEnd(exit, Op::Ret, IT_VOID);
    return f;
}

// Kernel 2: void media_jit_window_overlap_add(float* out, const float* cur, const float* prev, const float* win, u32 n)
IRFunc* build_overlap_add_ir(IRModule& M, u32 word_bits) {
    IRFunc* f = M.A.make<IRFunc>();
    f->name = strtab.intern("media_jit_window_overlap_add");
    f->index = M.funcs.n;
    f->exported = true;
    f->cConv = true;
    f->nparams = 5;
    for (int i = 0; i < 5; ++i) f->paramTy.push(IT_W);
    M.funcs.push(f);

    Block* entry = f->newBlock(nullptr);
    Block* hdr   = f->newBlock(nullptr);
    Block* body  = f->newBlock(nullptr);
    Block* exit  = f->newBlock(nullptr);

    Inst* p_out  = f->emitEnd(entry, Op::Arg, IT_W); p_out->imm = 0;  p_out->tc = 2;
    Inst* p_cur  = f->emitEnd(entry, Op::Arg, IT_W); p_cur->imm = 1;  p_cur->tc = 2;
    Inst* p_prev = f->emitEnd(entry, Op::Arg, IT_W); p_prev->imm = 2; p_prev->tc = 2;
    Inst* p_win  = f->emitEnd(entry, Op::Arg, IT_W); p_win->imm = 3;  p_win->tc = 2;
    Inst* p_n    = f->emitEnd(entry, Op::Arg, IT_W); p_n->imm = 4;

    Inst* c0   = f->emitConstEnd(entry, 0);
    Inst* c1   = f->emitConstEnd(entry, 1);
    Inst* c2   = f->emitConstEnd(entry, 2);
    Inst* n_u  = emit_zext32(f, entry, p_n, word_bits);
    Inst* n_by = f->emitEnd(entry, Op::Shl, IT_W, IRFunc::zeroLoc, n_u, c2);
    Inst* win2 = f->emitEnd(entry, Op::Add, IT_W, IRFunc::zeroLoc, p_win, n_by);
    Inst* br0  = f->emitEnd(entry, Op::Br, IT_VOID); br0->tgt[0] = hdr;
    connect(entry, hdr);

    Inst* phi_i = f->emitEnd(hdr, Op::Phi, IT_W);
    Inst* cmp   = f->emitEnd(hdr, Op::LtU, IT_W, IRFunc::zeroLoc, phi_i, n_u);
    Inst* cbr   = f->emitEnd(hdr, Op::CondBr, IT_VOID, IRFunc::zeroLoc, cmp);
    cbr->tgt[0] = body; cbr->tgt[1] = exit;
    connect(hdr, body);
    connect(hdr, exit);

    Inst* off   = f->emitEnd(body, Op::Shl, IT_W, IRFunc::zeroLoc, phi_i, c2);
    Inst* acur  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_cur, off);
    Inst* aprev = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_prev, off);
    Inst* aw1   = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_win, off);
    Inst* aw2   = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, win2, off);
    Inst* aout  = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_out, off);
    Inst* vcur  = emit_load(f, body, acur, 4, false, IT_F32);
    Inst* vprev = emit_load(f, body, aprev, 4, false, IT_F32);
    Inst* vw1   = emit_load(f, body, aw1, 4, false, IT_F32);
    Inst* vw2   = emit_load(f, body, aw2, 4, false, IT_F32);
    Inst* m1    = f->emitEnd(body, Op::FMul, IT_F32, IRFunc::zeroLoc, vcur, vw1);
    Inst* m2    = f->emitEnd(body, Op::FMul, IT_F32, IRFunc::zeroLoc, vprev, vw2);
    Inst* res   = f->emitEnd(body, Op::FAdd, IT_F32, IRFunc::zeroLoc, m1, m2);
    emit_store(f, body, aout, res, 4);
    Inst* inext = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, phi_i, c1);
    Inst* br1   = f->emitEnd(body, Op::Br, IT_VOID); br1->tgt[0] = hdr;
    connect(body, hdr);

    phi_i->args.push(c0);
    phi_i->args.push(inext);
    c0->users.push(phi_i);
    inext->users.push(phi_i);

    f->emitEnd(exit, Op::Ret, IT_VOID);
    return f;
}

// Kernel 3: void media_jit_yuv420p_row_bt601(const u8* y, const u8* u, const u8* v, u8* rgba, u32 width)
// (also parameterized by coefficients for BT.709!)
IRFunc* build_yuv420p_row_ir(IRModule& M, u32 word_bits, const char* fn_name, int c_rv, int c_gu, int c_gv, int c_bu) {
    IRFunc* f = M.A.make<IRFunc>();
    f->name = strtab.intern(fn_name);
    f->index = M.funcs.n;
    f->exported = true;
    f->cConv = true;
    f->nparams = 5;
    for (int i = 0; i < 5; ++i) f->paramTy.push(IT_W);
    M.funcs.push(f);

    Block* entry = f->newBlock(nullptr);
    Block* hdr   = f->newBlock(nullptr);
    Block* body  = f->newBlock(nullptr);
    Block* exit  = f->newBlock(nullptr);

    Inst* p_y   = f->emitEnd(entry, Op::Arg, IT_W); p_y->imm = 0;   p_y->tc = 2;
    Inst* p_u   = f->emitEnd(entry, Op::Arg, IT_W); p_u->imm = 1;   p_u->tc = 2;
    Inst* p_v   = f->emitEnd(entry, Op::Arg, IT_W); p_v->imm = 2;   p_v->tc = 2;
    Inst* p_out = f->emitEnd(entry, Op::Arg, IT_W); p_out->imm = 3; p_out->tc = 2;
    Inst* p_w   = f->emitEnd(entry, Op::Arg, IT_W); p_w->imm = 4;

    Inst* c0    = f->emitConstEnd(entry, 0);
    Inst* c1    = f->emitConstEnd(entry, 1);
    Inst* c2    = f->emitConstEnd(entry, 2);
    Inst* c3    = f->emitConstEnd(entry, 3);
    Inst* c8    = f->emitConstEnd(entry, 8);
    Inst* c16   = f->emitConstEnd(entry, 16);
    Inst* c128  = f->emitConstEnd(entry, 128);
    Inst* c255  = f->emitConstEnd(entry, 255);
    Inst* c298  = f->emitConstEnd(entry, 298);
    Inst* crv   = f->emitConstEnd(entry, c_rv);
    Inst* cgu   = f->emitConstEnd(entry, c_gu);
    Inst* cgv   = f->emitConstEnd(entry, c_gv);
    Inst* cbu   = f->emitConstEnd(entry, c_bu);
    Inst* w_u   = emit_zext32(f, entry, p_w, word_bits);
    Inst* br0   = f->emitEnd(entry, Op::Br, IT_VOID); br0->tgt[0] = hdr;
    connect(entry, hdr);

    Inst* phi_x = f->emitEnd(hdr, Op::Phi, IT_W);
    Inst* cmp   = f->emitEnd(hdr, Op::LtU, IT_W, IRFunc::zeroLoc, phi_x, w_u);
    Inst* cbr   = f->emitEnd(hdr, Op::CondBr, IT_VOID, IRFunc::zeroLoc, cmp);
    cbr->tgt[0] = body; cbr->tgt[1] = exit;
    connect(hdr, body);
    connect(hdr, exit);

    Inst* cx    = f->emitEnd(body, Op::ShrL, IT_W, IRFunc::zeroLoc, phi_x, c1);
    Inst* ay    = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_y, phi_x);
    Inst* au    = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_u, cx);
    Inst* av    = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_v, cx);
    Inst* vy    = emit_load(f, body, ay, 1, false);
    Inst* vu    = emit_load(f, body, au, 1, false);
    Inst* vv    = emit_load(f, body, av, 1, false);

    Inst* yc0   = f->emitEnd(body, Op::Sub, IT_W, IRFunc::zeroLoc, vy, c16);
    Inst* yc    = f->emitEnd(body, Op::SMax, IT_W, IRFunc::zeroLoc, yc0, c0);
    Inst* u     = f->emitEnd(body, Op::Sub, IT_W, IRFunc::zeroLoc, vu, c128);
    Inst* v     = f->emitEnd(body, Op::Sub, IT_W, IRFunc::zeroLoc, vv, c128);
    Inst* ybase = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc,
                             f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, c298, yc), c128);

    Inst* r_s   = f->emitEnd(body, Op::ShrA, IT_W, IRFunc::zeroLoc,
                             f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, ybase,
                                        f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, crv, v)), c8);
    Inst* g_s   = f->emitEnd(body, Op::ShrA, IT_W, IRFunc::zeroLoc,
                             f->emitEnd(body, Op::Sub, IT_W, IRFunc::zeroLoc,
                                        f->emitEnd(body, Op::Sub, IT_W, IRFunc::zeroLoc, ybase,
                                                   f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, cgu, u)),
                                        f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, cgv, v)), c8);
    Inst* b_s   = f->emitEnd(body, Op::ShrA, IT_W, IRFunc::zeroLoc,
                             f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, ybase,
                                        f->emitEnd(body, Op::Mul, IT_W, IRFunc::zeroLoc, cbu, u)), c8);

    Inst* r8 = emit_clamp_u8(f, body, r_s, c0, c255);
    Inst* g8 = emit_clamp_u8(f, body, g_s, c0, c255);
    Inst* b8 = emit_clamp_u8(f, body, b_s, c0, c255);

    Inst* off4 = f->emitEnd(body, Op::Shl, IT_W, IRFunc::zeroLoc, phi_x, c2);
    Inst* p0   = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p_out, off4);
    Inst* p1   = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p0, c1);
    Inst* p2   = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p0, c2);
    Inst* p3   = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, p0, c3);
    emit_store(f, body, p0, r8, 1);
    emit_store(f, body, p1, g8, 1);
    emit_store(f, body, p2, b8, 1);
    emit_store(f, body, p3, c255, 1);

    Inst* xnext = f->emitEnd(body, Op::Add, IT_W, IRFunc::zeroLoc, phi_x, c1);
    Inst* br1   = f->emitEnd(body, Op::Br, IT_VOID); br1->tgt[0] = hdr;
    connect(body, hdr);

    phi_x->args.push(c0);
    phi_x->args.push(xnext);
    c0->users.push(phi_x);
    xnext->users.push(phi_x);

    f->emitEnd(exit, Op::Ret, IT_VOID);
    return f;
}

// Kernel 4: void media_jit_idct4x4_add(u8* dst, i32 stride, const i16* coeff)
// Completely unrolled SSA butterfly -> SLP-vectorized straight-line machine code!
IRFunc* build_idct4x4_add_ir(IRModule& M, u32 word_bits) {
    IRFunc* f = M.A.make<IRFunc>();
    f->name = strtab.intern("media_jit_idct4x4_add");
    f->index = M.funcs.n;
    f->exported = true;
    f->cConv = true;
    f->nparams = 3;
    for (int i = 0; i < 3; ++i) f->paramTy.push(IT_W);
    M.funcs.push(f);

    Block* bb = f->newBlock(nullptr);
    Inst* p_dst = f->emitEnd(bb, Op::Arg, IT_W); p_dst->imm = 0; p_dst->tc = 2;
    Inst* p_str = f->emitEnd(bb, Op::Arg, IT_W); p_str->imm = 1;
    Inst* p_c   = f->emitEnd(bb, Op::Arg, IT_W); p_c->imm = 2;   p_c->tc = 2;

    Inst* c0   = f->emitConstEnd(bb, 0);
    Inst* c1   = f->emitConstEnd(bb, 1);
    Inst* c6   = f->emitConstEnd(bb, 6);
    Inst* c32  = f->emitConstEnd(bb, 32);
    Inst* c255 = f->emitConstEnd(bb, 255);
    Inst* stride = emit_sext32(f, bb, p_str, word_bits);

    Inst* tmp[16];
    for (int i = 0; i < 4; ++i) {
        Inst* c[4];
        for (int j = 0; j < 4; ++j) {
            Inst* off = f->emitConstEnd(bb, (i * 4 + j) * 2);
            Inst* adr = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, p_c, off);
            c[j] = emit_load(f, bb, adr, 2, true);
        }
        Inst* e0 = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, c[0], c[2]);
        Inst* e1 = f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc, c[0], c[2]);
        Inst* e2 = f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc,
                              f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, c[1], c1), c[3]);
        Inst* e3 = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc,
                              c[1], f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, c[3], c1));
        tmp[i * 4 + 0] = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, e0, e3);
        tmp[i * 4 + 1] = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, e1, e2);
        tmp[i * 4 + 2] = f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc, e1, e2);
        tmp[i * 4 + 3] = f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc, e0, e3);
    }

    Inst* row_ptr[4];
    row_ptr[0] = p_dst;
    row_ptr[1] = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, row_ptr[0], stride);
    row_ptr[2] = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, row_ptr[1], stride);
    row_ptr[3] = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, row_ptr[2], stride);

    for (int j = 0; j < 4; ++j) {
        Inst* t0 = tmp[0 * 4 + j], *t1 = tmp[1 * 4 + j], *t2 = tmp[2 * 4 + j], *t3 = tmp[3 * 4 + j];
        Inst* e0 = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, t0, t2);
        Inst* e1 = f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc, t0, t2);
        Inst* e2 = f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc,
                              f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, t1, c1), t3);
        Inst* e3 = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc,
                              t1, f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, t3, c1));
        Inst* r[4] = {
            f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, e0, e3), c32), c6),
            f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, e1, e2), c32), c6),
            f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc, e1, e2), c32), c6),
            f->emitEnd(bb, Op::ShrA, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, f->emitEnd(bb, Op::Sub, IT_W, IRFunc::zeroLoc, e0, e3), c32), c6),
        };
        Inst* cj = f->emitConstEnd(bb, j);
        for (int i = 0; i < 4; ++i) {
            Inst* adr = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, row_ptr[i], cj);
            Inst* pred = emit_load(f, bb, adr, 1, false);
            Inst* sum  = f->emitEnd(bb, Op::Add, IT_W, IRFunc::zeroLoc, pred, r[i]);
            Inst* sat  = emit_clamp_u8(f, bb, sum, c0, c255);
            emit_store(f, bb, adr, sat, 1);
        }
    }
    f->emitEnd(bb, Op::Ret, IT_VOID);
    return f;
}

using YuvRowKernel = void (*)(const uint8_t*, const uint8_t*, const uint8_t*, uint8_t*, uint32_t);

struct MediaJitState {
    JitImage img;
    Obj obj;
    bool active = false;
    YuvRowKernel yuv_bt601 = nullptr;
    YuvRowKernel yuv_bt709 = nullptr;
};

MediaJitState& jit_state() {
    static MediaJitState s;
    return s;
}

void jit_yuv420p_row_dispatch(const uint8_t* y, const uint8_t* u, const uint8_t* v,
                              uint8_t* rgba, uint32_t width, int cs) {
    auto& st = jit_state();
    if (cs == 0 && st.yuv_bt601) { st.yuv_bt601(y, u, v, rgba, width); return; }
    if (cs == 1 && st.yuv_bt709) { st.yuv_bt709(y, u, v, rgba, width); return; }
    media::detail::scalar_yuv420p_to_rgba_row(y, u, v, rgba, width, cs);
}

} // namespace

bool init_rivr_media_jit() {
    auto& st = jit_state();
    static bool attempted = false;
    if (attempted) return st.active;
    attempted = true;

    const char* ht = hostTarget();
    if (!ht) return false;
    Target* T = targetByName(ht);
    if (!T) return false;

    T->jit = true;
    enableHostExts(*T, true);

    const u32 word_bits = T->wordBits();
    IRModule M;
    build_mc_bilinear_ir(M, word_bits);
    build_overlap_add_ir(M, word_bits);
    build_yuv420p_row_ir(M, word_bits, "media_jit_yuv420p_row_bt601", 409, 100, 208, 516);
    build_yuv420p_row_ir(M, word_bits, "media_jit_yuv420p_row_bt709", 459, 55, 136, 541);
    build_idct4x4_add_ir(M, word_bits);

    CompileOptions opt;
    opt.optLevel = 3;
    opt.object = true;
    opt.startStub = false;
    opt.strictAlias = 1;

    StrBuf err;
    if (!jitCompileIR(M, *T, opt, st.img, st.obj, &err)) {
        return false;
    }

    auto* mc_fn   = reinterpret_cast<void (*)(uint8_t*, const uint8_t*, const uint8_t*, uint32_t, int, int)>(
        st.img.lookup(st.obj, "media_jit_mc_bilinear_row"));
    auto* ov_fn   = reinterpret_cast<void (*)(float*, const float*, const float*, const float*, uint32_t)>(
        st.img.lookup(st.obj, "media_jit_window_overlap_add"));
    auto* idct_fn = reinterpret_cast<void (*)(uint8_t*, int, const int16_t[16])>(
        st.img.lookup(st.obj, "media_jit_idct4x4_add"));
    st.yuv_bt601  = reinterpret_cast<YuvRowKernel>(st.img.lookup(st.obj, "media_jit_yuv420p_row_bt601"));
    st.yuv_bt709  = reinterpret_cast<YuvRowKernel>(st.img.lookup(st.obj, "media_jit_yuv420p_row_bt709"));

    if (!mc_fn || !ov_fn || !idct_fn || !st.yuv_bt601 || !st.yuv_bt709) return false;

    media::MediaDspOps ops;
    ops.yuv420p_to_rgba_row = jit_yuv420p_row_dispatch;
    ops.idct4x4_add         = idct_fn;
    ops.mc_bilinear_row     = mc_fn;
    ops.window_overlap_add  = ov_fn;
    media::set_dsp_ops(ops);
    st.active = true;
    return true;
}

bool rivr_media_jit_active() {
    return jit_state().active;
}

} // namespace brwsr

#else

namespace brwsr {
bool init_rivr_media_jit() { return false; }
bool rivr_media_jit_active() { return false; }
} // namespace brwsr

#endif
