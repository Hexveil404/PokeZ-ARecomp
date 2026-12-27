// runtime/simd_fp.h vslow: a vector operation with a NaN in its result gives, in every FPCR mode, the bits the lane by
// lane path gives: zeros, denormals, infinities, quiet and signalling NaNs of both signs against each other, beside
// ordinary, random and special lanes. clang -O2 -march=x86-64-v3 -DGUEST_VOLATILE -fno-strict-aliasing -Iruntime
// tools/test_vec_nan.c -o t && ./t
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include "cpu.h"
#include "simd.h"
volatile int g_fnprof; void fnprof_hit(uint64_t a, uint64_t b, uint64_t c) {} void rt_dispatch(Cpu *c) {}
static uint64_t R = 88172645463325252ull; static uint64_t rnd(void) { R ^= R << 13; R ^= R >> 7; R ^= R << 17; return R; }
static const uint32_t S[] = {0,0x80000000,1,0x80000001,0x7fffff,0x800000,0x80800000,0x3f800000,0xbf800000,0x7f7fffff,0xff7fffff,0x7f800000,0xff800000,0x7fc00000,0xffc00000,0x7fc12345,0xffd54321,0x7f800001,0xff800001,0x7fa00000,0xffbfffff,0x33800000,0x3f800001,0x40490fdb};
static uint64_t D(int i) { uint32_t s = S[i]; uint64_t sg = (uint64_t)(s >> 31) << 63; uint32_t e = s >> 23 & 255, m = s & 0x7fffff;
  return sg | (e == 255 ? 0x7ffull : e == 0 ? 0 : (uint64_t)e - 127 + 1023) << 52 | (uint64_t)m << 29 | (m & 1); }
#define NS (int)(sizeof S / sizeof *S)
int main(void) {
    unsigned long long n = 0, bad = 0, nanres = 0; static const int ops[] = {FOP_ADD, FOP_SUB, FOP_MUL, FOP_DIV};
    for (int rm = 0; rm < 4; rm++) for (int fz = 0; fz < 2; fz++) for (int dn = 0; dn < 2; dn++) {
        Cpu c; memset(&c, 0, sizeof c); uint64_t arch = (uint64_t)rm << 22 | (fz ? FPCR_FZ : 0) | (dn ? FPCR_DN : 0); simd_fpcr_sync(arch);
        for (int host = 0; host < 2; host++) { uint64_t f = host ? simd_fpcr_local(arch) : arch;
        for (int o = 0; o < 4; o++) for (int i = 0; i < NS; i++) for (int j = 0; j < NS; j++) for (int t = 0; t < 12; t++) {
            uint32_t a[4], b[4], x[4], y[4]; uint64_t p[2], q[2], u[2], w[2]; int at = t & 3;
            for (int k = 0; k < 4; k++) { a[k] = t < 4 ? 0x3f800000 + k : t < 8 ? (uint32_t)rnd() : S[rnd() % NS]; b[k] = t < 4 ? 0x40000000 + k : t < 8 ? (uint32_t)rnd() : S[rnd() % NS]; }
            a[at] = S[i], b[at] = S[j];
            for (int k = 0; k < 2; k++) p[k] = t < 4 ? 0x3ff0000000000000ull : t < 8 ? rnd() : D(rnd() % NS), q[k] = t < 4 ? 0x4000000000000001ull : t < 8 ? rnd() : D(rnd() % NS);
            p[at & 1] = D(i), q[at & 1] = D(j);
            vf32 va, vb, vr; memcpy(&va, a, 16); memcpy(&vb, b, 16); vr = vslow_s(f, ops[o], va, vb, (vf32){0}); memcpy(x, &vr, 16);
            for (int k = 0; k < 4; k++) { float r = op1_s(f, ops[o], va[k], vb[k], 0); memcpy(&y[k], &r, 4); nanres += (y[k] & 0x7fffffff) > 0x7f800000; }
            vf64 vc, vd, ve; memcpy(&vc, p, 16); memcpy(&vd, q, 16); ve = vslow_d(f, ops[o], vc, vd, (vf64){0}); memcpy(u, &ve, 16);
            for (int k = 0; k < 2; k++) { double r = op1_d(f, ops[o], vc[k], vd[k], 0); memcpy(&w[k], &r, 8); }
            n += 2; bad += !!memcmp(x, y, 16) + !!memcmp(u, w, 16);
            if (memcmp(x, y, 16) && bad < 5) printf("op %d fpcr %llx: %08x %08x -> %08x, lane by lane %08x\n", ops[o], (unsigned long long)f, a[at], b[at], x[at], y[at]);
        } } }
    printf("%llu vectors, %llu NaN lanes, %llu differ\n", n, nanres, bad); return bad != 0;
}
