// runtime/simd.h, simd_fp.h with FPCR.FZ on (how games run; on x86 the host's FTZ / DAZ do it): an operation with
// denormal operands gives the bits it gives with zeros of the same signs in their place, and never a denormal. For FPCR
// as the game set it and as a function's local copy of the registers has it (simd_fpcr_local). clang -O2
// -march=x86-64-v3 -DGUEST_VOLATILE -fno-strict-aliasing -Iruntime tools/test_flush.c -o t && ./t
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cpu.h"
#include "simd.h"
volatile int g_fnprof;
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) { (void)addr, (void)lr, (void)x0; }
void rt_dispatch(Cpu *c) { (void)c; }

static const uint32_t S[] = {0, 0x80000000, 1, 0x80000001, 0x2976ad, 0x7fffff, 0x807fffff, 0x800000, 0x80800000, 0x3f800000,
                             0xbf800000, 0x7f7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc12345, 0x7f800001, 0x40490fdb};
#define NS (int)(sizeof S / sizeof *S)
static uint64_t wide(uint32_t s) {  // (the same kind of number as a double)
    uint32_t e = s >> 23 & 255, m = s & 0x7fffff;
    return (uint64_t)(s >> 31) << 63 | (e == 255 ? 0x7ffull : e ? (uint64_t)e + 896 : 0) << 52 | (uint64_t)m << 29;
}
static uint32_t zero32(uint32_t u) { return u & 0x7f800000 ? u : u & 0x80000000; }
static uint64_t zero64(uint64_t u) { return u & 0x7ff0000000000000ull ? u : u & 0x8000000000000000ull; }
static float f32(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static double f64(uint64_t u) { double f; memcpy(&f, &u, 8); return f; }
static uint32_t b32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint64_t b64(double f) { uint64_t u; memcpy(&u, &f, 8); return u; }

static long n, bad;
static void check(const char *what, uint64_t got, uint64_t want, int dbl, uint32_t a, uint32_t b, uint32_t d) {
    n++;
    if (got == want && got == (dbl ? zero64(got) : zero32((uint32_t)got))) return;
    if (bad++ < 20) printf("%s %08x %08x %08x: %llx, with zeros %llx\n", what, a, b, d, (unsigned long long)got, (unsigned long long)want);
}
// The larger or smaller of two numbers by their bits alone (-0 is less than 0), so that a wrong sign on both sides of
// the comparison above shows
static int64_t rank(uint64_t u, int dbl) {
    uint64_t sign = dbl ? 1ull << 63 : 1ull << 31;
    return u & sign ? -(int64_t)(u & (sign - 1)) - 1 : (int64_t)u;
}
static uint64_t pick(int o, uint64_t a, uint64_t b, int dbl) {
    int max = o == FOP_MAX || o == FOP_MAXNM;
    return (rank(a, dbl) > rank(b, dbl)) == max ? a : b;
}
static int number(uint32_t a, uint32_t b) { return (a & 0x7fffffff) <= 0x7f800000 && (b & 0x7fffffff) <= 0x7f800000; }
#define CHECK_OP(o) \
    __attribute__((noinline)) static void check_##o(Cpu *c, uint32_t a, uint32_t b, uint32_t d) { \
        uint32_t x = zero32(a), y = zero32(b), z = zero32(d); \
        uint64_t p = wide(a), q = wide(b), r = wide(d), u = zero64(p), v = zero64(q), w = zero64(r); \
        check(#o " s", b32(op_s(c, o, f32(a), f32(b), f32(d))), b32(op_s(c, o, f32(x), f32(y), f32(z))), 0, a, b, d); \
        check(#o " d", b64(op_d(c, o, f64(p), f64(q), f64(r))), b64(op_d(c, o, f64(u), f64(v), f64(w))), 1, a, b, d); \
        vf32 s = vop_s(c, o, (vf32){f32(a), 1, f32(a), 2}, (vf32){f32(b), 2, 1, f32(b)}, (vf32){f32(d), 1, 1, 1}); \
        vf32 t = vop_s(c, o, (vf32){f32(x), 1, f32(x), 2}, (vf32){f32(y), 2, 1, f32(y)}, (vf32){f32(z), 1, 1, 1}); \
        for (int i = 0; i < 4; i++) check(#o " 4s", b32(s[i]), b32(t[i]), 0, a, b, d); \
        vf64 e = vop_d(c, o, (vf64){f64(p), f64(p)}, (vf64){f64(q), 1}, (vf64){f64(r), 1}); \
        vf64 f = vop_d(c, o, (vf64){f64(u), f64(u)}, (vf64){f64(v), 1}, (vf64){f64(w), 1}); \
        for (int i = 0; i < 2; i++) check(#o " 2d", b64(e[i]), b64(f[i]), 1, a, b, d); \
        if (o >= FOP_MAX && o <= FOP_MINNM && number(a, b)) { \
            check(#o " s, by bits", b32(op_s(c, o, f32(a), f32(b), f32(d))), pick(o, x, y, 0), 0, a, b, d); \
            check(#o " d, by bits", b64(op_d(c, o, f64(p), f64(q), f64(r))), pick(o, u, v, 1), 1, a, b, d); \
            check(#o " 4s, by bits", b32(s[0]), pick(o, x, y, 0), 0, a, b, d); \
            check(#o " 2d, by bits", b64(e[0]), pick(o, u, v, 1), 1, a, b, d); \
        } \
    }
#define OPS(X) X(FOP_ADD) X(FOP_SUB) X(FOP_MUL) X(FOP_MULX) X(FOP_NMUL) X(FOP_DIV) X(FOP_ABD) X(FOP_SQRT) X(FOP_MADD) \
    X(FOP_RECPS) X(FOP_RSQRTS) X(FOP_MAX) X(FOP_MIN) X(FOP_MAXNM) X(FOP_MINNM)
OPS(CHECK_OP)
#define CHECK_ONE(fn) \
    __attribute__((noinline)) static void check_##fn(Cpu *c, uint32_t a) { \
        check(#fn " s", b32(fn##_s(c, f32(a))), b32(fn##_s(c, f32(zero32(a)))), 0, a, 0, 0); \
        check(#fn " d", b64(fn##_d(c, f64(wide(a)))), b64(fn##_d(c, f64(zero64(wide(a))))), 1, a, 0, 0); \
    }
CHECK_ONE(recpe) CHECK_ONE(rsqrte) CHECK_ONE(recpx)

int main(void) {
    for (int copy = 0; copy < 2; copy++)
        for (int dn = 0; dn < 2; dn++) {
            uint64_t fpcr = FPCR_FZ | (dn ? FPCR_DN : 0);
            Cpu c = {0};
            simd_fpcr_sync(fpcr);
            c.fpcr = copy ? simd_fpcr_local(fpcr) : fpcr;
            for (int i = 0; i < NS; i++) {
                check_recpe(&c, S[i]), check_rsqrte(&c, S[i]), check_recpx(&c, S[i]);
                for (int j = 0; j < NS; j++)
                    for (int k = 0; k < NS; k++) {
#define RUN(o) check_##o(&c, S[i], S[j], S[k]);
                        OPS(RUN)
                    }
            }
        }
    printf("%ld results with FPCR.FZ, %ld wrong\n", n, bad);
    return bad != 0;
}
