// One AArch64 instruction at a time, for functions a code mod has changed (runtime/hle/interp_run.c walks them). A
// port of what the translator emits (tools/lifter.py with simd='c', tools/simd_c.py): the same helpers (cpu.h,
// simd.h) in the same order, from "return a C statement" to "do it". A change there belongs here too
// (tools/test_interp.py compares the two word by word). Every function takes c == NULL for "only say whether it is
// known": all checks come before that return. No state of its own.
#include "interp.h"

#if defined(__x86_64__)

#include <fenv.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <xmmintrin.h>

#ifndef GUEST_VOLATILE
#define GUEST_VOLATILE  // every guest load / store is performed
#endif

// The runtime is compiled for plain x86-64, the game code for x86-64-v3:
// - LDXP / STXP need CMPXCHG16B (every CPU the game runs on has it);
// - fused multiply-adds: the CPU's instruction, as in the game code (the C library's where the CPU has none, which is
//   what the game code does there too).
#pragma clang attribute push(__attribute__((target("cx16"))), apply_to = function)
#ifndef __FMA__
typedef float it_v4f __attribute__((vector_size(16)));
typedef double it_v2d __attribute__((vector_size(16)));
__attribute__((target("fma"), noinline)) static float it_hw_fmaf(float a, float b, float d) {
    return __builtin_fmaf(a, b, d);
}
__attribute__((target("fma"), noinline)) static double it_hw_fma(double a, double b, double d) {
    return __builtin_fma(a, b, d);
}
static inline float it_fmaf(float a, float b, float d) {
    return __builtin_cpu_supports("fma") ? it_hw_fmaf(a, b, d) : fmaf(a, b, d);
}
static inline double it_fma(double a, double b, double d) {
    return __builtin_cpu_supports("fma") ? it_hw_fma(a, b, d) : fma(a, b, d);
}
static inline it_v4f it_vfmaf(it_v4f a, it_v4f b, it_v4f d) {
    for (int i = 0; i < 4; i++) a[i] = it_fmaf(a[i], b[i], d[i]);
    return a;
}
static inline it_v2d it_vfma(it_v2d a, it_v2d b, it_v2d d) {
    for (int i = 0; i < 2; i++) a[i] = it_fma(a[i], b[i], d[i]);
    return a;
}
#define __builtin_elementwise_fma(a, b, d) \
    _Generic((a), float: it_fmaf, double: it_fma, it_v4f: it_vfmaf, it_v2d: it_vfma)(a, b, d)
#endif

#include "../cpu.h"
#include "../simd.h"

#define BITS(lo, n) ((uint32_t)((w >> (lo)) & ((1u << (n)) - 1)))
#define SEXT(v, n) ((int64_t)((uint64_t)(v) << (64 - (n))) >> (64 - (n)))
#define KNOWN() do { if (!c) return true; } while (0)

// ---------------------------------------------------------------- registers

static inline uint64_t rx(const Cpu *c, int r) { return r == 31 ? 0 : c->x[r]; }    // X: 31 is zr
static inline uint64_t rxs(const Cpu *c, int r) { return r == 31 ? c->sp : c->x[r]; }  // XS: 31 is sp
static inline uint64_t rr(const Cpu *c, int sf, int r) { return sf ? rx(c, r) : (uint32_t)rx(c, r); }
static inline uint64_t rrs(const Cpu *c, int sf, int r) { return sf ? rxs(c, r) : (uint32_t)rxs(c, r); }
// write Rd, zero-extending 32-bit results; 31 is zr (dropped), or sp
static inline void wr(Cpu *c, int sf, int r, uint64_t v) {
    if (r != 31) c->x[r] = sf ? v : (uint32_t)v;
}
static inline void wrs(Cpu *c, int sf, int r, uint64_t v) {
    if (r == 31) c->sp = sf ? v : (uint32_t)v;
    else c->x[r] = sf ? v : (uint32_t)v;
}
static inline void set_base(Cpu *c, int rn, uint64_t v) {  // writeback: 31 is sp
    if (rn == 31) c->sp = v;
    else c->x[rn] = v;
}

static int cond_true(const Cpu *c, int cond) {
    switch (cond) {
    case 0: return COND_EQ(c);
    case 1: return COND_NE(c);
    case 2: return COND_CS(c);
    case 3: return COND_CC(c);
    case 4: return COND_MI(c);
    case 5: return COND_PL(c);
    case 6: return COND_VS(c);
    case 7: return COND_VC(c);
    case 8: return COND_HI(c);
    case 9: return COND_LS(c);
    case 10: return COND_GE(c);
    case 11: return COND_LT(c);
    case 12: return COND_GT(c);
    case 13: return COND_LE(c);
    default: return 1;
    }
}

// (the shift amounts are masked: the reserved encodings that would shift a 32-bit value by 32 or more are undefined in
// the translated C too)
static uint64_t shifted(int sf, uint64_t v, int typ, int amt) {
    if (amt == 0 && typ != 3) return v;
    if (sf) {
        switch (typ) {
        case 0: return v << amt;
        case 1: return v >> amt;
        case 2: return (uint64_t)((int64_t)v >> amt);
        default: return ROR64(v, amt);
        }
    }
    uint32_t x = (uint32_t)v;
    switch (typ) {
    case 0: return (uint32_t)(x << (amt & 31));
    case 1: return x >> (amt & 31);
    case 2: return (uint32_t)((int32_t)x >> (amt & 31));
    default: return ROR32(x, amt);
    }
}

static uint64_t extended(const Cpu *c, int r, int option, int shift) {
    uint64_t v = rx(c, r);
    switch (option) {
    case 0: v = (uint8_t)v; break;
    case 1: v = (uint16_t)v; break;
    case 2: v = (uint32_t)v; break;
    case 4: v = (uint64_t)(int64_t)(int8_t)v; break;
    case 5: v = (uint64_t)(int64_t)(int16_t)v; break;
    case 6: v = (uint64_t)(int64_t)(int32_t)v; break;
    default: break;
    }
    return v << shift;
}

// ---------------------------------------------------------------- data processing (imm)

static uint64_t ones64(int n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }

static bool bit_masks(int N, int imms, int immr, int size, int immediate, uint64_t *wmask, uint64_t *tmask) {
    int x = (N << 6) | (~imms & 0x3f);
    if (x == 0) return false;
    int length = 31 - __builtin_clz((unsigned)x);
    if (length < 1) return false;
    int levels = (1 << length) - 1;
    if (immediate && (imms & levels) == levels) return false;
    int S = imms & levels, R = immr & levels, esize = 1 << length, d = ((S - R) & 0x3f) & levels, rot = R % esize;
    uint64_t welem = ones64(S + 1), telem = ones64(d + 1), wm = 0, tm = 0;
    if (rot) welem = ((welem >> rot) | (welem << (esize - rot))) & ones64(esize);
    for (int i = 0; i < size; i += esize) wm |= welem << i, tm |= telem << i;
    *wmask = wm, *tmask = tm;
    return true;
}

static bool dp_imm(Cpu *c, uint32_t w, uint64_t pc) {
    int op = BITS(23, 3), sf = BITS(31, 1), rd = BITS(0, 5), rn = BITS(5, 5), size = sf ? 64 : 32;
    if (op == 0 || op == 1) {  // ADR / ADRP
        KNOWN();
        int64_t imm = SEXT((BITS(5, 19) << 2) | BITS(29, 2), 21);
        wr(c, 1, rd, sf ? (pc & ~0xfffull) + ((uint64_t)imm << 12) : pc + (uint64_t)imm);
        return true;
    }
    if (op == 2) {  // add / sub imm
        int sub = BITS(30, 1), S = BITS(29, 1);
        uint64_t imm = (uint64_t)BITS(10, 12) << (BITS(22, 1) ? 12 : 0);
        KNOWN();
        uint64_t a = rrs(c, sf, rn);
        if (S) {
            uint64_t r = sf ? (sub ? subs64(c, a, imm) : adds64(c, a, imm))
                            : (sub ? subs32(c, (uint32_t)a, (uint32_t)imm) : adds32(c, (uint32_t)a, (uint32_t)imm));
            wr(c, sf, rd, r);
        } else {
            wrs(c, sf, rd, sub ? a - imm : a + imm);
        }
        return true;
    }
    if (op == 4) {  // logical imm
        int opc = BITS(29, 2), N = BITS(22, 1);
        uint64_t imm, tm;
        if ((!sf && N) || !bit_masks(N, BITS(10, 6), BITS(16, 6), size, 1, &imm, &tm)) return false;
        KNOWN();
        uint64_t a = rr(c, sf, rn);
        if (opc == 0) wrs(c, sf, rd, a & imm);
        else if (opc == 1) wrs(c, sf, rd, a | imm);
        else if (opc == 2) wrs(c, sf, rd, a ^ imm);
        else wr(c, sf, rd, sf ? logic64(c, a & imm) : logic32(c, (uint32_t)(a & imm)));
        return true;
    }
    if (op == 5) {  // move wide
        int opc = BITS(29, 2), hw = BITS(21, 2);
        if ((!sf && hw > 1) || opc == 1) return false;
        KNOWN();
        uint64_t imm = (uint64_t)BITS(5, 16) << (hw * 16);
        if (opc == 0) wr(c, sf, rd, ~imm);
        else if (opc == 2) wr(c, sf, rd, imm);
        else wr(c, sf, rd, (rx(c, rd) & ~(0xffffull << (hw * 16))) | imm);
        return true;
    }
    if (op == 6) {  // bitfield
        int opc = BITS(29, 2), N = BITS(22, 1), immr = BITS(16, 6), imms = BITS(10, 6);
        uint64_t wm, tm;
        if (N != sf || !bit_masks(N, imms, immr, size, 0, &wm, &tm) || opc == 3) return false;
        KNOWN();
        uint64_t src = rr(c, sf, rn);
        uint64_t rot = !immr ? src : sf ? ROR64(src, immr) : ROR32(src, immr);
        if (opc == 2) {  // UBFM
            wr(c, sf, rd, rot & wm & tm);
        } else if (opc == 0) {  // SBFM
            uint64_t top = 0 - ((src >> (imms & (size - 1))) & 1);
            wr(c, sf, rd, (top & ~tm) | (rot & wm & tm));
        } else {  // BFM
            uint64_t dst = rr(c, sf, rd), bot = (dst & ~wm) | (rot & wm);
            wr(c, sf, rd, (dst & ~tm) | (bot & tm));
        }
        return true;
    }
    if (op == 7) {  // EXTR
        int rm = BITS(16, 5), lsb = BITS(10, 6);
        KNOWN();
        if (lsb == 0) wr(c, sf, rd, rr(c, sf, rm));
        else if (sf) wr(c, sf, rd, (rx(c, rm) >> lsb) | (rx(c, rn) << (64 - lsb)));
        else wr(c, sf, rd, (uint32_t)((uint32_t)rx(c, rm) >> (lsb & 31)) |
                               (uint32_t)((uint32_t)rx(c, rn) << ((32 - lsb) & 31)));
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- system

// Hints, barriers, cache maintenance, MRS / MSR (branches, svc and brk are not for here)
static bool sys_op(Cpu *c, uint32_t w) {
    if (BITS(22, 10) != 0x354) return false;
    int L = BITS(21, 1), op0 = BITS(19, 2), op1 = BITS(16, 3), crn = BITS(12, 4), crm = BITS(8, 4), op2 = BITS(5, 3),
        rt = BITS(0, 5);
    if (op0 == 0 && !L) {
        if (crn == 2 && op1 == 3 && rt == 31) return true;  // hint
        if (crn == 3 && op1 == 3 && rt == 31) {             // barriers
            KNOWN();
            if (op2 == 2) c->excl_addr = ~0ull;
            else __atomic_thread_fence(__ATOMIC_SEQ_CST);
            return true;
        }
        return false;
    }
    if (op0 == 1) {  // SYS: DC ZVA, the rest is cache maintenance
        KNOWN();
        if (!L && op1 == 3 && crn == 7 && crm == 4 && op2 == 1) memset((void *)(uintptr_t)(rx(c, rt) & ~63ull), 0, 64);
        return true;
    }
#define KEY(a, b, n, m, o) ((a) << 14 | (b) << 11 | (n) << 7 | (m) << 3 | (o))
    int key = KEY(op0, op1, crn, crm, op2);
    if (L) {  // MRS
        uint64_t v = 0;
        switch (key) {
        case KEY(3, 3, 13, 0, 3): if (c) v = c->tpidrro; break;
        case KEY(3, 3, 13, 0, 2): if (c) v = c->tpidr; break;
        case KEY(3, 3, 14, 0, 0): v = 19200000ull; break;
        case KEY(3, 3, 14, 0, 1):
        case KEY(3, 3, 14, 0, 2): if (c) v = rt_ticks(); break;
        case KEY(3, 3, 4, 2, 0): if (c) v = c->nzcv; break;
        case KEY(3, 3, 4, 4, 0): if (c) v = c->fpcr; break;
        case KEY(3, 3, 4, 4, 1): if (c) v = c->fpsr; break;
        case KEY(3, 3, 0, 0, 7): v = 4; break;
        case KEY(3, 3, 0, 0, 1): v = 0x8444c004ull; break;
        default: return false;
        }
        KNOWN();
        wr(c, 1, rt, v);
        return true;
    }
    switch (key) {  // MSR
    case KEY(3, 3, 13, 0, 2): KNOWN(); c->tpidr = rx(c, rt); break;
    case KEY(3, 3, 4, 2, 0): KNOWN(); c->nzcv = rx(c, rt) & 0xf0000000ull; break;
    case KEY(3, 3, 4, 4, 0): KNOWN(); c->fpcr = rx(c, rt) & 0x7c00000ull; simd_fpcr_sync(c->fpcr); break;
    case KEY(3, 3, 4, 4, 1): KNOWN(); c->fpsr = rx(c, rt) & 0xf800009full; break;
    default: return false;
    }
    return true;
#undef KEY
}

// ---------------------------------------------------------------- loads / stores

static uint64_t ld_n(uint64_t a, int sz) { return simd_ld(a, sz); }

static bool ldst_excl(Cpu *c, uint32_t w) {
    int size = BITS(30, 2), o2 = BITS(23, 1), L = BITS(22, 1), o1 = BITS(21, 1), rs = BITS(16, 5), rt2 = BITS(10, 5),
        rn = BITS(5, 5), rt = BITS(0, 5);
    if (o1 && (!(size & 2) || o2)) return false;  // CAS / CASP
    KNOWN();
    uint64_t addr = rxs(c, rn);
    if (o1) {  // exclusive pair
        if (size & 1) {
            if (L) {
                uint64_t a, b;
                ldxp64(c, addr, &a, &b);
                wr(c, 1, rt, a);
                wr(c, 1, rt2, b);
            } else {
                uint32_t st = stxp64(c, addr, rx(c, rt), rx(c, rt2));
                wr(c, 0, rs, st);
            }
        } else if (L) {
            uint64_t v = ldx64(c, addr);
            wr(c, 0, rt, (uint32_t)v);
            wr(c, 0, rt2, v >> 32);
        } else {
            uint32_t st = stx64(c, addr, (uint64_t)(uint32_t)rx(c, rt) | ((uint64_t)(uint32_t)rx(c, rt2) << 32));
            wr(c, 0, rs, st);
        }
        return true;
    }
    if (o2 == 0) {
        if (L) {
            uint64_t v = size == 0 ? ldx8(c, addr) : size == 1 ? ldx16(c, addr) : size == 2 ? ldx32(c, addr) : ldx64(c, addr);
            wr(c, 1, rt, v);
        } else {
            uint64_t v = rx(c, rt);
            uint32_t st = size == 0 ? stx8(c, addr, v) : size == 1 ? stx16(c, addr, v)
                        : size == 2 ? stx32(c, addr, v) : stx64(c, addr, v);
            wr(c, 0, rs, st);
        }
        return true;
    }
    if (L) {
        uint64_t v = size == 0 ? lda8(addr) : size == 1 ? lda16(addr) : size == 2 ? lda32(addr) : lda64(addr);
        wr(c, 1, rt, v);
    } else {
        uint64_t v = rx(c, rt);
        if (size == 0) stl8(addr, v);
        else if (size == 1) stl16(addr, v);
        else if (size == 2) stl32(addr, v);
        else stl64(addr, v);
    }
    return true;
}

static bool ldst_pair(Cpu *c, uint32_t w) {
    int opc = BITS(30, 2), mode = BITS(23, 2), L = BITS(22, 1), rt2 = BITS(10, 5), rn = BITS(5, 5), rt = BITS(0, 5);
    if (opc == 3) return false;
    KNOWN();
    int scale = opc == 2 ? 3 : 2;
    uint64_t off = (uint64_t)SEXT(BITS(15, 7), 7) << scale;
    int post = mode == 1;
    uint64_t ea = post ? rxs(c, rn) : rxs(c, rn) + off, a = 0, b = 0;
    if (L) {
        if (opc == 2) {
            a = LD64(ea);
            b = LD64(ea + 8);
        } else {
            a = LD32(ea);
            b = LD32(ea + 4);
            if (opc == 1) a = (uint64_t)(int64_t)(int32_t)a, b = (uint64_t)(int64_t)(int32_t)b;  // LDPSW
        }
    } else if (opc == 2) {
        ST64(ea, rx(c, rt));
        ST64(ea + 8, rx(c, rt2));
    } else {
        ST32(ea, rx(c, rt));
        ST32(ea + 4, rx(c, rt2));
    }
    if (mode == 1 || mode == 3) set_base(c, rn, post ? ea + off : ea);
    if (L) {
        wr(c, 1, rt, a);
        wr(c, 1, rt2, b);
    }
    return true;
}

static bool ldst_reg(Cpu *c, uint32_t w) {
    int size = BITS(30, 2), opc = BITS(22, 2), rn = BITS(5, 5), rt = BITS(0, 5);
    int uimm = BITS(24, 2) == 1, kind = BITS(10, 2), regoff = !uimm && BITS(21, 1), option = BITS(13, 3);
    if (regoff && (kind != 2 || !(option == 2 || option == 3 || option == 6 || option == 7))) return false;
    if (opc >= 2 && size == 3) return true;  // PRFM: nothing, no writeback
    if (size == 2 && opc == 3) return false;
    KNOWN();
    uint64_t ea, wb = 0;
    int writeback = 0;
    if (uimm) {
        ea = rxs(c, rn) + ((uint64_t)BITS(10, 12) << size);
    } else if (regoff) {
        ea = rxs(c, rn) + extended(c, BITS(16, 5), option, BITS(12, 1) ? size : 0);
    } else {
        uint64_t imm = (uint64_t)SEXT(BITS(12, 9), 9);
        ea = rxs(c, rn) + (kind == 1 ? 0 : imm);
        if (kind == 1) writeback = 1, wb = rxs(c, rn) + imm;  // post
        else if (kind == 3) writeback = 1, wb = ea;           // pre
    }
    uint64_t v = 0;
    if (opc == 0) simd_st(ea, size, rx(c, rt));
    else v = ld_n(ea, size);
    if (opc >= 2) v = (uint64_t)lsx(v, size);
    if (writeback) set_base(c, rn, wb);  // before the register load, so a load into rn wins
    if (opc) wr(c, opc == 3 ? 0 : 1, rt, v);
    return true;
}

static void vld(Cpu *c, int r, int scale, uint64_t a) {  // LDR Bt..Qt: the upper bits are zeroed
    c->v[r] = scale == 4 ? LD128(a) : (u128)ld_n(a, scale);
}
static void vst(Cpu *c, int r, int scale, uint64_t a) {
    if (scale == 4) ST128(a, c->v[r]);
    else simd_st(a, scale, lget(&c->v[r], scale, 0));
}

static bool ldst_vpair(Cpu *c, uint32_t w) {
    int opc = BITS(30, 2), mode = BITS(23, 2), L = BITS(22, 1), rt2 = BITS(10, 5), rn = BITS(5, 5), rt = BITS(0, 5);
    if (opc == 3) return false;
    KNOWN();
    int scale = 2 + opc;
    uint64_t off = (uint64_t)SEXT(BITS(15, 7), 7) << scale, sz = 1u << scale;
    int post = mode == 1;
    uint64_t ea = post ? rxs(c, rn) : rxs(c, rn) + off;
    if (L) {
        u128 a = scale == 4 ? LD128(ea) : (u128)ld_n(ea, scale);
        u128 b = scale == 4 ? LD128(ea + sz) : (u128)ld_n(ea + sz, scale);
        c->v[rt] = a;
        c->v[rt2] = b;
    } else {
        vst(c, rt, scale, ea);
        vst(c, rt2, scale, ea + sz);
    }
    if (mode == 1 || mode == 3) set_base(c, rn, post ? ea + off : ea);
    return true;
}

static bool ldst_vreg(Cpu *c, uint32_t w) {
    int size = BITS(30, 2), opc = BITS(22, 2), rn = BITS(5, 5), rt = BITS(0, 5);
    if ((opc & 2) && size) return false;
    int scale = (opc & 2) ? 4 : size, L = opc & 1;
    int uimm = BITS(24, 2) == 1, kind = BITS(10, 2), regoff = !uimm && BITS(21, 1), option = BITS(13, 3);
    if (BITS(24, 2) > 1) return false;
    if (regoff && (kind != 2 || !(option == 2 || option == 3 || option == 6 || option == 7))) return false;
    if (!uimm && !regoff && kind == 2) return false;  // unprivileged
    KNOWN();
    uint64_t ea, wb = 0;
    int writeback = 0;
    if (uimm) {
        ea = rxs(c, rn) + ((uint64_t)BITS(10, 12) << scale);
    } else if (regoff) {
        ea = rxs(c, rn) + extended(c, BITS(16, 5), option, BITS(12, 1) ? scale : 0);
    } else {
        uint64_t imm = (uint64_t)SEXT(BITS(12, 9), 9);
        ea = rxs(c, rn) + (kind == 1 ? 0 : imm);
        if (kind == 1) writeback = 1, wb = rxs(c, rn) + imm;
        else if (kind == 3) writeback = 1, wb = ea;
    }
    if (L) vld(c, rt, scale, ea);
    else vst(c, rt, scale, ea);
    if (writeback) set_base(c, rn, wb);
    return true;
}

// LDn / STn, multiple and single structures
static bool ldst_struct(Cpu *c, uint32_t w) {
    int Q = BITS(30, 1), L = BITS(22, 1), post = BITS(23, 1), rm = BITS(16, 5), rn = BITS(5, 5), rt = BITS(0, 5),
        sz = BITS(10, 2);
    if (!post && rm) return false;
    int multiple = !BITS(24, 1), selem, rpt = 0, scale = 0, idx = 0, total;
    if (multiple) {
        if (BITS(21, 1)) return false;
        switch (BITS(12, 4)) {
        case 0: selem = 4, rpt = 1; break;
        case 2: selem = 1, rpt = 4; break;
        case 4: selem = 3, rpt = 1; break;
        case 6: selem = 1, rpt = 3; break;
        case 7: selem = 1, rpt = 1; break;
        case 8: selem = 2, rpt = 1; break;
        case 10: selem = 1, rpt = 2; break;
        default: return false;
        }
        if (sz == 3 && !Q && selem > 1) return false;
        total = (8 << Q) * selem * rpt;
    } else {
        int opc = BITS(13, 3), S = BITS(12, 1);
        scale = opc >> 1;
        selem = ((opc & 1) << 1 | BITS(21, 1)) + 1;
        if (scale == 3) {
            if (!L || S) return false;
            total = selem << sz;
        } else {
            if (scale == 0) {
                idx = (Q << 3) | (S << 2) | sz;
            } else if (scale == 1) {
                if (sz & 1) return false;
                idx = (Q << 2) | (S << 1) | (sz >> 1);
            } else {
                if (sz & 2) return false;
                if (sz & 1) {
                    if (S) return false;
                    idx = Q, scale = 3;
                } else {
                    idx = (Q << 1) | S;
                }
            }
            total = selem << scale;
        }
    }
    KNOWN();
    uint64_t ea = rxs(c, rn);
    if (multiple) {
        if (selem == 1) {  // LD1 / ST1: whole registers
            int step = Q ? 16 : 8, s = Q ? 4 : 3;
            for (int i = 0; i < rpt; i++) {
                if (L) vld(c, (rt + i) % 32, s, ea + i * step);
                else vst(c, (rt + i) % 32, s, ea + i * step);
            }
        } else if (L) {
            sl_ldm(c, Q, sz, selem, rpt, rt, ea);
        } else {
            sl_stm(c, Q, sz, selem, rpt, rt, ea);
        }
    } else if (scale == 3 && !((BITS(13, 3) >> 1) == 2)) {  // LDnR (a D lane load also has scale 3 here)
        sl_ldr(c, Q, sz, selem, rt, ea);
    } else if (L) {
        sl_lds(c, scale, selem, idx, rt, ea);
    } else {
        sl_sts(c, scale, selem, idx, rt, ea);
    }
    if (post) set_base(c, rn, ea + (rm == 31 ? (uint64_t)total : rx(c, rm)));
    return true;
}

static bool ldst(Cpu *c, uint32_t w, uint64_t pc) {
    int rt = BITS(0, 5), literal = BITS(27, 3) == 3 && BITS(24, 2) == 0;
    uint64_t lit = pc + ((uint64_t)SEXT(BITS(5, 19), 19) << 2);
    if (BITS(26, 1)) {  // FP / SIMD
        if (literal) {
            int opc = BITS(30, 2);
            if (opc == 3) return false;
            KNOWN();
            vld(c, rt, 2 + opc, lit);
            return true;
        }
        if (!BITS(31, 1) && (BITS(24, 6) == 0x0c || BITS(24, 6) == 0x0d)) return ldst_struct(c, w);
        if (BITS(27, 3) == 5) return ldst_vpair(c, w);
        if (BITS(27, 3) == 7) return ldst_vreg(c, w);
        return false;
    }
    if (BITS(24, 6) == 0x08) return ldst_excl(c, w);
    if (literal) {
        int opc = BITS(30, 2);
        KNOWN();
        if (opc == 0) wr(c, 0, rt, LD32(lit));
        else if (opc == 1) wr(c, 1, rt, LD64(lit));
        else if (opc == 2) wr(c, 1, rt, (uint64_t)(int64_t)(int32_t)LD32(lit));
        return true;  // (3: PRFM)
    }
    if (BITS(27, 3) == 5) return ldst_pair(c, w);
    if (BITS(27, 3) == 7) return ldst_reg(c, w);
    return false;
}

// ---------------------------------------------------------------- data processing (reg)

static bool dp_reg(Cpu *c, uint32_t w) {
    int sf = BITS(31, 1), rd = BITS(0, 5), rn = BITS(5, 5), rm = BITS(16, 5), size = sf ? 64 : 32;
    if (!BITS(28, 1)) {
        if (BITS(24, 4) == 0x0a) {  // logical shifted
            int opc = BITS(29, 2), sh = BITS(22, 2), N = BITS(21, 1), amt = BITS(10, 6);
            if (!sf && amt >= 32) return false;
            KNOWN();
            uint64_t b = shifted(sf, rr(c, sf, rm), sh, amt);
            if (N) b = sf ? ~b : (uint32_t)~b;
            uint64_t a = rr(c, sf, rn), r = opc == 1 ? a | b : opc == 2 ? a ^ b : a & b;
            if (opc == 3) r = sf ? logic64(c, r) : logic32(c, (uint32_t)r);
            wr(c, sf, rd, r);
            return true;
        }
        if (BITS(24, 4) == 0x0b) {  // add / sub, shifted or extended register
            int sub = BITS(30, 1), S = BITS(29, 1), ext = BITS(21, 1);
            if (!ext && BITS(22, 2) == 3) return false;
            if (ext && BITS(22, 2)) return false;
            KNOWN();
            uint64_t a, b;
            if (!ext) {
                a = rr(c, sf, rn);
                b = shifted(sf, rr(c, sf, rm), BITS(22, 2), BITS(10, 6));
            } else {
                a = rrs(c, sf, rn);
                b = extended(c, rm, BITS(13, 3), BITS(10, 3));
                if (!sf) b = (uint32_t)b;
            }
            if (S) {
                uint64_t r = sf ? (sub ? subs64(c, a, b) : adds64(c, a, b))
                                : (sub ? subs32(c, (uint32_t)a, (uint32_t)b) : adds32(c, (uint32_t)a, (uint32_t)b));
                wr(c, sf, rd, r);
            } else if (ext) {
                wrs(c, sf, rd, sub ? a - b : a + b);
            } else {
                wr(c, sf, rd, sub ? a - b : a + b);
            }
            return true;
        }
        return false;
    }
    int op2 = BITS(21, 4);
    if (BITS(24, 4) == 0x0b) {  // 3-source
        int op31 = BITS(21, 3), o0 = BITS(15, 1), ra = BITS(10, 5);
        if (BITS(29, 2) || !(op31 == 0 || op31 == 1 || op31 == 2 || op31 == 5 || op31 == 6)) return false;
        KNOWN();
        if (op31 == 0) {
            uint64_t p = rr(c, sf, rn) * rr(c, sf, rm), a = rr(c, sf, ra);
            wr(c, sf, rd, o0 ? a - p : a + p);
        } else if (op31 == 1 || op31 == 5) {
            uint64_t p = op31 == 1 ? (uint64_t)((int64_t)(int32_t)rx(c, rn) * (int64_t)(int32_t)rx(c, rm))
                                   : (uint64_t)(uint32_t)rx(c, rn) * (uint64_t)(uint32_t)rx(c, rm);
            wr(c, 1, rd, o0 ? rx(c, ra) - p : rx(c, ra) + p);
        } else if (op31 == 2) {
            wr(c, 1, rd, (uint64_t)(((__int128)(int64_t)rx(c, rn) * (__int128)(int64_t)rx(c, rm)) >> 64));
        } else {
            wr(c, 1, rd, (uint64_t)(((unsigned __int128)rx(c, rn) * rx(c, rm)) >> 64));
        }
        return true;
    }
    if (op2 == 0) {  // add / sub with carry
        int sub = BITS(30, 1), S = BITS(29, 1);
        KNOWN();
        uint64_t a = rr(c, sf, rn), b = rr(c, sf, rm), r;
        uint32_t x = (uint32_t)a, y = (uint32_t)b;
        if (sf) r = sub ? (S ? sbcs64(c, a, b) : sbc64(c, a, b)) : (S ? adcs64(c, a, b) : adc64(c, a, b));
        else r = sub ? (S ? sbcs32(c, x, y) : sbc32(c, x, y)) : (S ? adcs32(c, x, y) : adc32(c, x, y));
        wr(c, sf, rd, r);
        return true;
    }
    if (op2 == 2) {  // conditional compare
        int sub = BITS(30, 1), imm_form = BITS(11, 1), cond = BITS(12, 4), nzcv = BITS(0, 4);
        KNOWN();
        if (cond_true(c, cond)) {
            uint64_t a = rr(c, sf, rn), b = imm_form ? (uint64_t)rm : rr(c, sf, rm);
            if (sf) sub ? subs64(c, a, b) : adds64(c, a, b);
            else sub ? subs32(c, (uint32_t)a, (uint32_t)b) : adds32(c, (uint32_t)a, (uint32_t)b);
        } else {
            c->nzcv = (uint64_t)nzcv << 28;
        }
        return true;
    }
    if (op2 == 4) {  // conditional select
        int op = BITS(30, 1), o2 = BITS(10, 2), cond = BITS(12, 4);
        if (o2 > 1) return false;
        KNOWN();
        uint64_t b = rr(c, sf, rm);
        uint64_t alt = !op ? (o2 ? b + 1 : b) : (o2 ? 0 - b : ~b);
        wr(c, sf, rd, cond_true(c, cond) ? rr(c, sf, rn) : sf ? alt : (uint32_t)alt);
        return true;
    }
    if (op2 != 6) return false;
    int opcode = BITS(10, 6);
    if (BITS(30, 1)) {  // 1-source
        if (rm || opcode > 5 || (opcode == 3 && !sf)) return false;
        KNOWN();
        uint64_t a = rr(c, sf, rn), r;
        uint32_t x = (uint32_t)a;
        switch (opcode) {
        case 0: r = sf ? rbit64(a) : rbit32(x); break;
        case 1: r = sf ? rev16_64(a) : rev16_32(x); break;
        case 2: r = sf ? rev32_64(a) : __builtin_bswap32(x); break;
        case 3: r = __builtin_bswap64(a); break;
        case 4: r = sf ? clz64(a) : clz32(x); break;
        default: r = sf ? cls64(a) : cls32(x); break;
        }
        wr(c, sf, rd, r);
        return true;
    }
    if (opcode >= 16 && opcode <= 23) {  // CRC32 / CRC32C
        int C = BITS(12, 1), sz = BITS(10, 2);
        if ((sz == 3) != (sf != 0)) return false;
        KNOWN();
        uint64_t val = sz == 3 ? rx(c, rm) : (uint32_t)rx(c, rm);
        uint32_t acc = (uint32_t)rx(c, rn);
        wr(c, 0, rd, C ? CRC32C(acc, val, 1 << sz) : CRC32(acc, val, 1 << sz));
        return true;
    }
    if (!(opcode == 2 || opcode == 3 || (opcode >= 8 && opcode <= 11))) return false;
    KNOWN();
    uint64_t a = rr(c, sf, rn), b = rr(c, sf, rm), r;
    uint32_t x = (uint32_t)a, y = (uint32_t)b;
    int s = (int)(b & (size - 1));
    switch (opcode) {
    case 2: r = sf ? udiv64(a, b) : udiv32(x, y); break;
    case 3: r = sf ? sdiv64(a, b) : sdiv32(x, y); break;
    case 8: r = a << s; break;
    case 9: r = a >> s; break;
    case 10: r = sf ? (uint64_t)((int64_t)a >> s) : (uint32_t)((int32_t)x >> s); break;
    default: r = sf ? ROR64(a, s) : ROR32(x, s); break;
    }
    wr(c, sf, rd, r);
    return true;
}

// ---------------------------------------------------------------- FP / AdvSIMD: helpers

// VW: write a whole register, the upper half zeroed when Q=0
static inline void vw(Cpu *c, int Q, int d, u128 v) { c->v[d] = Q ? v : (u128)(uint64_t)v; }
static inline u128 vq(const Cpu *c, int Q, int n) { return Q ? c->v[n] : (u128)(uint64_t)c->v[n]; }

// lane-wise op, all operands the same size (simd_c.same)
static void same(Cpu *c, int op, int sz, int ne, int d, int n, int m, uint64_t bimm, int bidx) {
    sl_gen(c, op, sz, ne, d, sz, 0, 0, n, sz, 0, m, sz, 0, bidx, bimm);
}

// ---------------------------------------------------------------- crypto

static bool crypto_aes(Cpu *c, uint32_t w) {
    int opc = BITS(12, 5);
    if (BITS(22, 2) || opc < 4 || opc > 7) return false;
    KNOWN();
    sv_aes(c, opc - 4, BITS(0, 5), BITS(5, 5));
    return true;
}

static bool crypto_sha3(Cpu *c, uint32_t w) {
    int opc = BITS(12, 3), d = BITS(0, 5), n = BITS(5, 5), m = BITS(16, 5);
    if (BITS(22, 2) || opc > 6) return false;
    KNOWN();
    if (opc < 3) sv_sha1hash(c, opc, d, n, m);
    else if (opc == 3) sv_sha_misc(c, 0, d, n, m);
    else if (opc < 6) sv_sha256hash(c, opc == 4, d, n, m);
    else sv_sha_misc(c, 3, d, n, m);
    return true;
}

static bool crypto_sha2(Cpu *c, uint32_t w) {
    int opc = BITS(12, 5), d = BITS(0, 5), n = BITS(5, 5);
    if (BITS(22, 2) || opc > 2) return false;
    KNOWN();
    sv_sha_misc(c, opc == 0 ? 4 : opc, d, n, 0);
    return true;
}

// ---------------------------------------------------------------- copy / permute / table

static bool scalar_copy(Cpu *c, uint32_t w) {
    int imm5 = BITS(16, 5), d = BITS(0, 5), n = BITS(5, 5);
    if (BITS(29, 1) || BITS(11, 4) || !(imm5 & 15)) return false;
    KNOWN();
    int sz = __builtin_ctz(imm5);
    c->v[d] = lget(&c->v[n], sz, imm5 >> (sz + 1));
    return true;
}

static bool copy_op(Cpu *c, uint32_t w) {
    int Q = BITS(30, 1), op = BITS(29, 1), imm5 = BITS(16, 5), imm4 = BITS(11, 4), d = BITS(0, 5), n = BITS(5, 5);
    if (!(imm5 & 15)) return false;
    int sz = __builtin_ctz(imm5), idx = imm5 >> (sz + 1);
    if (op) {  // INS (element)
        if (!Q) return false;
        KNOWN();
        lset(&c->v[d], sz, idx, lget(&c->v[n], sz, imm4 >> sz));
        return true;
    }
    if (imm4 == 0 || imm4 == 1) {  // DUP (element), DUP (general)
        if (sz == 3 && !Q) return false;
        KNOWN();
        uint64_t x = imm4 ? rx(c, n) : lget(&c->v[n], sz, idx);
        u128 r = 0;
        for (int i = 0; i < 16 >> sz; i++) lset(&r, sz, i, x);
        vw(c, Q, d, r);
        return true;
    }
    if (imm4 == 3) {  // INS (general)
        if (!Q) return false;
        KNOWN();
        lset(&c->v[d], sz, idx, rx(c, n));
        return true;
    }
    if (imm4 == 5) {  // SMOV
        if (sz >= 2 + Q) return false;
        KNOWN();
        wr(c, Q, d, (uint64_t)lsx(lget(&c->v[n], sz, idx), sz));
        return true;
    }
    if (imm4 == 7) {  // UMOV
        if ((Q && sz != 3) || (!Q && sz == 3)) return false;
        KNOWN();
        wr(c, Q, d, lget(&c->v[n], sz, idx));
        return true;
    }
    return false;
}

static bool permute(Cpu *c, uint32_t w) {
    int Q = BITS(30, 1), sz = BITS(22, 2), m = BITS(16, 5), opc = BITS(12, 3), n = BITS(5, 5), d = BITS(0, 5);
    if (opc == 0 || opc == 4 || (sz == 3 && !Q)) return false;
    KNOWN();
    int ne = (8 << Q) >> sz, part = opc >> 2, kind = opc & 3;
    u128 a = c->v[n], b = c->v[m], r = 0;
    for (int i = 0; i < ne; i++) {
        int j, from_b;
        if (kind == 1) {  // UZP
            j = 2 * i + part;
            from_b = j >= ne;
            if (from_b) j -= ne;
        } else if (kind == 2) {  // TRN
            from_b = i & 1;
            j = (i & ~1) + part;
        } else {  // ZIP
            from_b = i & 1;
            j = part * ne / 2 + i / 2;
        }
        lset(&r, sz, i, lget(from_b ? &b : &a, sz, j));
    }
    vw(c, Q, d, r);
    return true;
}

static bool ext_op(Cpu *c, uint32_t w) {
    int Q = BITS(30, 1), m = BITS(16, 5), imm4 = BITS(11, 4), n = BITS(5, 5), d = BITS(0, 5);
    if (BITS(22, 2) || (!Q && imm4 >= 8)) return false;
    KNOWN();
    u128 a = c->v[n], b = c->v[m], r = 0;
    int ne = 8 << Q;
    for (int i = 0; i < ne; i++) {
        int j = imm4 + i;
        lset(&r, 0, i, j < ne ? lget(&a, 0, j) : lget(&b, 0, j - ne));
    }
    vw(c, Q, d, r);
    return true;
}

static bool tbl(Cpu *c, uint32_t w) {
    if (BITS(22, 2)) return false;
    KNOWN();
    sv_tbl(c, BITS(30, 1), BITS(13, 2), BITS(12, 1), BITS(0, 5), BITS(5, 5), BITS(16, 5));
    return true;
}

// ---------------------------------------------------------------- three same

static bool three_same_scalar(Cpu *c, int U, int sz, int opc, int d, int n, int m) {
    int uf = U ? LOP_U : 0;
    if (opc == 1 || opc == 5) {
        KNOWN();
        same(c, opc == 1 ? (U ? LOP_UQADD : LOP_SQADD) : (U ? LOP_UQSUB : LOP_SQSUB), sz, 1, d, n, m, 0, -1);
        return true;
    }
    if (opc == 9 || opc == 11) {
        KNOWN();
        same(c, (opc == 9 ? LOP_QSHL : LOP_QRSHL) | uf, sz, 1, d, n, m, 0, -1);
        return true;
    }
    if (opc == 22) {
        if (sz != 1 && sz != 2) return false;
        KNOWN();
        same(c, U ? LOP_SQRDMULH : LOP_SQDMULH, sz, 1, d, n, m, 0, -1);
        return true;
    }
    if (sz != 3 || !(opc == 6 || opc == 7 || opc == 8 || opc == 10 || opc == 16 || opc == 17)) return false;
    KNOWN();
    uint64_t a = VS64(n), b = VS64(m);
    switch (opc) {
    case 6: c->v[d] = (U ? a > b : (int64_t)a > (int64_t)b) ? ~0ull : 0; break;
    case 7: c->v[d] = (U ? a >= b : (int64_t)a >= (int64_t)b) ? ~0ull : 0; break;
    case 8: case 10: same(c, (opc == 8 ? LOP_SHL : LOP_RSHL) | uf, 3, 1, d, n, m, 0, -1); break;
    case 16: c->v[d] = (uint64_t)(U ? a - b : a + b); break;
    default: c->v[d] = (U ? a == b : (a & b) != 0) ? ~0ull : 0; break;
    }
    return true;
}

// The FP forms, once per precision: F = s / d, the simd.h types of each.
#define FP_FORMS(F, VT, VU, T, SF, SU, SET, UT)                                                                        \
    static inline VT vq_##F(const Cpu *c, int Q, int n) { return (VT)vq(c, Q, n); }                                    \
    static inline void vwf_##F(Cpu *c, int Q, int d, VT v) { vw(c, Q, d, (u128)v); }                                   \
    static void vop_w_##F(Cpu *c, int op, int Q, int d, VT a, VT b, VT acc) {                                          \
        vwf_##F(c, Q, d, vop_##F(c, op, a, b, acc));                                                                   \
    }                                                                                                                  \
    static bool three_same_fp_##F(Cpu *c, uint32_t w, int scalar) {                                                    \
        int Q = BITS(30, 1), U = BITS(29, 1), a_ = BITS(23, 1), m = BITS(16, 5), opc = BITS(11, 5), n = BITS(5, 5),    \
            d = BITS(0, 5);                                                                                            \
        int key = U << 6 | a_ << 5 | opc, cop = -1, fop = -1, pair = -1;                                               \
        switch (key) { /* (U, a, opcode): compares */                                                                  \
        case 0x1c: cop = 0; break;                                                                                     \
        case 0x5c: cop = 1; break;                                                                                     \
        case 0x7c: cop = 2; break;                                                                                     \
        case 0x5d: cop = 3; break;                                                                                     \
        case 0x7d: cop = 4; break;                                                                                     \
        }                                                                                                              \
        if (cop >= 0) {                                                                                                \
            KNOWN();                                                                                                   \
            if (scalar) c->v[d] = (UT)vcmp_##F(c, cop, (VT){SF(n)}, (VT){SF(m)})[0];                                   \
            else vw(c, Q, d, (u128)vcmp_##F(c, cop, vq_##F(c, Q, n), vq_##F(c, Q, m)));                                \
            return true;                                                                                               \
        }                                                                                                              \
        switch (key) { /* the arithmetic, and the pairwise forms */                                                    \
        case 0x18: fop = FOP_MAXNM; break;                                                                             \
        case 0x1a: fop = FOP_ADD; break;                                                                               \
        case 0x1b: fop = FOP_MULX; break;                                                                              \
        case 0x1e: fop = FOP_MAX; break;                                                                               \
        case 0x1f: fop = FOP_RECPS; break;                                                                             \
        case 0x38: fop = FOP_MINNM; break;                                                                             \
        case 0x3a: fop = FOP_SUB; break;                                                                               \
        case 0x3e: fop = FOP_MIN; break;                                                                               \
        case 0x3f: fop = FOP_RSQRTS; break;                                                                            \
        case 0x5b: fop = FOP_MUL; break;                                                                               \
        case 0x5f: fop = FOP_DIV; break;                                                                               \
        case 0x7a: fop = FOP_ABD; break;                                                                               \
        case 0x58: pair = FOP_MAXNM; break;                                                                            \
        case 0x78: pair = FOP_MINNM; break;                                                                            \
        case 0x5a: pair = FOP_ADD; break;                                                                              \
        case 0x5e: pair = FOP_MAX; break;                                                                              \
        case 0x7e: pair = FOP_MIN; break;                                                                              \
        }                                                                                                              \
        if (scalar) {                                                                                                  \
            if (!(key == 0x1b || key == 0x1f || key == 0x3f || key == 0x7a)) return false;                             \
            KNOWN();                                                                                                   \
            T x = fop == FOP_RECPS || fop == FOP_RSQRTS ? neg_##F(SF(n)) : SF(n);                                      \
            SET(d, op_##F(c, fop, x, SF(m), 0));                                                                       \
            return true;                                                                                               \
        }                                                                                                              \
        int fmla = !U && opc == 0x19;                                                                                  \
        if (pair < 0 && !fmla && fop < 0) return false;                                                                \
        KNOWN();                                                                                                       \
        VT A = vq_##F(c, Q, n), B = vq_##F(c, Q, m);                                                                   \
        if (pair >= 0) {                                                                                               \
            int NL = (int)(16 / sizeof(T)), ne = Q ? NL : NL / 2;                                                      \
            VT ev, od;                                                                                                 \
            for (int i = 0; i < NL; i++) {                                                                             \
                int j = 2 * i, k = 2 * i + 1;                                                                          \
                ev[i] = i >= ne ? A[ne % NL] : j < ne ? A[j] : B[j - ne];                                              \
                od[i] = i >= ne ? A[ne % NL] : k < ne ? A[k] : B[k - ne];                                              \
            }                                                                                                          \
            vop_w_##F(c, pair, Q, d, ev, od, (VT){});                                                                  \
        } else if (fmla) { /* FMLA / FMLS: the multiplicand is negated for FMLS */                                     \
            VT acc = vq_##F(c, Q, d);                                                                                  \
            vop_w_##F(c, FOP_MADD, Q, d, acc, a_ ? vneg_##F(A) : A, B);                                                \
        } else {                                                                                                       \
            if (fop == FOP_RECPS || fop == FOP_RSQRTS) A = vneg_##F(A);                                                \
            vop_w_##F(c, fop, Q, d, A, B, (VT){});                                                                     \
        }                                                                                                              \
        return true;                                                                                                   \
    }                                                                                                                  \
    /* two-register misc; FCVTN / FCVTL are in misc2_fp */                                                             \
    static bool misc2_f_##F(Cpu *c, uint32_t w, int scalar) {                                                          \
        int Q = BITS(30, 1), U = BITS(29, 1), a_ = BITS(23, 1), opc = BITS(12, 5), n = BITS(5, 5), d = BITS(0, 5);     \
        int esz = (int)sizeof(T) == 8 ? 3 : 2, ib = 8 * (int)sizeof(T);                                                \
        if (opc >= 12 && opc <= 15) {                                                                                  \
            if (!a_) return false;                                                                                     \
            if (opc == 15) { /* FABS / FNEG */                                                                         \
                if (scalar) return false;                                                                              \
                KNOWN();                                                                                               \
                u128 v = c->v[n], r = 0;                                                                               \
                uint64_t mask = 1ull << (ib - 1);                                                                      \
                for (int i = 0; i < 128 / ib; i++)                                                                     \
                    lset(&r, esz, i, U ? lget(&v, esz, i) ^ mask : lget(&v, esz, i) & ~mask);                          \
                vw(c, Q, d, r);                                                                                        \
                return true;                                                                                           \
            }                                                                                                          \
            int op, swap = 0;                                                                                          \
            if (opc == 12) op = U ? 1 : 2;                                                                             \
            else if (opc == 13) op = U, swap = U;                                                                      \
            else if (!U) op = 2, swap = 1;                                                                             \
            else return false;                                                                                         \
            KNOWN();                                                                                                   \
            VT a = scalar ? (VT){SF(n)} : vq_##F(c, Q, n), b = (VT){};                                                 \
            if (swap) { VT t = a; a = b; b = t; }                                                                      \
            if (scalar) c->v[d] = (UT)vcmp_##F(c, op, a, b)[0];                                                        \
            else vw(c, Q, d, (u128)vcmp_##F(c, op, a, b));                                                             \
            return true;                                                                                               \
        }                                                                                                              \
        if (opc == 31) {                                                                                               \
            if (!a_) return false;                                                                                     \
            if (U) {                                                                                                   \
                if (scalar) return false;                                                                              \
                KNOWN();                                                                                               \
                VT x = vq_##F(c, Q, n);                                                                                \
                vop_w_##F(c, FOP_SQRT, Q, d, x, x, (VT){});                                                            \
                return true;                                                                                           \
            }                                                                                                          \
            if (!scalar) return false;                                                                                 \
            KNOWN();                                                                                                   \
            SET(d, recpx_##F(c, SF(n)));                                                                               \
            return true;                                                                                               \
        }                                                                                                              \
        if (opc == 24 || opc == 25) { /* FRINT* */                                                                     \
            if (scalar) return false;                                                                                  \
            static const int8_t rms[8] = {0, 2, 1, 3, 4, 5, -1, 6};                                                    \
            int rm = rms[U << 2 | a_ << 1 | (opc & 1)];                                                                \
            if (rm < 0) return false;                                                                                  \
            KNOWN();                                                                                                   \
            vwf_##F(c, Q, d, vfrint_##F(c, vq_##F(c, Q, n), rm));                                                      \
            return true;                                                                                               \
        }                                                                                                              \
        if (opc == 26 || opc == 27 || (opc == 28 && !a_)) { /* FCVT[NPMZA][SU] */                                      \
            int rm = opc == 26 ? a_ : opc == 27 ? 2 + a_ : 4;                                                          \
            KNOWN();                                                                                                   \
            if (scalar) c->v[d] = (UT)toint_##F(c, SF(n), rm, 0, ib, U);                                               \
            else vw(c, Q, d, (u128)vtoint_##F(c, vq_##F(c, Q, n), rm, 0, U));                                          \
            return true;                                                                                               \
        }                                                                                                              \
        if (opc == 28) { /* URECPE / URSQRTE */                                                                        \
            if (scalar || esz != 2) return false;                                                                      \
            KNOWN();                                                                                                   \
            same(c, U ? LOP_URSQRTE : LOP_URECPE, 2, (8 << Q) >> 2, d, n, -1, 0, -1);                                  \
            return true;                                                                                               \
        }                                                                                                              \
        if (opc == 29) {                                                                                               \
            KNOWN();                                                                                                   \
            if (!a_) { /* SCVTF / UCVTF */                                                                             \
                if (scalar) SET(d, fromint_##F(c, SU(n), ib, U, 0));                                                   \
                else vwf_##F(c, Q, d, vfromint_##F(c, VREG(VU, n), 0, U));                                             \
            } else if (scalar) { /* FRECPE / FRSQRTE */                                                                \
                SET(d, U ? rsqrte_##F(c, SF(n)) : recpe_##F(c, SF(n)));                                                \
            } else {                                                                                                   \
                VT x = vq_##F(c, Q, n);                                                                                \
                vwf_##F(c, Q, d, U ? vrsqrte_##F(c, x) : vrecpe_##F(c, x));                                            \
            }                                                                                                          \
            return true;                                                                                               \
        }                                                                                                              \
        return false;                                                                                                  \
    }                                                                                                                  \
    /* SCVTF / UCVTF and FCVTZS / FCVTZU, fixed point (vector and scalar SIMD) */                                      \
    static void shift_fcvt_##F(Cpu *c, int Q, int U, int opc, int scalar, int fb, int n, int d) {                      \
        int ib = 8 * (int)sizeof(T);                                                                                   \
        if (opc == 28) {                                                                                               \
            if (scalar) SET(d, fromint_##F(c, SU(n), ib, U, fb));                                                      \
            else vwf_##F(c, Q, d, vfromint_##F(c, VREG(VU, n), fb, U));                                                \
        } else {                                                                                                       \
            if (scalar) c->v[d] = (UT)toint_##F(c, SF(n), 3, fb, ib, U);                                               \
            else vw(c, Q, d, (u128)vtoint_##F(c, vq_##F(c, Q, n), 3, fb, U));                                          \
        }                                                                                                              \
    }                                                                                                                  \
    /* FMLA / FMLS / FMUL / FMULX by element */                                                                        \
    static void indexed_##F(Cpu *c, int Q, int U, int opc, int scalar, int idx, int m, int n, int d) {                 \
        if (scalar) {                                                                                                  \
            T el = VREG(VT, m)[idx];                                                                                   \
            if (opc == 9) {                                                                                            \
                SET(d, op_##F(c, U ? FOP_MULX : FOP_MUL, SF(n), el, 0));                                               \
            } else {                                                                                                   \
                T x = opc == 1 ? SF(n) : neg_##F(SF(n));                                                               \
                SET(d, op_##F(c, FOP_MADD, SF(d), x, el));                                                             \
            }                                                                                                          \
            return;                                                                                                    \
        }                                                                                                              \
        VT el = vsplat_##F(VREG(VT, m), idx, Q), x = vq_##F(c, Q, n);                                                  \
        if (opc == 9) {                                                                                                \
            vop_w_##F(c, U ? FOP_MULX : FOP_MUL, Q, d, x, el, (VT){});                                                 \
        } else {                                                                                                       \
            VT acc = vq_##F(c, Q, d);                                                                                  \
            vop_w_##F(c, FOP_MADD, Q, d, acc, opc == 1 ? x : vneg_##F(x), el);                                         \
        }                                                                                                              \
    }

FP_FORMS(s, vf32, vu32, float, VSF32, VS32, FP_SETS, uint32_t)
FP_FORMS(d, vf64, vu64, double, VSF64, VS64, FP_SETD, uint64_t)

static bool three_same(Cpu *c, uint32_t w, int scalar) {
    int Q = BITS(30, 1), U = BITS(29, 1), sz = BITS(22, 2), m = BITS(16, 5), opc = BITS(11, 5), n = BITS(5, 5),
        d = BITS(0, 5);
    if (opc >= 24) {
        if (!scalar && (sz & 1) && !Q) return false;
        return (sz & 1) ? three_same_fp_d(c, w, scalar) : three_same_fp_s(c, w, scalar);
    }
    if (scalar) return three_same_scalar(c, U, sz, opc, d, n, m);
    if (sz == 3 && !Q && opc != 3) return false;
    if (sz == 3 && (opc == 0 || opc == 2 || opc == 4 || (opc >= 12 && opc <= 15))) return false;
    if (sz == 3 && opc >= 18 && opc != 23) return false;
    if (opc == 19 && U && sz) return false;
    if (opc == 23 && U) return false;
    if (opc == 22 && sz != 1 && sz != 2) return false;
    KNOWN();
    int ne = (8 << Q) >> sz, uf = U ? LOP_U : 0;
    switch (opc) {
    case 0: same(c, LOP_HADD | uf, sz, ne, d, n, m, 0, -1); return true;
    case 2: same(c, LOP_RHADD | uf, sz, ne, d, n, m, 0, -1); return true;
    case 4: same(c, LOP_HSUB | uf, sz, ne, d, n, m, 0, -1); return true;
    case 3: {  // AND BIC ORR ORN / EOR BSL BIT BIF
        u128 a = c->v[n], b = c->v[m], o = c->v[d], r;
        if (!U) r = sz == 0 ? a & b : sz == 1 ? a & ~b : sz == 2 ? a | b : a | ~b;
        else r = sz == 0 ? a ^ b : sz == 1 ? (o & a) | (~o & b) : sz == 2 ? (o & ~b) | (a & b) : (o & b) | (a & ~b);
        vw(c, Q, d, r);
        return true;
    }
    case 8: case 9: case 10: case 11: {
        static const int16_t sh[4] = {LOP_SHL, LOP_QSHL, LOP_RSHL, LOP_QRSHL};
        same(c, sh[opc - 8] | uf, sz, ne, d, n, m, 0, -1);
        return true;
    }
    case 19:
        if (U) { same(c, LOP_PMUL, 0, ne, d, n, m, 0, -1); return true; }
        break;
    case 22: same(c, U ? LOP_SQRDMULH : LOP_SQDMULH, sz, ne, d, n, m, 0, -1); return true;
    }
    u128 a = c->v[n], b = c->v[m], o = c->v[d], r = 0;
    for (int i = 0; i < ne; i++) {
        uint64_t x, y, v = 0, acc = lget(&o, sz, i);
        if (opc == 20 || opc == 21 || opc == 23) {  // pairwise: over n's lanes, then m's
            int j = 2 * i;
            x = j < ne ? lget(&a, sz, j) : lget(&b, sz, j - ne);
            y = j + 1 < ne ? lget(&a, sz, j + 1) : lget(&b, sz, j + 1 - ne);
        } else {
            x = lget(&a, sz, i);
            y = lget(&b, sz, i);
        }
        int64_t sx = lsx(x, sz), sy = lsx(y, sz);
        int gt = U ? x > y : sx > sy, lt = U ? x < y : sx < sy;
        switch (opc) {
        case 1: v = U ? sat_u((__int128)x + y, sz) : sat_s((__int128)sx + sy, sz); break;
        case 5: v = U ? sat_u((__int128)x - y, sz) : sat_s((__int128)sx - sy, sz); break;
        case 6: v = gt ? ~0ull : 0; break;
        case 7: v = !lt ? ~0ull : 0; break;
        case 12: case 20: v = gt ? x : y; break;
        case 13: case 21: v = lt ? x : y; break;
        case 14: v = gt ? x - y : y - x; break;
        case 15: v = acc + (gt ? x - y : y - x); break;
        case 16: v = U ? x - y : x + y; break;
        case 17: v = (U ? x == y : (x & y) != 0) ? ~0ull : 0; break;
        case 18: v = U ? acc - x * y : acc + x * y; break;
        case 19: v = x * y; break;
        case 23: v = x + y; break;
        }
        lset(&r, sz, i, v);
    }
    vw(c, Q, d, r);
    return true;
}

// ---------------------------------------------------------------- three different

static bool three_diff(Cpu *c, uint32_t w, int scalar) {
    int Q = BITS(30, 1), U = BITS(29, 1), sz = BITS(22, 2), m = BITS(16, 5), opc = BITS(12, 4), n = BITS(5, 5),
        d = BITS(0, 5);
    static const int16_t ops[15] = {LOP_ADDL, 0, LOP_SUBL, 0, 0, LOP_ABAL, 0, LOP_ABDL, LOP_MLAL, LOP_SQDMLAL,
                                    LOP_MLSL, LOP_SQDMLSL, LOP_MULL, LOP_SQDMULL, LOP_PMULL};
    if (scalar) {
        if (U || !(opc == 9 || opc == 11 || opc == 13) || (sz != 1 && sz != 2)) return false;
        KNOWN();
        sl_gen(c, ops[opc], sz, 1, d, sz + 1, 0, 0, n, sz, 0, m, sz, 0, -1, 0);
        return true;
    }
    if (opc == 14) {  // PMULL
        if (U) return false;
        if (sz == 3) {
            KNOWN();
            sl_pmull64(c, Q, d, n, m);
            return true;
        }
        if (sz) return false;
    }
    if (sz == 3 || opc == 15) return false;
    int ne = 8 >> sz, off = Q * ne;
    if (opc == 4 || opc == 6) {  // (R)ADDHN / (R)SUBHN
        static const int16_t hn[4] = {LOP_ADDHN, LOP_RADDHN, LOP_SUBHN, LOP_RSUBHN};
        KNOWN();
        sl_gen(c, hn[(opc == 6) * 2 + U], sz, ne, d, sz, off, Q, n, sz + 1, 0, m, sz + 1, 0, -1, 0);
        return true;
    }
    if (opc == 1 || opc == 3) {  // wide
        KNOWN();
        sl_gen(c, (opc == 1 ? LOP_ADDW : LOP_SUBW) | (U ? LOP_U : 0), sz, ne, d, sz + 1, 0, 0, n, sz + 1, 0, m, sz,
               off, -1, 0);
        return true;
    }
    int sqd = opc == 9 || opc == 11 || opc == 13;
    if (sqd && (U || (sz != 1 && sz != 2))) return false;
    KNOWN();
    int op = ops[opc] | (U && !sqd && opc != 14 ? LOP_U : 0);
    sl_gen(c, op, sz, ne, d, sz + 1, 0, 0, n, sz, off, m, sz, off, -1, 0);
    return true;
}

// ---------------------------------------------------------------- two-register misc

static bool misc2_scalar(Cpu *c, int U, int sz, int opc, int d, int n) {
    if (opc == 3 || opc == 7) {
        KNOWN();
        int op = opc == 3 ? (U ? LOP_USQADD : LOP_SUQADD) : (U ? LOP_SQNEG : LOP_SQABS);
        same(c, op, sz, 1, d, n, -1, 0, -1);
        return true;
    }
    if (opc == 18 || opc == 20) {
        if (sz == 3 || (opc == 18 && !U)) return false;
        KNOWN();
        int op = opc == 18 ? LOP_SQXTUN : U ? LOP_UQXTN : LOP_SQXTN;
        sl_gen(c, op, sz, 1, d, sz, 0, 0, n, sz + 1, 0, -1, 0, 0, -1, 0);
        return true;
    }
    if (sz != 3 || !(opc == 8 || opc == 9 || (opc == 10 && !U) || opc == 11)) return false;
    KNOWN();
    uint64_t a = VS64(n);
    int64_t sa = (int64_t)a;
    switch (opc) {
    case 8: c->v[d] = (U ? sa >= 0 : sa > 0) ? ~0ull : 0; break;
    case 9: c->v[d] = (U ? sa <= 0 : sa == 0) ? ~0ull : 0; break;
    case 10: c->v[d] = sa < 0 ? ~0ull : 0; break;
    default: c->v[d] = (uint64_t)(U || sa < 0 ? 0 - a : a); break;
    }
    return true;
}

static bool misc2_fp(Cpu *c, uint32_t w, int scalar) {
    int Q = BITS(30, 1), U = BITS(29, 1), a_ = BITS(23, 1), sz = BITS(22, 1), opc = BITS(12, 5), n = BITS(5, 5),
        d = BITS(0, 5);
    if (opc == 22 || opc == 23) {  // FCVTN / FCVTL / FCVTXN
        if (a_) return false;
        if (opc == 22 && U) {
            if (!sz) return false;
            KNOWN();
            if (scalar) FP_SETS(d, simd_d2s_odd(c, VSF64(n)));
            else sv_fcvtn(c, 1, Q, 1, d, n);
            return true;
        }
        if (scalar || U) return false;
        KNOWN();
        if (opc == 22) sv_fcvtn(c, sz, Q, 0, d, n);
        else sv_fcvtl(c, sz, Q, d, n);
        return true;
    }
    if (!scalar && sz && !Q) return false;
    return sz ? misc2_f_d(c, w, scalar) : misc2_f_s(c, w, scalar);
}

static bool misc2(Cpu *c, uint32_t w, int scalar) {
    int Q = BITS(30, 1), U = BITS(29, 1), sz = BITS(22, 2), opc = BITS(12, 5), n = BITS(5, 5), d = BITS(0, 5);
    if (opc >= 24 || opc == 22 || opc == 23 || (opc >= 12 && opc <= 15)) return misc2_fp(c, w, scalar);
    if (scalar) return misc2_scalar(c, U, sz, opc, d, n);
    int ne = (8 << Q) >> sz;
    if (opc == 0 || (opc == 1 && !U)) {  // REV64 / REV32 / REV16
        int gsz = opc == 1 ? 1 : U ? 2 : 3;
        if (sz >= gsz) return false;
        KNOWN();
        int es = 1 << sz, gb = 1 << gsz;
        u128 a = c->v[n], r = 0;
        for (int i = 0; i < 16; i++) {
            int g = i / gb * gb, o = i % gb, e = o / es, b = o % es;
            lset(&r, 0, i, lget(&a, 0, g + (gb / es - 1 - e) * es + b));
        }
        vw(c, Q, d, r);
        return true;
    }
    if (sz == 3 && !Q && opc != 18 && opc != 20 && opc != 19) return false;
    if (opc == 2 || opc == 6) {
        if (sz == 3) return false;
        KNOWN();
        sl_addlp(c, U, opc == 6, Q, sz, d, n);
        return true;
    }
    if (opc == 3 || opc == 7) {
        KNOWN();
        int op = opc == 3 ? (U ? LOP_USQADD : LOP_SUQADD) : (U ? LOP_SQNEG : LOP_SQABS);
        same(c, op, sz, ne, d, n, -1, 0, -1);
        return true;
    }
    if (opc == 4) {
        if (sz == 3) return false;
        KNOWN();
        same(c, U ? LOP_CLZ : LOP_CLS, sz, ne, d, n, -1, 0, -1);
        return true;
    }
    if (opc == 5) {
        if (!U ? sz != 0 : sz > 1) return false;
        KNOWN();
        if (!U) same(c, LOP_CNT, 0, ne, d, n, -1, 0, -1);
        else if (sz == 0) vw(c, Q, d, ~c->v[n]);
        else same(c, LOP_RBIT, 0, 8 << Q, d, n, -1, 0, -1);
        return true;
    }
    if (opc == 8 || opc == 9 || (opc == 10 && !U) || opc == 11) {
        KNOWN();
        u128 a = c->v[n], r = 0;
        for (int i = 0; i < ne; i++) {
            uint64_t x = lget(&a, sz, i), v;
            int64_t sx = lsx(x, sz);
            if (opc == 8) v = (U ? sx >= 0 : sx > 0) ? ~0ull : 0;
            else if (opc == 9) v = (U ? sx <= 0 : sx == 0) ? ~0ull : 0;
            else if (opc == 10) v = sx < 0 ? ~0ull : 0;
            else v = U || sx < 0 ? 0 - x : x;
            lset(&r, sz, i, v);
        }
        vw(c, Q, d, r);
        return true;
    }
    if (opc == 18 || opc == 20) {  // XTN / SQXTUN / SQXTN / UQXTN
        if (sz == 3) return false;
        KNOWN();
        int op = opc == 18 ? (U ? LOP_SQXTUN : LOP_XTN) : (U ? LOP_UQXTN : LOP_SQXTN);
        ne = 8 >> sz;
        sl_gen(c, op, sz, ne, d, sz, Q * ne, Q, n, sz + 1, 0, -1, 0, 0, -1, 0);
        return true;
    }
    if (opc == 19 && U) {  // SHLL
        if (sz == 3) return false;
        KNOWN();
        ne = 8 >> sz;
        sl_gen(c, LOP_SHLL, sz, ne, d, sz + 1, 0, 0, n, sz, Q * ne, -1, 0, 0, -1, 0);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- across lanes / pairwise

static bool across(Cpu *c, uint32_t w) {
    int Q = BITS(30, 1), U = BITS(29, 1), sz = BITS(22, 2), opc = BITS(12, 5), n = BITS(5, 5), d = BITS(0, 5);
    if (opc == 12 || opc == 15) {
        if (!U || !Q || (sz & 1)) return false;
        KNOWN();
        int fop = opc == 12 ? (sz >> 1 ? FOP_MINNM : FOP_MAXNM) : (sz >> 1 ? FOP_MIN : FOP_MAX);
        sv_fred_s(c, fop, d, n);
        return true;
    }
    int op = opc == 3 ? 1 : opc == 10 ? 2 : opc == 26 ? 3 : opc == 27 ? 0 : -1;
    if (op < 0 || (op == 0 && U) || sz == 3 || (sz == 2 && !Q)) return false;
    KNOWN();
    sl_across(c, op, U, Q, sz, d, n);
    return true;
}

static bool scalar_pairwise(Cpu *c, uint32_t w) {
    int U = BITS(29, 1), sz = BITS(22, 2), opc = BITS(12, 5), n = BITS(5, 5), d = BITS(0, 5);
    if (!U) {
        if (opc != 27 || sz != 3) return false;
        KNOWN();
        c->v[d] = (uint64_t)(VS64(n) + VHI64(n));  // ADDP
        return true;
    }
    int hi = sz >> 1, fop = opc == 12 ? (hi ? FOP_MINNM : FOP_MAXNM) : opc == 13 && !hi ? FOP_ADD
                          : opc == 15 ? (hi ? FOP_MIN : FOP_MAX) : -1;
    if (fop < 0) return false;
    KNOWN();
    if (sz & 1) FP_SETD(d, pair_d(c, fop, VREG(vf64, n)[0], VREG(vf64, n)[1]));
    else FP_SETS(d, pair_s(c, fop, VREG(vf32, n)[0], VREG(vf32, n)[1]));
    return true;
}

// ---------------------------------------------------------------- modified immediate

static uint64_t fp_expand_imm(int imm8, int N) {  // VFPExpandImm
    int E = N == 32 ? 8 : 11, F = N - E - 1;
    uint64_t sign = imm8 >> 7, b6 = (imm8 >> 6) & 1;
    uint64_t exp = ((b6 ^ 1) << (E - 1)) | ((b6 ? (1ull << (E - 3)) - 1 : 0) << 2) | ((imm8 >> 4) & 3);
    uint64_t frac = (uint64_t)(imm8 & 15) << (F - 4);
    return (sign << (N - 1)) | (exp << F) | frac;
}

static uint64_t simd_expand(int op, int cmode, uint64_t imm8) {
    uint64_t v;
    switch (cmode >> 1) {
    case 0: return (imm8 << 32) | imm8;
    case 1: return (imm8 << 40) | (imm8 << 8);
    case 2: return (imm8 << 48) | (imm8 << 16);
    case 3: return (imm8 << 56) | (imm8 << 24);
    case 4: return imm8 * 0x0001000100010001ull;
    case 5: return (imm8 << 8) * 0x0001000100010001ull;
    case 6:
        v = !(cmode & 1) ? (imm8 << 8) | 0xff : (imm8 << 16) | 0xffff;
        return (v << 32) | v;
    default:
        if (!(cmode & 1) && !op) return imm8 * 0x0101010101010101ull;
        if (!(cmode & 1)) {
            v = 0;
            for (int i = 0; i < 8; i++)
                if ((imm8 >> i) & 1) v |= 0xffull << (8 * i);
            return v;
        }
        if (!op) {
            v = fp_expand_imm((int)imm8, 32);
            return (v << 32) | v;
        }
        return fp_expand_imm((int)imm8, 64);
    }
}

static bool modimm(Cpu *c, uint32_t w) {
    int Q = BITS(30, 1), op = BITS(29, 1), cmode = BITS(12, 4), d = BITS(0, 5);
    if (BITS(11, 1) || (cmode == 15 && op && !Q)) return false;
    KNOWN();
    uint64_t imm = simd_expand(op, cmode, (BITS(16, 3) << 5) | BITS(5, 5));
    if (cmode < 12 && (cmode & 1)) {  // ORR / BIC
        u128 v = c->v[d], both = (u128)imm | ((u128)imm << 64);  // (in each half)
        vw(c, Q, d, op ? v & ~both : v | both);
        return true;
    }
    if (op && cmode != 14 && cmode != 15) imm = ~imm;  // MVNI
    c->v[d] = Q ? (u128)imm | ((u128)imm << 64) : (u128)imm;
    return true;
}

// ---------------------------------------------------------------- shift by immediate

static bool shift_imm(Cpu *c, uint32_t w, int scalar) {
    int Q = BITS(30, 1), U = BITS(29, 1), immh = BITS(19, 4), immb = BITS(16, 3), opc = BITS(11, 5), n = BITS(5, 5),
        d = BITS(0, 5);
    if (!immh) return false;
    int sz = 31 - __builtin_clz(immh), es = 8 << sz, ih = (immh << 3) | immb, rsh = 2 * es - ih, lsh = ih - es;
    int uf = U ? LOP_U : 0;
    if (scalar) Q = 1;
    int ne = scalar ? 1 : (8 << Q) >> sz;
    if (opc == 28 || opc == 31) {  // fixed-point conversions
        if (sz < 2 || (sz == 3 && !Q)) return false;
        KNOWN();
        if (sz == 3) shift_fcvt_d(c, Q, U, opc, scalar, rsh, n, d);
        else shift_fcvt_s(c, Q, U, opc, scalar, rsh, n, d);
        return true;
    }
    if (opc >= 16 && opc <= 19) {  // narrowing
        if (sz == 3) return false;
        static const int16_t ops[4][2] = {{LOP_SHRN, LOP_QSHRUN}, {LOP_RSHRN, LOP_QRSHRUN},
                                          {LOP_QSHRN, LOP_QSHRN | LOP_U}, {LOP_QRSHRN, LOP_QRSHRN | LOP_U}};
        int op = ops[opc - 16][U];
        ne = scalar ? 1 : 8 >> sz;
        if (scalar && (op == LOP_SHRN || op == LOP_RSHRN)) return false;
        KNOWN();
        int part = scalar ? 0 : Q;
        sl_gen(c, op, sz, ne, d, sz, part * ne, part, n, sz + 1, 0, -1, 0, 0, -1, rsh);
        return true;
    }
    if (opc == 20) {  // SSHLL / USHLL
        if (scalar || sz == 3) return false;
        KNOWN();
        ne = 8 >> sz;
        sl_gen(c, LOP_SHLLI | uf, sz, ne, d, sz + 1, 0, 0, n, sz, Q * ne, -1, 0, 0, -1, lsh);
        return true;
    }
    if (sz == 3 && !Q) return false;
    if (scalar && sz != 3 && opc != 12 && opc != 14) return false;
    int op;
    switch (opc) {
    case 0: case 2: op = -1; break;  // SSHR / USHR, SSRA / USRA: below
    case 4: op = LOP_RSHRI | uf; break;
    case 6: op = LOP_RSRAI | uf; break;
    case 8: if (!U) return false; op = LOP_SRI; break;
    case 10: op = U ? LOP_SLI : -1; break;  // SHL: below
    case 12: if (!U) return false; op = LOP_QSHLUI; break;
    case 14: op = LOP_QSHLI | uf; break;
    default: return false;
    }
    KNOWN();
    if (op >= 0) {
        same(c, op, sz, ne, d, n, -1, opc == 4 || opc == 6 || opc == 8 ? rsh : lsh, -1);
        return true;
    }
    u128 a = c->v[n], o = c->v[d], r = 0;
    for (int i = 0; i < ne; i++) {
        uint64_t x = lget(&a, sz, i), v;
        if (opc == 10) v = x << lsh;
        else if (U) v = rsh >= es ? 0 : x >> rsh;
        else v = (uint64_t)(lsx(x, sz) >> (rsh < es - 1 ? rsh : es - 1));
        if (opc == 2) v += lget(&o, sz, i);
        lset(&r, sz, i, v);
    }
    vw(c, Q, d, r);
    return true;
}

// ---------------------------------------------------------------- indexed element

static bool indexed(Cpu *c, uint32_t w, int scalar) {
    int Q = BITS(30, 1), U = BITS(29, 1), sz = BITS(22, 2), L = BITS(21, 1), M = BITS(20, 1), rm = BITS(16, 4),
        opc = BITS(12, 4), H = BITS(11, 1), n = BITS(5, 5), d = BITS(0, 5);
    int idx, m;
    if ((opc == 1 || opc == 5 || opc == 9) && !(U && opc != 9)) {  // FP
        if (sz < 2) return false;
        int fsz = sz & 1;
        if (fsz && L) return false;
        idx = fsz ? H : (H << 1) | L;
        m = (M << 4) | rm;
        if (!scalar && fsz && !Q) return false;
        KNOWN();
        if (fsz) indexed_d(c, Q, U, opc, scalar, idx, m, n, d);
        else indexed_s(c, Q, U, opc, scalar, idx, m, n, d);
        return true;
    }
    if (sz == 1) idx = (H << 2) | (L << 1) | M, m = rm;
    else if (sz == 2) idx = (H << 1) | L, m = (M << 4) | rm;
    else return false;
    if (scalar) {
        int op = U ? -1 : opc == 3 ? LOP_SQDMLAL : opc == 7 ? LOP_SQDMLSL : opc == 11 ? LOP_SQDMULL
                        : opc == 12 ? LOP_SQDMULH : opc == 13 ? LOP_SQRDMULH : -1;
        if (op < 0) return false;
        KNOWN();
        int wide = opc == 12 || opc == 13 ? sz : sz + 1;
        sl_gen(c, op, sz, 1, d, wide, 0, 0, n, sz, 0, m, sz, 0, idx, 0);
        return true;
    }
    int ne = (8 << Q) >> sz;
    int mul = (!U && opc == 8) || (U && (opc == 0 || opc == 4));  // MUL, MLA, MLS
    int dmulh = !U && (opc == 12 || opc == 13);
    int lng = opc == 2 ? LOP_MLAL : opc == 6 ? LOP_MLSL : opc == 10 ? LOP_MULL : opc == 3 ? LOP_SQDMLAL
              : opc == 7 ? LOP_SQDMLSL : opc == 11 ? LOP_SQDMULL : -1;
    int sqd = opc == 3 || opc == 7 || opc == 11;
    if (!mul && !dmulh && (lng < 0 || (U && sqd))) return false;
    KNOWN();
    if (mul) {
        u128 a = c->v[n], b = c->v[m], o = c->v[d], r = 0;
        uint64_t el = lget(&b, sz, idx);
        for (int i = 0; i < ne; i++) {
            uint64_t p = lget(&a, sz, i) * el;
            lset(&r, sz, i, !U ? p : opc == 0 ? lget(&o, sz, i) + p : lget(&o, sz, i) - p);
        }
        vw(c, Q, d, r);
    } else if (dmulh) {
        same(c, opc == 12 ? LOP_SQDMULH : LOP_SQRDMULH, sz, ne, d, n, m, 0, idx);
    } else {
        ne = 8 >> sz;
        sl_gen(c, lng | (U && !sqd ? LOP_U : 0), sz, ne, d, sz + 1, 0, 0, n, sz, Q * ne, m, sz, 0, idx, 0);
    }
    return true;
}

// ---------------------------------------------------------------- scalar FP

static bool fp_dp3(Cpu *c, uint32_t w) {
    int t = BITS(22, 2), o1 = BITS(21, 1), o0 = BITS(15, 1);
    int d = BITS(0, 5), n = BITS(5, 5), m = BITS(16, 5), a = BITS(10, 5);
    if (t > 1) return false;
    KNOWN();
    // FMADD 00, FMSUB 01 (-n), FNMADD 10 (-a, -n), FNMSUB 11 (-a)
    if (t) fp_fma_d(c, o1, o1 ^ o0, d, n, m, a);
    else fp_fma_s(c, o1, o1 ^ o0, d, n, m, a);
    return true;
}

static bool fp_dp2(Cpu *c, uint32_t w) {
    int t = BITS(22, 2), opc = BITS(12, 4), d = BITS(0, 5), n = BITS(5, 5), m = BITS(16, 5);
    static const int fops[9] = {FOP_MUL, FOP_DIV, FOP_ADD, FOP_SUB, FOP_MAX, FOP_MIN, FOP_MAXNM, FOP_MINNM, FOP_NMUL};
    if (t > 1 || opc > 8) return false;
    KNOWN();
    if (t) fp_op_d(c, fops[opc], d, n, m);
    else fp_op_s(c, fops[opc], d, n, m);
    return true;
}

static bool fp_dp1(Cpu *c, uint32_t w) {
    int t = BITS(22, 2), opc = BITS(15, 6), d = BITS(0, 5), n = BITS(5, 5);
    if (t == 3) {  // half source: only FCVT
        if (opc != 4 && opc != 5) return false;
        KNOWN();
        if (opc == 4) FP_SETS(d, simd_h2s(c, VS16(n)));
        else FP_SETD(d, simd_h2d(c, VS16(n)));
        return true;
    }
    if (t == 2) return false;
    uint64_t sign = t ? 0x8000000000000000ull : 0x80000000ull;
    if (opc <= 2) {  // FMOV, FABS, FNEG
        KNOWN();
        uint64_t v = t ? VS64(n) : VS32(n);
        c->v[d] = opc == 0 ? v : opc == 1 ? v & ~sign : v ^ sign;
        return true;
    }
    if (opc == 3) {
        KNOWN();
        if (t) fp_op_d(c, FOP_SQRT, d, n, n);
        else fp_op_s(c, FOP_SQRT, d, n, n);
        return true;
    }
    if (opc == 4 || opc == 5 || opc == 7) {  // FCVT
        int to = opc == 4 ? 0 : opc == 5 ? 1 : 3;
        if (to == t) return false;
        KNOWN();
        if (to == 3) c->v[d] = t ? simd_dd2h(c, VSF64(n)) : simd_s2h(c, VSF32(n));
        else if (to) FP_SETD(d, simd_s2d(c, VSF32(n)));
        else FP_SETS(d, simd_d2s(c, VSF64(n)));
        return true;
    }
    static const int8_t rms[8] = {0, 1, 2, 3, 4, -1, 5, 6};  // FRINT*: opc 8..15
    if (opc < 8 || opc > 15 || rms[opc - 8] < 0) return false;
    KNOWN();
    if (t) FP_SETD(d, frint_d(c, VSF64(n), rms[opc - 8]));
    else FP_SETS(d, frint_s(c, VSF32(n), rms[opc - 8]));
    return true;
}

static uint64_t fcmp(Cpu *c, int t, int n, int m) {  // m < 0: against zero
    if (t) return cmp_d(c, VSF64(n), m < 0 ? 0 : VSF64(m));
    return cmp_s(c, VSF32(n), m < 0 ? 0 : VSF32(m));
}

// FCMP, FCCMP, FCSEL, FMOV (immediate)
static bool fp_flags(Cpu *c, uint32_t w, int op3) {
    int t = BITS(22, 2), d = BITS(0, 5), n = BITS(5, 5), m = BITS(16, 5), cnd = BITS(12, 4);
    if (t > 1) return false;
    if ((op3 & 0xf) == 8) {  // FCMP
        if (BITS(14, 2) || BITS(0, 3)) return false;
        KNOWN();
        c->nzcv = fcmp(c, t, n, BITS(3, 1) ? -1 : m);
    } else if ((op3 & 7) == 4) {  // FMOV (immediate)
        if (n) return false;
        KNOWN();
        c->v[d] = fp_expand_imm(BITS(13, 8), 32 << t);
    } else if ((op3 & 3) == 1) {  // FCCMP
        KNOWN();
        c->nzcv = cond_true(c, cnd) ? fcmp(c, t, n, m) : (uint64_t)BITS(0, 4) << 28;
    } else {  // FCSEL
        KNOWN();
        int r = cond_true(c, cnd) ? n : m;
        c->v[d] = t ? (uint64_t)VS64(r) : (uint64_t)VS32(r);
    }
    return true;
}

static void cvt_from_int(Cpu *c, int t, int d, uint64_t v, int ib, int uns, int fb) {
    if (t) FP_SETD(d, fromint_d(c, v, ib, uns, fb));
    else FP_SETS(d, fromint_s(c, v, ib, uns, fb));
}
static uint64_t cvt_to_int(Cpu *c, int t, int n, int rm, int fb, int ib, int uns) {
    return t ? toint_d(c, VSF64(n), rm, fb, ib, uns) : toint_s(c, VSF32(n), rm, fb, ib, uns);
}

static bool fp_fixed(Cpu *c, uint32_t w) {
    int sf = BITS(31, 1), t = BITS(22, 2), rmode = BITS(19, 2), opc = BITS(16, 3), scale = BITS(10, 6), n = BITS(5, 5),
        d = BITS(0, 5);
    if (t > 1 || (!sf && scale < 32)) return false;
    int fb = 64 - scale, ib = sf ? 64 : 32;
    if (rmode == 0 && (opc == 2 || opc == 3)) {
        KNOWN();
        cvt_from_int(c, t, d, rr(c, sf, n), ib, opc & 1, fb);
        return true;
    }
    if (rmode == 3 && opc <= 1) {
        KNOWN();
        wr(c, sf, d, cvt_to_int(c, t, n, 3, fb, ib, opc));
        return true;
    }
    return false;
}

static bool fp_int(Cpu *c, uint32_t w) {
    int sf = BITS(31, 1), t = BITS(22, 2), rmode = BITS(19, 2), opc = BITS(16, 3), n = BITS(5, 5), d = BITS(0, 5);
    if (opc == 6 || opc == 7) {  // FMOV
        if (t == 2 && sf && rmode == 1) {
            KNOWN();
            if (opc == 6) wr(c, 1, d, VHI64(n));
            else VHI64(d) = rx(c, n);
            return true;
        }
        if (rmode || t != sf || t > 1) return false;
        KNOWN();
        if (opc == 6) wr(c, sf, d, sf ? (uint64_t)VS64(n) : (uint64_t)VS32(n));
        else c->v[d] = rr(c, sf, n);
        return true;
    }
    if (t > 1) return false;
    int ib = sf ? 64 : 32;
    if (opc == 2 || opc == 3) {
        if (rmode) return false;
        KNOWN();
        cvt_from_int(c, t, d, rr(c, sf, n), ib, opc & 1, 0);
        return true;
    }
    if ((opc == 4 || opc == 5) && rmode) return false;
    KNOWN();
    wr(c, sf, d, cvt_to_int(c, t, n, opc >= 4 ? 4 : rmode, 0, ib, opc & 1));
    return true;
}

// ---------------------------------------------------------------- FP / AdvSIMD: decode (simd_c.py dp)

static bool fp_simd(Cpu *c, uint32_t w) {
    int op0 = BITS(28, 4), op1 = BITS(23, 2), op2 = BITS(19, 4), op3 = BITS(10, 9);
    if (op0 == 4 && !(op1 & 2) && (op2 & 7) == 5 && (op3 & 0x183) == 2) return crypto_aes(c, w);
    if (op0 == 5 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x23) == 0) return crypto_sha3(c, w);
    if (op0 == 5 && !(op1 & 2) && (op2 & 7) == 5 && (op3 & 0x183) == 2) return crypto_sha2(c, w);
    if ((op0 & 0xd) == 5) {  // AdvSIMD scalar
        if (op1 == 0 && !(op2 & 0xc) && (op3 & 0x21) == 1) return scalar_copy(c, w);
        if (!(op1 & 2) && (op2 & 7) == 4 && (op3 & 0x183) == 2) return misc2(c, w, 1);
        if (!(op1 & 2) && (op2 & 7) == 6 && (op3 & 0x183) == 2) return scalar_pairwise(c, w);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 3) == 0) return three_diff(c, w, 1);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 1)) return three_same(c, w, 1);
        if (op1 == 2 && (op3 & 1)) return shift_imm(c, w, 1);
        if ((op1 & 2) && !(op3 & 1)) return indexed(c, w, 1);
        return false;
    }
    if ((op0 & 0xb) == 0 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x23) == 0) return tbl(c, w);
    if ((op0 & 0xb) == 0 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x23) == 2) return permute(c, w);
    if ((op0 & 0xb) == 2 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x21) == 0) return ext_op(c, w);
    if ((op0 & 9) == 0) {  // AdvSIMD vector
        if (op1 == 0 && !(op2 & 0xc) && (op3 & 0x21) == 1) return copy_op(c, w);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 1)) return three_same(c, w, 0);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 3) == 0) return three_diff(c, w, 0);
        if (!(op1 & 2) && (op2 & 7) == 4 && (op3 & 0x183) == 2) return misc2(c, w, 0);
        if (!(op1 & 2) && (op2 & 7) == 6 && (op3 & 0x183) == 2) return across(c, w);
        if (op1 == 2 && op2 == 0 && (op3 & 1)) return modimm(c, w);
        if (op1 == 2 && op2 && (op3 & 1)) return shift_imm(c, w, 0);
        if ((op1 & 2) && !(op3 & 1)) return indexed(c, w, 0);
        return false;
    }
    if ((op0 & 5) == 1) {  // scalar FP
        if (BITS(29, 1) || (BITS(31, 1) && ((op1 & 2) || ((op2 & 4) && (op3 & 0x3f))))) return false;
        if (op1 & 2) return fp_dp3(c, w);
        if (!(op2 & 4)) return fp_fixed(c, w);
        if ((op3 & 0x3f) == 0) return fp_int(c, w);
        if ((op3 & 0x1f) == 0x10) return fp_dp1(c, w);
        if ((op3 & 0xf) == 8 || (op3 & 7) == 4 || (op3 & 3) == 1) return fp_flags(c, w, op3);
        if ((op3 & 3) == 2) return fp_dp2(c, w);
        if ((op3 & 3) == 3) return fp_flags(c, w, op3);
        return false;
    }
    return false;
}

#pragma clang attribute pop

bool interp_op(Cpu *c, uint32_t w, uint64_t pc) {
    int op0 = BITS(25, 4);
    if ((op0 & 0xe) == 0x8) return dp_imm(c, w, pc);
    if ((op0 & 0xe) == 0xa) return sys_op(c, w);
    if ((op0 & 0x5) == 0x4) return ldst(c, w, pc);
    if ((op0 & 0x7) == 0x5) return dp_reg(c, w);
    if ((op0 & 0x7) == 0x7) return fp_simd(c, w);
    return false;  // padding, trap words, data
}

#else

bool interp_op(struct Cpu *c, uint32_t w, uint64_t pc) {
    (void)c, (void)w, (void)pc;
    return false;
}

#endif
