#!/usr/bin/env python3
"""tools/localregs.py check: generated-style functions run as generated and on a local register copy, compiled with
runtime/cpu.h, must leave the same registers and guest memory: a loop over guest memory with vector and float maths, a
call to a callee that saves / restores x19 and clobbers it in between, a thread pointer written before a call, a tail
call that hands over the flags, a jump table whose targets are known, and one that jumps where the table's emulation
didn't look (the _any copy goes on from there), and runtime calls inside expressions, with the registers as an argument
or reading them behind the function's back (kernel_current_cpu). Then random functions, compiled once with every register
written before each call and once with only the changed ones (localregs._stores): every callee, runtime function and
return must find the same bits in the whole struct, the registers nobody may rely on included. Usage: python tools/test_localregs.py [cc] (default clang)."""
import os, random, re, subprocess, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import localregs

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
cc = sys.argv[1] if len(sys.argv) > 1 else 'clang'


def fn(name, body):
    return [f'void {name}(Cpu *c) {{', '    FN_ENTER(0x1000ull);'] + ['    ' + l if not l.startswith('L_') else l for l in body] + ['}']


# a callee as compiled code does it: saves x19 on the guest stack, uses it for itself, restores it
callee = fn('f_c0', ['c->sp -= 16; ST64(c->sp, c->x[19]);', 'c->x[19] = 0xdead; c->x[0] = c->x[19] + c->x[0] + c->tpidr;',
                     'c->v[0] = c->v[0] + 1; c->x[9] = 0xbad;', 'c->x[19] = LD64(c->sp); c->sp += 16;', 'return;'])
tail = fn('f_d0', ['c->x[1] = c->x[19] * 3 + COND_HI(c);', 'return;'])
work = ['L_10:;', '{ uint64_t ea = c->sp - 32; ST64(ea, c->x[19]); ST64(ea + 8, c->x[20]); ST64(ea + 16, c->x[30]); c->sp = ea; }',
        'c->x[19] = (uint64_t)(0ull | c->x[0]);', 'c->x[20] = (uint32_t)(0u);', 'c->tpidr = c->x[2];',
        'L_20:;', '{ uint64_t ea = c->x[19] + 0; uint64_t v = LD64(ea); c->x[20] = c->x[20] + v; ST64(ea, v + 1); }',
        '{ uint64_t ea = c->x[19] + 0; c->v[1] = LD128(ea); }',
        'SV_FOP_S(FOP_MUL, 1, 2, VREG(vf32, 1), VREG(vf32, 3), (vf32){});',
        'SV_FOP_S(FOP_ADD, 1, 3, VREG(vf32, 2), VREG(vf32, 3), (vf32){});',
        'VW(vu32, 1, 4, vcmp_s(c, 2, VREG(vf32, 3), VREG(vf32, 2)));', 'sv_tbl(c, 1, 1, 0, 5, 3, 1);',
        'c->x[0] = (uint64_t)(0ull | c->x[20]);', 'c->x[30] = 0x30ull; f_c0(c);',
        'c->x[20] = (uint64_t)(c->x[20] + c->x[0]);', 'c->x[19] = (uint64_t)(c->x[19] + 0x8ull);',
        'c->x[9] = (uint64_t)(subs64(c, c->x[19], c->x[1]));', 'if (COND_NE(c)) { goto L_20; }',
        'c->x[10] = (uint64_t)(c->x[3]);',
        'switch (c->x[10]) { case 0x40ull: goto L_40; case 0x50ull: goto L_50; default: break; }',
        'c->pc = c->x[10]; goto L_dispatch;',
        'L_40:;', 'c->x[4] = (uint32_t)(subs32(c, (uint32_t)c->x[20], 0x7ull));',
        'L_44:;', '{ uint64_t ea = c->sp + 0; c->x[19] = LD64(ea); c->x[20] = LD64(ea + 8); c->x[30] = LD64(ea + 16); c->sp = ea + 32; }',
        'L_48:;', 'c->x[5] = (uint64_t)(c->x[5] + 0x1ull);', '__attribute__((musttail)) return f_d0(c);',
        'L_50:;', 'c->x[6] = (uint64_t)(ldx64(c, c->x[7])); c->x[8] = (uint32_t)(stx64(c, c->x[7], c->x[6] + 5));',
        '{ uint64_t ea = c->sp + 0; c->x[19] = LD64(ea); c->x[20] = LD64(ea + 8); c->x[30] = LD64(ea + 16); c->sp = ea + 32; }',
        'return;', 'L_dispatch:',
        '    switch (c->pc) { case 0x40ull: goto L_40; case 0x44ull: goto L_44; case 0x48ull: goto L_48; case 0x50ull: goto L_50; default: break; }',
        '    __attribute__((musttail)) return rt_dispatch(c);']
plain = fn('work_plain', work)
local = localregs.promote(fn('f_e0', work), 'f_e0')
text = '\n'.join(local)
assert 'f_e0_any(g)' in text and 'g->tpidr = c->tpidr;' in text and text.count('L_44:;') == 1, text
# the runtime's calls as tools/patches.py and za_patches.py write them
calls = ['c->x[0] = c->x[0] + 5; c->x[8] = c->x[1] ^ c->x[2];', '{ extern int rt_t_skip(Cpu *); if (rt_t_skip(c)) return; c->sp -= 0x50; }',
         '{ extern uint64_t rt_t_attr(Cpu *, uint32_t); c->x[23] = rt_t_attr(c, (uint32_t)c->x[8]); }',
         '{ extern uint32_t rt_t_peek(uint32_t, uint32_t); c->x[2] = rt_t_peek((uint32_t)c->x[20], (uint32_t)c->x[22]); }',
         'c->x[8] = (uint32_t)(subs32(c, (uint32_t)c->x[2], 0x7ull));',
         '{ extern int rt_t_yes(void); c->x[27] = (rt_t_yes() || COND_NE(c)) ? 1u : 0u; if (!rt_t_yes()) { c->x[30] = 0x30ull; f_c0(c); } }',
         '{ extern void rt_t_note(Cpu *); if (c->x[8] & 1) rt_t_note(c); else c->x[3] = 9; rt_t_note(c); c->sp += 0x50; }',
         'c->x[1] = c->x[21] + 2 * rt_t_attr(c, 3);', 'return;']
calls_plain = fn('calls_plain', calls)
calls_local = localregs.promote(fn('f_e8', calls), 'f_e8')
assert calls_local and len(re.findall(r'\breturn;', '\n'.join(calls_local))) == 1 and calls_local[-3 - sum(l.startswith('#undef') for l in calls_local)] == '    return;', calls_local
# what it doesn't know stays as it is
assert localregs.promote(fn('f_f0', ['c->x[0] = 1;'] * 4 + ['newhelper(c, 1);', 'return;']), 'f_f0') is None
assert localregs.promote(fn('f_f0', ['c->x[0] = 1;'] * 4 + ['__builtin_memset((char *)c + 512, 0, 16);', 'return;']), 'f_f0') is None
assert localregs.promote(fn('f_f0', ['c->x[0] = 1;'] * 4 + ['c->fpcr = c->x[0];', 'return;']), 'f_f0') is None
assert localregs.promote(fn('f_f0', ['c->x[0] = 1;'] * 4 + ['c->newfield = 1;', 'return;']), 'f_f0') is None
assert localregs.promote(fn('f_f0', ['c->x[0] = 1;'] * 4 + ['VNEW(3) = 1;', 'return;']), 'f_f0') is None
src = ['#include <stdio.h>', '#include <string.h>', '#include <stdint.h>', '#include "cpu.h"', '#include "simd.h"', 'volatile int g_fnprof;',
       'void fnprof_hit(uint64_t a, uint64_t b, uint64_t c) { (void)a; (void)b; (void)c; }',
       'void rt_dispatch(Cpu *c) { c->x[11] = 0x7777; }',
       'static Cpu *cur; static uint64_t seen;',  # (cur: kernel_current_cpu)
       'int rt_t_skip(Cpu *c) { seen = seen * 31 + c->x[0] + c->x[8]; c->x[5] = 77; return c->x[0] & 1; }',
       'uint64_t rt_t_attr(Cpu *c, uint32_t n) { seen = seen * 31 + c->x[0]; c->x[21] += 3; return n + 1; }',
       'uint32_t rt_t_peek(uint32_t a, uint32_t b) { seen = seen * 31 + cur->x[0] + cur->x[8] + cur->x[23]; return a + b; }',
       'int rt_t_yes(void) { seen = seen * 31 + cur->x[2] + cur->nzcv; return seen >> 3 & 1; }',
       'void rt_t_note(Cpu *c) { seen = seen * 31 + c->x[27] + c->sp; c->x[4] += seen & 0xff; }'] + callee + tail + plain + local + calls_plain + calls_local
src += ['''
static uint64_t mem[64], stack[64], mem_a[64], stack_a[64];
static void setup(Cpu *c, int k) {  /* (both runs on the same buffers: pointers compare as they are) */
    static const uint64_t to[6] = {0x40, 0x44, 0x50, 0x48, 0x99, 0x40};
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 31; i++) c->x[i] = 0x1000 + i * 7;
    for (int i = 0; i < 64; i++) mem[i] = (uint64_t)(0x3f800000 + i * 0x1111) << 32 | (0xbf000000 + i * 77), stack[i] = i;
    if (k == 5) mem[8] = 0x7fc0000100000001ull, mem[9] = 0x7f800000ff800000ull;  /* NaN, a denormal, infinities */
    c->x[0] = (uint64_t)(uintptr_t)&mem[4];
    c->x[1] = (uint64_t)(uintptr_t)&mem[20];
    c->x[3] = to[k];
    c->x[7] = (uint64_t)(uintptr_t)&mem[40];
    c->fpcr = k & 1 ? 1u << 24 : 0;
    simd_fpcr_sync(c->fpcr);
    for (int i = 0; i < 32; i++) c->v[i] = (u128)0x3f8000003f000000ull << 64 | (0x4000000040400000ull + i);
    c->sp = (uint64_t)(uintptr_t)&stack[60];
}
int main(void) {
    int bad = 0;
    for (int k = 0; k < 6; k++) {
        static Cpu a, b;
        setup(&a, k); work_plain(&a); memcpy(mem_a, mem, sizeof mem); memcpy(stack_a, stack, sizeof stack);
        setup(&b, k); f_e0(&b);
        for (int i = 0; i < 31; i++)  /* (the scratch registers, x9..x18 and v16..v31, are nobody's after a return) */
            if ((i < 9 || i > 18) && a.x[i] != b.x[i]) { printf("case %d: x%d %llx != %llx\\n", k, i, (unsigned long long)a.x[i], (unsigned long long)b.x[i]); bad++; }
        for (int i = 0; i < 16; i++)
            if (a.v[i] != b.v[i]) { printf("case %d: v%d differs\\n", k, i); bad++; }
        if (a.sp != b.sp || a.tpidr != b.tpidr || a.fpcr != b.fpcr) { printf("case %d: sp, tpidr or fpcr differs\\n", k); bad++; }
        size_t at = (a.sp - (uint64_t)(uintptr_t)stack) / 8;  /* (below it: what the callee saved, a stale x19 by design) */
        if (memcmp(mem_a, mem, sizeof mem) || memcmp(stack_a + at, stack + at, sizeof stack - 8 * at)) { printf("case %d: guest memory differs\\n", k); bad++; }
    }
    for (int k = 0; k < 40; k++) {
        static Cpu a, b;
        setup(&a, 1); a.x[0] = k; a.x[1] = k * 0x51; a.x[20] = k % 9; a.x[22] = k % 5; cur = &a; seen = k; calls_plain(&a);
        uint64_t sa = seen;
        setup(&b, 1); b.x[0] = k; b.x[1] = k * 0x51; b.x[20] = k % 9; b.x[22] = k % 5; cur = &b; seen = k; f_e8(&b);
        if (sa != seen) { printf("calls %d: the runtime saw other registers\\n", k); bad++; }
        for (int i = 0; i < 31; i++)
            if ((i < 9 || i > 18) && a.x[i] != b.x[i]) { printf("calls %d: x%d %llx != %llx\\n", k, i, (unsigned long long)a.x[i], (unsigned long long)b.x[i]); bad++; }
        if (a.sp != b.sp) { printf("calls %d: sp differs\\n", k); bad++; }
    }
    printf("%d mismatches\\n", bad);
    return bad != 0;
}''']


# ---- random functions: all writes against the needed ones
def random_body(rnd, k):
    r, v = lambda: rnd.choice([0, 1, 2, 3, 8, 9, 19, 20, 29, 30]), lambda: rnd.choice([0, 1, 2, 7, 8, 16])
    n = rnd.randint(4, 26)
    labels = sorted(rnd.sample(range(n), rnd.randint(0, min(4, n))))

    def simple():
        return rnd.choice([
            lambda: f'c->x[{r()}] = (uint64_t)(c->x[{r()}] * 3 + c->x[{r()}] + {rnd.randint(1, 99)}ull);',
            lambda: f'c->x[{r()}] = (uint64_t)(0ull | c->x[{r()}]);', lambda: f'c->v[{v()}] = c->v[{v()}] + c->x[{r()}];',
            lambda: f'VW(vu32, 1, {v()}, VREG(vu32, {v()}) + VREG(vu32, {v()}));',
            lambda: f'c->sp {rnd.choice("+-")}= 16;', lambda: f'c->sp = c->sp + {16 * rnd.randint(1, 4)};',
            lambda: f'c->x[{r()}] += c->x[{r()}];', lambda: f'c->x[{r()}] = (uint64_t)(subs64(c, c->x[{r()}], c->x[{r()}]));'])()

    def call():
        return rnd.choice([
            lambda: f'c->x[30] = {rnd.randint(1, 99)}ull; f_a{rnd.randint(0, 2)}(c);', lambda: f'f_a{rnd.randint(0, 2)}(c);',
            lambda: 'c->x[30] = 5ull; c->pc = c->x[8]; rt_dispatch(c);', lambda: 'rt_w(c);', lambda: 'rt_q();',
            lambda: f'c->x[{r()}] = rt_w2(c, 3);', lambda: f'{{ {simple()} f_a0(c); {simple()} }}'])()
    body, need = [], [f'L_{100 + i}' for i in labels]
    for i in range(n):
        if i in labels:
            body.append(f'L_{100 + i}:;')
        kind = rnd.random()
        if kind < .5:
            body.append(simple())
        elif kind < .75:
            body.append(call())
        elif kind < .85 and need:
            body.append(f'if (rnd_bit()) {{ goto {rnd.choice(need)}; }}')
        elif kind < .9:
            body.append(f'if (rnd_bit()) {{ {simple()} {call()} }}')
        elif kind < .94:  # (a block of several lines, as a patch may write it: skipped, or run more than once)
            body += [rnd.choice(['if (rnd_bit()) {', 'while (rnd_bit()) {'])] + [rnd.choice([simple, call])() for _ in range(3)] + ['}']
        elif kind < .97:
            body.append('if (rnd_bit()) { return; }')
        else:
            body.append(f'if (rnd_bit()) {{ __attribute__((musttail)) return f_a{rnd.randint(0, 2)}(c); }}')
    return body + [rnd.choice(['return;', '__attribute__((musttail)) return f_a1(c);'])]


rnd, pairs, dropped, needed = random.Random(int(os.environ.get('SEED', 1))), 0, 0, localregs._stores
bodies = [random_body(rnd, k) for k in range(int(os.environ.get('RANDOM_FNS', 400)))]
# forms the generator doesn't write today, in which a write or a way through the function is easy to miss
q, w = 'extern void rt_q(void);', 'extern void rt_w(Cpu *);'
odd = {'a goto in a block over several lines': ['f_a1(c);', 'if (c->x[8] & 1) {', 'goto L_40;', '}', 'c->x[0] = 5;', 'goto L_50;', 'L_40:;', 'c->x[3] = 1;', 'L_50:;'],
       'a goto on the line after its if': ['f_a1(c);', 'if (c->x[8] & 1)', 'goto L_40;', 'c->x[0] = 5;', 'goto L_50;', 'L_40:;', 'c->x[3] = 1;', 'L_50:;'],
       'the same with a note after the if': ['f_a1(c);', 'if (c->x[8] & 1)  /* note */', 'goto L_40;', 'c->x[0] = 5;', 'goto L_50;', 'L_40:;', 'c->x[3] = 1;', 'L_50:;'],
       'the same with a // note that ends like a statement': ['f_a1(c);', 'if (c->x[8] & 1)  // note;', 'goto L_40;', 'c->x[0] = 5;', 'goto L_50;', 'L_40:;', 'c->x[3] = 1;', 'L_50:;'],
       'a call on the line after its if and a note': ['c->x[1] = 3; c->x[3] = 4;', 'if (c->x[8] & 1)  /* note */ /* and one more */', 'f_a1(c);'],
       'a copy of one register': ['f_a1(c);', '{ uint64_t t[2] = {5, 6}; memcpy(&c->x[0], t, 8); memcpy(&c->v[1], t, 16); }'],
       'lanes of a vector': ['f_a1(c);', '((sa64 *)&c->v[1])[1] = c->x[0] & ((sa32 *)&c->v[1])[3];', '((uint8_t *)&c->v[2])[15] = 7;'],
       'an assignment over two lines': ['f_a1(c);', 'c->x[0]', '= 5;'],
       'two runtime calls without the registers': ['c->x[1] = 3; c->x[20] = 4;', 'f_a1(c);', f'{{ {q} rt_q(); rt_q(); }}'],
       'one in a loop': ['c->x[1] = 3; c->x[20] = 4;', 'f_a1(c);', f'{{ {q} for (int i = 0; i < 2; i++) rt_q(); }}'],
       'one before a call with them': ['c->x[1] = 3; c->x[20] = 4;', 'f_a1(c);', f'{{ {q} {w} rt_q(); rt_w(c); }}']}
bodies += [b + ['f_a1(c);', 'c->x[2] = c->x[0] + c->x[1] + c->x[3] + c->x[20]; c->v[2] = c->v[1];', 'return;'] for b in odd.values()]
for ln in ('++c->x[0];', '--c->sp;', '(c->x[0]) = 5;', '{ int i = 3; c->x[i] = 5; }',  # (not even among the registers a function writes)
           '{ uint64_t t[2] = {5, 6}; memcpy(&c->x[0], t, 16); }', '{ uint64_t t[2]; __builtin_memcpy(t, &c->x[0], sizeof t); }',
           '{ uint64_t t[4] = {5}; memcpy(&c->v[1], t, 32); }', 'memset(&c->x[0] + 1, 0, 8);',
           '{ uint64_t t[2] = {5, 6}; __builtin_memcpy_inline(&c->x[0], t, 16); }', '{ uint64_t t = 5; memcpy(&(c->x[0]), &t, 8); }',
           '{ uint64_t t[2] = {5, 6}; memcpy(&VREG(vu64, 1), t, 16); }', '{ uint64_t *p = &c->x[0]; f_a1(c); *p = 5 + *p; }',
           '{ uint64_t *p = & c->x[0]; *p = 5; }', '{ uint32_t *p = (uint32_t *) & c->x[0]; *p = 5; }', '{ u128 *p = &c->v[1]; f_a1(c); *p += 5; }',
           '{ sa32 *p = &((sa32 *)&c->v[1])[0]; f_a1(c); *p = 5; }', '((sa64 *)&c->v[1])[2] = 5;'):
    assert localregs.promote(fn('f_f0', ['c->x[0] = 1;'] * 4 + ['f_a1(c);', ln, 'return;']), 'f_f0') is None, ln
# (rnd_bit reads no register: a plain expression, so localregs takes it for one)
src.insert(5, """static unsigned long long rs, trace, steps; static int cut;
static inline int rnd_bit_(void) { if (++steps > 3000) { cut = 1; return 0; } rs = rs * 6364136223846793005ull + 1; return rs >> 60 & 1; }
#define rnd_bit() (rnd_bit_())
static __attribute__((noinline)) void look(Cpu *c) {  /* everything another function can see */
    for (int i = 0; i < 31; i++) trace = trace * 1099511628211ull + c->x[i];
    for (int i = 0; i < 32; i++) trace = (trace * 1099511628211ull + (uint64_t)c->v[i]) * 31 + (uint64_t)(c->v[i] >> 64);
    trace = (trace * 1099511628211ull + c->sp) * 31 + c->nzcv;
}
static Cpu *now;
void f_a0(Cpu *c) { look(c); c->x[0] = trace; c->x[3] ^= 5; c->x[9] = trace >> 7; c->v[1] += trace; }
void f_a1(Cpu *c) { look(c); }
void f_a2(Cpu *c) { look(c); c->x[1] += c->x[2]; c->v[0] = c->v[2]; c->v[16] += 9; c->x[8] = 1; }
void rt_w(Cpu *c) { look(c); c->x[2] = trace; c->x[19] ^= 3; c->x[29] += 1; c->sp += 16; c->v[8] += trace; }
uint64_t rt_w2(Cpu *c, int n) { look(c); c->x[1] = trace; return trace >> n; }
void rt_q(void) { look(now); now->x[1] ^= 0x55; now->x[20] = trace; }""")
src[src.index('void rt_dispatch(Cpu *c) { c->x[11] = 0x7777; }')] = 'void rt_dispatch(Cpu *c) { if (now) look(c); c->x[11] = 0x7777; if (now) c->x[0] += 3; }'
for i, b in enumerate(bodies):
    localregs._stores = lambda out, *a: out
    full = localregs.promote(fn(f'f_b{i:03x}0', b), f'f_b{i:03x}0')
    localregs._stores = needed
    less = localregs.promote(fn(f'f_b{i:03x}1', b), f'f_b{i:03x}1')
    if full and less:
        src += full + less
        pairs, dropped = pairs + 1, dropped + (full[:-1] != [l.replace(f'f_b{i:03x}1', f'f_b{i:03x}0') for l in less[:-1]])
        bodies[i] = f'{{f_b{i:03x}0, f_b{i:03x}1}}'
    else:
        bodies[i] = None
assert pairs > len(bodies) * .8 and dropped > pairs * .5, (pairs, dropped)
main_c = src.pop(next(i for i, l in enumerate(src) if 'int main(void)' in l))
src += ['static void (*const rnd_fn[][2])(Cpu *) = {' + ', '.join(b for b in bodies if b) + '};', main_c.replace('    printf("%d mismatches\\n", bad);', """    int cuts = 0; unsigned long long looks = 0;
    for (unsigned f = 0; f < sizeof rnd_fn / sizeof *rnd_fn; f++)
        for (int k = 0; k < 24; k++) {
            unsigned long long t[2];
            static Cpu a;
            for (int w = 0; w < 2; w++) {
                setup(&a, k & 1); a.x[8] = k; now = &a; rs = f * 977 + k * 31337; trace = 1; steps = 0; cut = 0;
                rnd_fn[f][w](&a); look(&a); t[w] = trace; cuts += cut; looks += steps;
            }
            if (t[0] != t[1]) { if (bad++ < 5) printf("random function %u, run %d: another function saw other registers\\n", f, k); }
        }
    now = 0;
    printf("%u random functions, %d runs cut short\\n%d mismatches\\n", (unsigned)(sizeof rnd_fn / sizeof *rnd_fn), cuts, bad);""")]
d = tempfile.mkdtemp()
c_path, exe = os.path.join(d, 't.c'), os.path.join(d, 't.exe')
open(c_path, 'w').write('\n'.join(src))
arch = ['-march=x86-64-v3'] if os.environ.get('PROCESSOR_ARCHITECTURE', os.uname().machine if hasattr(os, 'uname') else '').lower() in ('amd64', 'x86_64') else []
subprocess.run([cc, '-O1', '-DGUEST_VOLATILE', '-w', *arch, '-I', os.path.join(root, 'runtime'), c_path, '-o', exe], check=True)
sys.exit(subprocess.run([exe]).returncode)
