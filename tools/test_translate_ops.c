// Instruction-semantics regression test for the Maxwell shader translator (runtime/nvn/maxwell/translate.c).
//
// Each case is a tiny compute program: MOV32I loads the inputs, then the instruction under test. Its MSL body
// (the GLSL is the same text after glsl_rewrite) is written into a C++ file with stand-ins for the few MSL
// built-ins it uses, compiled and run on the CPU, and the registers / predicates are compared with values worked
// out by hand from the instruction's definition. tools/test_translate_ops.sh drives it.
//
// --glsl <dir>: instead, writes each case's Vulkan GLSL (key.glsl = 1) as a vertex, fragment and compute shader
// (<dir>/<case>_<stage>.{vert,frag,comp}, the case names in <dir>/names.txt) for tools/test_spirv_val.sh, which compiles
// them (glslc, Vulkan 1.3) and runs spirv-val on each. (The shipped shader list holds only hashes of the game's
// shaders - their code is in the player's game files - so CI validates these synthetic programs instead.)
//
// usage: test_translate_ops <out.cpp>
//        test_translate_ops --glsl <dir>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/maxwell/shader.h"
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; }  // (rt_grow, out of memory)
void rt_fatal_trace(void) { abort(); }

#define PT_GUARD (7ull << 16)  // @PT
#define NOP 0x50b0000000070f00ull
#define EXIT 0xe30000000007000full

static uint64_t mov32i(int d, uint32_t v) { return 0x0100000000000000ull | (uint64_t)v << 20 | 0xFull << 12 | PT_GUARD | (uint64_t)d; }

// I2I Rd, Rb (register form). Sizes: 0 8-bit, 1 16-bit, 2 32-bit.
static uint64_t i2i(int d, int b, int dsz, bool dsg, int ssz, bool ssg, bool sat, bool abs_, bool neg) {
    return 0x5ce0000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)dsz << 8 | (uint64_t)ssz << 10 | (uint64_t)dsg << 12 |
           (uint64_t)ssg << 13 | (uint64_t)b << 20 | (uint64_t)neg << 45 | (uint64_t)abs_ << 49 | (uint64_t)sat << 50;
}

// SHF.{L,R} Rd, Ra (low), shift, Rc (high). width: 0 32-bit, 2 .U64, 3 .S64. shift_reg < 0: immediate `imm`.
static uint64_t shf(bool right, int d, int a, int shift_reg, uint32_t imm, int c, int width, bool wrap) {
    uint64_t w = shift_reg >= 0 ? (right ? 0x5cf8000000000000ull : 0x5bf8000000000000ull) | (uint64_t)shift_reg << 20
                                : (right ? 0x38f8000000000000ull : 0x36f8000000000000ull) | (uint64_t)(imm & 63) << 20;
    return w | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)width << 37 | (uint64_t)c << 39 | (uint64_t)wrap << 50;
}

// HSETP2 Pa, Pb, Ra, Rb (register form, both halves), compare `cmp`, combined with predicate (p, pneg) by `bop`
static uint64_t hsetp2(int pa, int pb, int a, int b, int cmp, int p, bool pneg, int bop, bool hand) {
    return 0x5d20000000000000ull | PT_GUARD | (uint64_t)pb | (uint64_t)pa << 3 | (uint64_t)a << 8 | (uint64_t)b << 20 |
           (uint64_t)cmp << 35 | (uint64_t)p << 39 | (uint64_t)pneg << 42 | (uint64_t)bop << 45 | (uint64_t)hand << 49;
}

// MOV Rd, c[2][off]: an image's handle (0x120 + 8 * slot)
static uint64_t mov_handle(int d, uint32_t off) { return 0x4c98000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)(off / 4) << 20 | 2ull << 34 | 0xFull << 39; }

// SUST.B / SURED.B: data from Rd, x y layer in Ra.., handle in Rh, dim 3 2D, 4 2D array
static uint64_t sust(int d, int a, int h, int dim) { return 0xeb20000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | 15ull << 20 | (uint64_t)dim << 33 | (uint64_t)h << 39; }
static uint64_t sured(int d, int a, int h, int dim, int op) { return 0xeb50000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)op << 24 | (uint64_t)dim << 33 | (uint64_t)h << 39; }

// LDC Rd, c[idx][Ra + off]; size 4 is 32-bit, 5 is .64 (Rd, Rd+1)
static uint64_t ldc(int d, int a, int idx, uint32_t off, int size) {
    return 0xef90000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)(off & 0xFFFF) << 20 |
           (uint64_t)idx << 36 | (uint64_t)size << 48;
}

// IADD3 Rd, Ra, Rb, Rc (register form); mode: 0 plain, 1 .RS ((A + B) >> 16), 2 .LS ((A + B) << 16), then + C
static uint64_t iadd3(int d, int a, int b, int c, int mode) {
    return 0x5cc0000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)b << 20 | (uint64_t)mode << 37 | (uint64_t)c << 39;
}

// SHR Rd, Ra, Rb (register form)
static uint64_t shr(int d, int a, int b, bool sgn, bool wrap) {
    return 0x5c28000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)b << 20 | (uint64_t)wrap << 39 | (uint64_t)sgn << 48;
}

// FSET.CC Rd, Ra, Rb, PT (register form): the result is all ones or 0, and the flags are set from it
static uint64_t fset_cc(int d, int a, int b, int cmp) {
    return 0x5800000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)b << 20 | 7ull << 39 | 1ull << 47 | (uint64_t)cmp << 48;
}

// BRA CC.<test> to `off` bytes after the next word
static uint64_t bra_cc(int test, uint32_t off) { return 0xe240000000000000ull | PT_GUARD | (uint64_t)(off & 0xFFFFFF) << 20 | (uint64_t)test; }

typedef struct {
    const char *name;
    uint64_t insn[8];  // 0-terminated
    const char *var;   // the register / predicate to check
    uint32_t expect;
} Case;

enum { LT = 1, GT = 4, AND = 0, OR = 1 };
#define LO 0x89ABCDEFu
#define HI 0x01234567u

static const Case *cases(int *n) {
    static Case c[96];
    int k = 0;
#define CASE(nm, var_, exp_, ...) c[k++] = (Case){nm, {__VA_ARGS__, 0}, var_, exp_}
    // I2I: .SAT compares in the source's signedness and saturates 32-bit destinations too
    CASE("I2I.U8.U32.SAT 0xffffffff", "r0", 0xFFu, mov32i(1, 0xFFFFFFFFu), i2i(0, 1, 0, false, 2, false, true, false, false));
    CASE("I2I.U16.U32.SAT 0x12345", "r0", 0xFFFFu, mov32i(1, 0x12345u), i2i(0, 1, 1, false, 2, false, true, false, false));
    CASE("I2I.S16.U32.SAT 0x80000000", "r0", 0x7FFFu, mov32i(1, 0x80000000u), i2i(0, 1, 1, true, 2, false, true, false, false));
    CASE("I2I.S32.U32.SAT 0x80000000", "r0", 0x7FFFFFFFu, mov32i(1, 0x80000000u), i2i(0, 1, 2, true, 2, false, true, false, false));
    CASE("I2I.U32.S32.SAT -1", "r0", 0u, mov32i(1, 0xFFFFFFFFu), i2i(0, 1, 2, false, 2, true, true, false, false));
    CASE("I2I.U32.S32.SAT 5", "r0", 5u, mov32i(1, 5u), i2i(0, 1, 2, false, 2, true, true, false, false));
    CASE("I2I.S8.S32.SAT -200", "r0", 0xFFFFFF80u, mov32i(1, (uint32_t)-200), i2i(0, 1, 0, true, 2, true, true, false, false));
    CASE("I2I.U16.S32.SAT 70000", "r0", 0xFFFFu, mov32i(1, 70000u), i2i(0, 1, 1, false, 2, true, true, false, false));
    CASE("I2I.S8.S32 0x1ff (zero-extended)", "r0", 0xFFu, mov32i(1, 0x1FFu), i2i(0, 1, 0, true, 2, true, false, false, false));
    CASE("I2I.S32.S32 |-5|", "r0", 5u, mov32i(1, (uint32_t)-5), i2i(0, 1, 2, true, 2, true, false, true, false));
    // SHF: hi:lo funnel; .W wraps the shift, otherwise it's clamped to the width (32, or 64 for .U64 / .S64)
    CASE("SHF.R.W 4", "r0", 0x789ABCDEu, mov32i(1, LO), mov32i(2, HI), mov32i(3, 4), shf(true, 0, 1, 3, 0, 2, 0, true));
    CASE("SHF.R.W 36 (wraps to 4)", "r0", 0x789ABCDEu, mov32i(1, LO), mov32i(2, HI), mov32i(3, 36), shf(true, 0, 1, 3, 0, 2, 0, true));
    CASE("SHF.R 40 (clamps to 32)", "r0", HI, mov32i(1, LO), mov32i(2, HI), mov32i(3, 40), shf(true, 0, 1, 3, 0, 2, 0, false));
    CASE("SHF.L 40 (clamps to 32)", "r0", LO, mov32i(1, LO), mov32i(2, HI), mov32i(3, 40), shf(false, 0, 1, 3, 0, 2, 0, false));
    CASE("SHF.L.W 8", "r0", 0x23456789u, mov32i(1, LO), mov32i(2, HI), mov32i(3, 8), shf(false, 0, 1, 3, 0, 2, 0, true));
    CASE("SHF.R.U64 imm 36", "r0", 0x00123456u, mov32i(1, LO), mov32i(2, HI), shf(true, 0, 1, -1, 36, 2, 2, false));
    CASE("SHF.R.U64 imm 4", "r0", 0x789ABCDEu, mov32i(1, LO), mov32i(2, HI), shf(true, 0, 1, -1, 4, 2, 2, false));
    CASE("SHF.R.U64 70 (clamps to 64)", "r0", 0u, mov32i(1, LO), mov32i(2, HI), mov32i(3, 70), shf(true, 0, 1, 3, 0, 2, 2, false));
    CASE("SHF.R.S64 40", "r0", 0xFFF00000u, mov32i(1, 0), mov32i(2, 0xF0000000u), mov32i(3, 40), shf(true, 0, 1, 3, 0, 2, 3, false));
    CASE("SHF.R.S64 70 (clamps to 64)", "r0", 0xFFFFFFFFu, mov32i(1, 0), mov32i(2, 0xF0000000u), mov32i(3, 70), shf(true, 0, 1, 3, 0, 2, 3, false));
    CASE("SHF.L.U64 40", "r0", 0xABCDEF00u, mov32i(1, LO), mov32i(2, HI), mov32i(3, 40), shf(false, 0, 1, 3, 0, 2, 2, false));
    CASE("SHF.L.U64 64", "r0", 0u, mov32i(1, LO), mov32i(2, HI), mov32i(3, 64), shf(false, 0, 1, 3, 0, 2, 2, false));
    CASE("SHF.L.U64.W 72 (wraps to 8)", "r0", 0x23456789u, mov32i(1, LO), mov32i(2, HI), mov32i(3, 72), shf(false, 0, 1, 3, 0, 2, 2, true));
    CASE("SHF.L.U64 imm 40", "r0", 0xABCDEF00u, mov32i(1, LO), mov32i(2, HI), shf(false, 0, 1, -1, 40, 2, 2, false));
    // HSETP2.H_AND: both halves are combined with the predicate, then ANDed; the second result is the complement
    CASE("HSETP2.GT.H_AND.AND !PT (first)", "p0", 0, mov32i(1, 0x3C003C00u), mov32i(2, 0), hsetp2(0, 1, 1, 2, GT, 7, true, AND, true));
    CASE("HSETP2.GT.H_AND.AND !PT (second)", "p1", 1, mov32i(1, 0x3C003C00u), mov32i(2, 0), hsetp2(0, 1, 1, 2, GT, 7, true, AND, true));
    CASE("HSETP2.GT.H_AND.OR PT (first)", "p0", 1, mov32i(1, 0x00003C00u), mov32i(2, 0), hsetp2(0, 1, 1, 2, GT, 7, false, OR, true));
    CASE("HSETP2.GT.H_AND.OR PT (second)", "p1", 0, mov32i(1, 0x00003C00u), mov32i(2, 0), hsetp2(0, 1, 1, 2, GT, 7, false, OR, true));
    CASE("HSETP2.LT.AND PT (per half)", "p1", 1, mov32i(1, 0xBC000000u), mov32i(2, 0), hsetp2(0, 1, 1, 2, LT, 7, false, AND, false));
    // Image writes by handle: in fragment GLSL only (tools/test_translate_images.sh runs those; here their SPIR-V is
    // checked), dropped anywhere else, with the shader still running
    CASE("SUST.B 2D array", "r4", 5u, mov32i(4, 5), mov_handle(3, 0x130), sust(8, 4, 3, 4));
    CASE("SUST.B 2D, and another image", "r4", 5u, mov32i(4, 5), mov_handle(3, 0x120), sust(8, 4, 3, 3), mov_handle(3, 0x158), sust(8, 4, 3, 4));
    CASE("SURED.B.MAX 2D array", "r4", 5u, mov32i(4, 5), mov_handle(3, 0x128), sured(8, 4, 3, 4, 2));
    // LDC.64 with the address register among the destinations: both words come from the original address (the
    // test's constant buffer 3 holds 0x1000 + word index at every word)
    CASE("LDC.64 R4, c[3][R4+4] (low)", "r4", 0x1003u, mov32i(4, 8), ldc(4, 4, 3, 4, 5));
    CASE("LDC.64 R4, c[3][R4+4] (high)", "r5", 0x1004u, mov32i(4, 8), ldc(4, 4, 3, 4, 5));
    CASE("LDC.64 R4, c[3][R5+4] (low)", "r4", 0x1003u, mov32i(5, 8), ldc(4, 5, 3, 4, 5));
    CASE("LDC.64 R4, c[3][R5+4] (high)", "r5", 0x1004u, mov32i(5, 8), ldc(4, 5, 3, 4, 5));
    CASE("LDC R4, c[3][R4+4]", "r4", 0x1003u, mov32i(4, 8), ldc(4, 4, 3, 4, 4));
    // LDC of 8 and 16 bits: that part of the word, by a fixed offset and by a register's
    CASE("LDC.U8 R4, c[3][RZ+4]", "r4", 0x01u, ldc(4, 255, 3, 4, 0));
    CASE("LDC.U8 R4, c[3][RZ+5]", "r4", 0x10u, ldc(4, 255, 3, 5, 0));
    CASE("LDC.U16 R4, c[3][RZ+4]", "r4", 0x1001u, ldc(4, 255, 3, 4, 2));
    CASE("LDC.U16 R4, c[3][RZ+6]", "r4", 0u, ldc(4, 255, 3, 6, 2));
    CASE("LDC.U16 R4, c[3][RZ+5] (starts at an even byte)", "r4", 0x1001u, ldc(4, 255, 3, 5, 2));
    CASE("LDC.S16 R4, c[3][R5+3]", "r4", 0u, mov32i(5, 4), ldc(4, 5, 3, 3, 3));
    CASE("LDC.U8 R4, c[3][R5+1]", "r4", 0x10u, mov32i(5, 4), ldc(4, 5, 3, 1, 0));
    CASE("LDC.S8 R4, c[3][RZ+0x3fc] (0x10ff)", "r4", 0xFFFFFFFFu, ldc(4, 255, 3, 0x3fc, 1));
    CASE("LDC.S16 R4, c[3][RZ+0x3fc] (0x10ff)", "r4", 0x10FFu, ldc(4, 255, 3, 0x3fc, 3));
    // IADD3.RS keeps the sum's 33rd bit; .LS drops what leaves the word
    CASE("IADD3.RS", "r0", 7u, mov32i(1, 0x30000u), mov32i(2, 0x2FFFFu), mov32i(3, 2), iadd3(0, 1, 2, 3, 1));
    CASE("IADD3.RS (the sum passes 32 bits)", "r0", 0x10006u, mov32i(1, 0xFFFFFFFFu), mov32i(2, 0x10001u), mov32i(3, 5), iadd3(0, 1, 2, 3, 1));
    CASE("IADD3.LS", "r0", 0x30003u, mov32i(1, 0x10002u), mov32i(2, 1), mov32i(3, 3), iadd3(0, 1, 2, 3, 2));
    CASE("IADD3", "r0", 0x10006u, mov32i(1, 0x10002u), mov32i(2, 1), mov32i(3, 3), iadd3(0, 1, 2, 3, 0));
    // SHR.W: the shift wraps at 32, otherwise 32 and more shift everything out
    CASE("SHR.U32.W 36 (wraps to 4)", "r0", LO >> 4, mov32i(1, LO), mov32i(2, 36), shr(0, 1, 2, false, true));
    CASE("SHR.S32.W 36 (wraps to 4)", "r0", 0xF89ABCDEu, mov32i(1, LO), mov32i(2, 36), shr(0, 1, 2, true, true));
    CASE("SHR.U32 36", "r0", 0u, mov32i(1, LO), mov32i(2, 36), shr(0, 1, 2, false, false));
    // FSET.CC, then BRA CC.NEU over the last MOV: taken only when the comparison was true
    CASE("BRA CC.NEU, flags say zero", "r0", 2u, mov32i(1, 0x3F800000u), mov32i(2, 0), fset_cc(3, 1, 2, LT), mov32i(0, 1), bra_cc(13, 16), mov32i(0, 2));
    CASE("BRA CC.NEU, flags say not zero", "r0", 1u, mov32i(1, 0), mov32i(2, 0x3F800000u), fset_cc(3, 1, 2, LT), mov32i(0, 1), bra_cc(13, 16), mov32i(0, 2));
#undef CASE
    *n = k;
    return c;
}

// C++ stand-ins for the MSL built-ins the bodies use (only the ones these instructions emit)
static const char prelude[] =
    "#include <cstdint>\n#include <cstdio>\n#include <cstring>\n#include <cstdlib>\n"
    "typedef uint32_t uint; typedef uint64_t ulong;\n"
    "#define long int64_t\n"
    "template <class T, class U> static T as_type(U u) { static_assert(sizeof(T) == sizeof(U), \"size\"); T t; memcpy(&t, &u, sizeof t); return t; }\n"
    "template <class T> static T min(T a, T b) { return b < a ? b : a; }\n"
    "template <class T> static T max(T a, T b) { return a < b ? b : a; }\n"
    "template <class T> static T clamp(T x, T lo, T hi) { return min(max(x, lo), hi); }\n"
    "struct float2 { float x, y; };\n"
    "static float h2f(uint h) { _Float16 f; uint16_t b = (uint16_t)h; memcpy(&f, &b, 2); return (float)f; }\n"
    "static float2 hx(uint v, uint swz) { if (swz == 1u) { float f = as_type<float>(v); return {f, f}; }"
    " float2 h = {h2f(v & 0xFFFFu), h2f(v >> 16)}; return swz == 2u ? float2{h.x, h.x} : swz == 3u ? float2{h.y, h.y} : h; }\n"
    "static float2 operator-(float2 a) { return {-a.x, -a.y}; }\n"
    "struct cbrow { uint i; uint operator[](uint j) const { return 0x1000u + i * 4u + j; } };\n"
    "struct cbuf { uint at(uint off) const { return 0x1000u + (off >> 2); } cbrow operator[](uint i) const { return {i}; } };\n"
    "static const cbuf cb3 = {};\n"
    "static const uint cb2[64][4] = {};\n"
    "static uint cbr(const cbuf &cb, uint off) { return cb.at(off); }\n"
    "static int fails;\n"
    "static void check(const char *name, uint got, uint want) {\n"
    "    if (got != want) { printf(\"FAIL %s: got 0x%08x, want 0x%08x\\n\", name, got, want); fails++; }\n"
    "}\n";

// The case's program: its instructions with scheduling words, EXIT, padded with NOPs; returns the word count
static int program(const Case *c, uint64_t prog[16]) {
    int m = 0;
    for (const uint64_t *w = c->insn; *w; w++) {
        if (m % 4 == 0) prog[m++] = 0;  // scheduling word
        prog[m++] = *w;
    }
    if (m % 4 == 0) prog[m++] = 0;
    prog[m++] = EXIT;
    while (m % 4) prog[m++] = NOP;
    return m;
}

static int write_glsl(const char *dir) {
    static const struct { int stage; const char *ext; } st[] = {
        {STAGE_VERTEX, "vert"}, {STAGE_FRAGMENT, "frag"}, {STAGE_COMPUTE, "comp"}};
    char path[1024];
    snprintf(path, sizeof path, "%s/names.txt", dir);
    FILE *names = fopen(path, "w");
    if (!names) { perror(path); return 2; }
    int n, bad = 0;
    const Case *cs = cases(&n);
    for (int i = 0; i < n; i++) {
        uint64_t prog[16];
        int m = program(&cs[i], prog);
        for (int j = 0; j < 3; j++) {
            // vertex / fragment: the 0x80-byte program header first (zero, as tools/test_translate.c's; fragment:
            // color target 0 written, output map at 0x30 + 0x48)
            uint8_t buf[0x80 + sizeof prog] = {0};
            size_t hdr = st[j].stage == STAGE_COMPUTE ? 0 : 0x80;
            if (st[j].stage == STAGE_FRAGMENT) buf[0x30 + 0x48] = 0xF;
            memcpy(buf + hdr, prog, (size_t)m * 8);
            ShaderKey key = {0};  // (compute: as the Vulkan backend's key, exec.c translate_compute)
            key.glsl = 1;
            ShaderInfo *s = maxwell_translate(buf, hdr + (size_t)m * 8, st[j].stage, &key);
            fprintf(names, "%02d_%s %s\n", i, st[j].ext, cs[i].name);
            if (!s->msl) {
                printf("FAIL %s (%s): translation: %s\n", cs[i].name, st[j].ext, s->error);
                bad++;
            } else {
                snprintf(path, sizeof path, "%s/%02d_%s.%s", dir, i, st[j].ext, st[j].ext);
                FILE *f = fopen(path, "w");
                if (!f) { perror(path); return 2; }
                fputs(s->msl, f);
                fclose(f);
            }
            maxwell_free(s);
        }
    }
    fclose(names);
    printf("%d cases x 3 stages written to %s, %d translation failures\n", n, dir, bad);
    return bad != 0;
}

// ShaderInfo.gmem_unknown: false only when every global memory address surely comes out of a storage slot
// (vulkan/exec.c xm_reads trusts the slots then).
static uint64_t ldg(int d, int a, int size) { return 0xeed0000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | 1ull << 45 | (uint64_t)size << 48; }
static uint64_t stg(int d, int a) { return 0xeed8000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | 1ull << 45 | 4ull << 48; }
static uint64_t iadd32i(int d, int a, uint32_t v) { return 0x1c00000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)v << 20; }
static uint64_t slot(int d) { return ldc(d, 255, 0, 0x110, 5); }  // the first storage slot's address
static uint64_t other(int d) { return ldc(d, 255, 3, 0, 5); }     // a pointer from c3
static uint64_t on_p0(uint64_t w) { return w & ~(15ull << 16); }
static int slots(void) {
    const struct { const char *name; bool unknown; uint64_t insn[5]; } t[] = {
        {"a slot", false, {slot(0), ldg(2, 0, 4)}},
        {"a slot plus an offset", false, {slot(0), iadd32i(0, 0, 16), ldg(2, 0, 4)}},
        {"a pointer from c3", true, {other(4), ldg(6, 4, 4)}},
        {"a slot and a pointer from c3", true, {slot(0), ldg(2, 0, 4), other(4), ldg(6, 4, 4)}},
        {"a pointer read from a slot", true, {slot(0), ldg(2, 0, 5), ldg(4, 2, 4)}},
        {"a slot's register reused", true, {slot(0), ldg(2, 0, 4), other(0), ldg(3, 0, 4)}},
        {"a pointer from c3 over a slot, @P0", true, {slot(0), on_p0(other(0)), ldg(2, 0, 4)}},
        {"a slot over a pointer from c3, @P0", true, {other(0), on_p0(slot(0)), ldg(2, 0, 4)}},
        {"a store to a slot", true, {slot(0), stg(2, 0)}},
    };
    int bad = 0, n = (int)(sizeof t / sizeof *t);
    for (int i = 0; i < n; i++) {
        Case k = {.name = t[i].name};
        memcpy(k.insn, t[i].insn, sizeof t[i].insn);
        uint64_t prog[16 + 16] = {0};  // (a graphics shader's header first)
        int m = program(&k, prog + 16);
        ShaderKey key = {.glsl = 1};
        ShaderInfo *s = maxwell_translate((const uint8_t *)prog, (size_t)(16 + m) * 8, STAGE_VERTEX, &key);
        if (!s->msl || !s->uses_gmem || s->gmem_unknown != t[i].unknown) {
            printf("FAIL gmem_unknown, %s: %s\n", t[i].name, s->msl ? s->gmem_unknown ? "true" : "false" : s->error);
            bad++;
        }
        maxwell_free(s);
    }
    printf("%d address cases, %d failures\n", n, bad);
    return bad;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--glsl")) return write_glsl(argv[2]);
    if (argc < 2) { fprintf(stderr, "usage: %s <out.cpp> | --glsl <dir>\n", argv[0]); return 2; }
    FILE *o = fopen(argv[1], "w");
    if (!o) { perror(argv[1]); return 2; }
    fputs(prelude, o);
    int n, bad = slots();
    const Case *cs = cases(&n);
    for (int i = 0; i < n; i++) {
        uint64_t prog[16];
        int m = program(&cs[i], prog);
        ShaderKey key = {0};
        ShaderInfo *s = maxwell_translate((const uint8_t *)prog, (size_t)m * 8, STAGE_COMPUTE, &key);
        const char *b = s->msl ? strstr(s->msl, "kernel void main0(") : NULL;
        b = b ? strstr(b, "{\n") : NULL;
        const char *e = b ? strstr(b, "  return;\n}") : NULL;
        if (!e) { printf("FAIL %s: translation: %s\n", cs[i].name, s->msl ? "unexpected layout" : s->error); bad++; continue; }
        fprintf(o, "static void case%d() %.*s  check(\"%s\", (uint)%s, 0x%08xu);\n}\n", i, (int)(e - b), b, cs[i].name, cs[i].var,
                cs[i].expect);
        maxwell_free(s);
    }
    fprintf(o, "int main() {\n");
    for (int i = 0; i < n; i++) fprintf(o, "    case%d();\n", i);
    fprintf(o, "    printf(\"%d cases, %%d failures\\n\", fails);\n    return fails != 0;\n}\n", n);
    fclose(o);
    return bad != 0;
}
