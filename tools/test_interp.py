"""The interpreter for code a mod changed (runtime/hle/interp.c) against the translator (tools/lifter.py, simd='c'):
instruction words of every class and variant the translator handles, each run as its translated C statement and by
interp_op on the same random CPU state, the whole Cpu and a scratch memory block compared bit for bit. Words the
translator refuses must make interp_op return false and change nothing. The translated statements are compiled with the
game code's flags (-march=x86-64-v3), interp.c with the runtime's (plain x86-64). No game data; x86-64 hosts, about
half a minute. --words FILE (little-endian u32) tests those words as well."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import platform
import random
import re
import shlex
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
from lifter import Lifter, Unsupported  # noqa: E402

BUF = 0x200000000     # the scratch memory's address (literal loads are translated with their address)
BUF_SIZE = 0x40000
MID = BUF + 0x10000   # base registers point here: offsets reach -1 KiB .. +64 KiB

# (fixed bits, their mask): the other bits are random
TEMPLATES = {
    'dp_imm': [(0x10000000, 0x1c000000)],
    'dp_reg': [(0x0a000000, 0x1f000000), (0x0b000000, 0x1f200000), (0x0b200000, 0x1fe00000), (0x1a000000, 0x1fe00000),
               (0x1a400000, 0x1fe00000), (0x1a800000, 0x1fe00000), (0x1ac00000, 0x5fe00000), (0x5ac00000, 0x5fff0000),
               (0x1b000000, 0x7f000000), (0x0a000000, 0x0e000000)],
    'system': [(0xd5000000, 0xffc00000), (0xd503201f, 0xfffff01f), (0xd503301f, 0xfffff01f), (0xd50b7420, 0xffffffe0),
               (0xd5080000, 0xfff80000), (0xd5300000, 0xfff00000), (0xd51b0000, 0xffff0000), (0xd53b0000, 0xffff0000),
               (0xd51bd040, 0xffffffe0), (0xd53bd040, 0xffffffc0), (0xd53be000, 0xffffff80), (0xd51b4200, 0xffffffe0),
               (0xd53b4200, 0xffffffe0), (0xd51b4400, 0xffffffc0), (0xd53b4400, 0xffffffc0), (0xd53800e0, 0xffffff00),
               (0xd5380000, 0xffffff00)],
    'ldst': [(0x08000000, 0x3f000000), (0x18000000, 0x3f000000), (0x28000000, 0x3e000000), (0x38000000, 0x3f200000),
             (0x38200800, 0x3f200c00), (0x39000000, 0x3f000000), (0x08000000, 0x0e000000)],
    'ldst_simd': [(0x0c000000, 0xbfbf0000), (0x0c800000, 0xbfa00000), (0x0d000000, 0xbf9f0000),
                  (0x0d800000, 0xbf800000), (0x1c000000, 0x3f000000), (0x2c000000, 0x3e000000),
                  (0x3c000000, 0x3f200000), (0x3c200800, 0x3f200c00), (0x3d000000, 0x3f000000)],
    'fp_scalar': [(0x1e000000, 0x7f200000), (0x1e200000, 0x7f20fc00), (0x1e200000, 0xff200000), (0x1e204000, 0xff207c00),
                  (0x1e202000, 0xff20fc07), (0x1e201000, 0xff201fe0), (0x1e200400, 0xff200c00),
                  (0x1e200800, 0xff200c00), (0x1e200c00, 0xff200c00), (0x1f000000, 0xff000000)],
    'simd_vector': [(0x0e200400, 0x9f200400), (0x0e200000, 0x9f200c00), (0x0e200800, 0x9f3e0c00),
                    (0x0e300800, 0x9f3e0c00), (0x0e000400, 0x9fe08400), (0x0e000000, 0xbf208c00),
                    (0x0e000800, 0xbf208c00), (0x2e000000, 0xbf208400), (0x0f000400, 0x9ff80400),
                    (0x0f000400, 0x9f800400), (0x0f000000, 0x9f000400)],
    'simd_scalar': [(0x5e200400, 0xdf200400), (0x5e200000, 0xdf200c00), (0x5e200800, 0xdf3e0c00),
                    (0x5e300800, 0xdf3e0c00), (0x5e000400, 0xdfe08400), (0x5f000400, 0xdf800400),
                    (0x5f000000, 0xdf000400)],
    'crypto': [(0x4e280800, 0xff3e0c00), (0x5e000000, 0xff208c00), (0x5e280800, 0xff3e0c00)],
    'fp_any': [(0x0e000000, 0x0e000000)],
    'any': [(0, 0)],
}
# words kept per class at most, and candidates tried
KEEP = {'dp_imm': 2500, 'dp_reg': 4000, 'system': 500, 'ldst': 4000, 'ldst_simd': 4000, 'fp_scalar': 4000,
        'simd_vector': 9000, 'simd_scalar': 3500, 'crypto': 200, 'fp_any': 1000, 'any': 500}
CANDIDATES = {'simd_vector': 250000, 'simd_scalar': 150000, 'fp_scalar': 100000, 'ldst': 60000, 'ldst_simd': 60000}
REFUSED = 1500  # refused words kept per class


def bits(w, lo, n):
    return (w >> lo) & ((1 << n) - 1)


def candidate(r, value, mask):
    w = r.getrandbits(32)
    # register 31 and repeated registers often
    for lo in (0, 5, 16, 10):
        p = r.random()
        if p < 0.08:
            w |= 31 << lo
        elif p < 0.16 and lo:
            w = (w & ~(31 << lo)) | ((w & 31) << lo)
    return (w & ~mask | value) & 0xffffffff


def lifted(lifter, w, pc):
    """The statement, or None for what interp_op must refuse."""
    try:
        insn = lifter.lift(w, pc)
    except Unsupported:
        return None
    if insn.kind != 'op' or insn.code.startswith('rt_svc'):
        return None
    return insn.code


def undefined_c(w):
    """Reserved encodings the translator accepts but whose C shifts a 32-bit value by 32 or more (nothing to compare)."""
    if bits(w, 31, 1):
        return False
    if bits(w, 23, 6) == 0b100110:  # SBFM
        return bits(w, 29, 2) == 0 and bits(w, 10, 6) >= 32
    if bits(w, 23, 6) == 0b100111:  # EXTR
        return bits(w, 10, 6) >= 32
    if bits(w, 24, 5) == 0b01011 and not bits(w, 21, 1):  # add/sub shifted
        return bits(w, 10, 6) >= 32
    return False


def pick_pc(r, w):
    if bits(w, 27, 3) == 0b011 and bits(w, 25, 1) == 0 and bits(w, 24, 2) == 0:  # literal load
        imm = bits(w, 5, 19)
        imm -= (imm >> 18) << 19
        return (MID + r.randrange(-1024, 1024) * 4 - imm * 4) & (2 ** 64 - 1)
    return r.getrandbits(48) & ~3


class Case:
    def __init__(self, w, pc, code, cls):
        self.w, self.pc, self.code, self.cls = w, pc, code, cls
        self.run = code is not None
        self.mem, self.rn, self.rm = 0, -1, -1
        if code is None:
            return
        if undefined_c(w):
            self.run = False
        if code.startswith('memset'):  # DC ZVA
            if w & 31 == 31:
                self.run = False
            self.mem, self.rn = 1, w & 31
        elif re.search(r'\b(LD|ST)(8|16|32|64|128)\(|\b(ldx|stx|lda|stl)p?\d+\(|sl_(ld|st)', code):
            literal = bits(w, 27, 3) == 0b011 and bits(w, 24, 2) == 0 and bits(w, 25, 1) == 0
            self.mem = 1
            if not literal:
                self.rn = bits(w, 5, 5)
                if bits(w, 27, 3) == 0b111 and bits(w, 24, 2) == 0 and bits(w, 21, 1) and bits(w, 10, 2) == 2:
                    self.rm = bits(w, 16, 5)
                    if self.rm == self.rn and self.rm != 31:  # base + base: nowhere
                        self.run = False
            if bits(w, 24, 6) == 0b001000:  # exclusives, LDAR / STLR: aligned
                self.mem = 2


def generate(lifter, r, extra):
    cases = []
    for cls, templates in TEMPLATES.items():
        groups, refused, seen = {}, [], set()
        for i in range(CANDIDATES.get(cls, 30000)):
            w = candidate(r, *templates[i % len(templates)])
            if w in seen:
                continue
            seen.add(w)
            pc = pick_pc(r, w)
            code = lifted(lifter, w, pc)
            if code is None:
                if len(refused) < REFUSED:
                    refused.append(Case(w, pc, None, cls))
                continue
            # a variant: the statement without its numbers, and the word without its registers
            key = (re.sub(r'0x[0-9a-f]+(ull|u)?|\d+', '', code), w & 0xffc0fc00)
            g = groups.setdefault(key, [])
            if len(g) < 12:
                g.append(Case(w, pc, code, cls))
        # every variant once, then a second word of each, and so on
        order = list(groups.values())
        r.shuffle(order)
        kept = [g[i] for i in range(12) for g in order if i < len(g)][:KEEP[cls]]
        cases += kept + refused
    for w in extra:
        pc = pick_pc(r, w)
        cases.append(Case(w, pc, lifted(lifter, w, pc), 'words'))
    return cases


HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <xmmintrin.h>
#include "cpu.h"
#include "hle/interp.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
uint64_t rt_ticks(void) { return 0x123456789abull; }
typedef struct { uint32_t w; uint64_t pc; GuestFn fn; int run, mem, rn, rm; } Case;
@TABLES@
#define BUF ((uint8_t *)@BUF@ull)
#define BUF_SIZE @BUF_SIZE@
#define MID (@MID@ull)

static uint64_t s_seed = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) {
    s_seed ^= s_seed << 13, s_seed ^= s_seed >> 7, s_seed ^= s_seed << 17;
    return s_seed;
}
static uint64_t rnd_x(void) {
    static const uint64_t k[] = {0, 1, 2, ~0ull, ~1ull, 0x7fffffffull, 0x80000000ull, 0xffffffffull,
                                 0x7fffffffffffffffull, 0x8000000000000000ull, 31, 32, 63, 64};
    switch (rnd() & 3) {
    case 0: return k[rnd() % (sizeof k / sizeof *k)];
    case 1: return (uint64_t)((int64_t)(rnd() % 4096) - 2048);
    default: return rnd() >> (rnd() % 3 ? 0 : rnd() % 64);
    }
}
static uint32_t rnd_f32(void) {
    uint32_t s = (uint32_t)(rnd() & 1) << 31, m = (uint32_t)rnd() & 0x7fffff;
    switch (rnd() % 12) {
    case 0: return s;                                        // zero
    case 1: return s | 0x7f800000;                           // inf
    case 2: return s | 0x7fc00000 | m;                       // quiet NaN
    case 3: return s | 0x7f800000 | (m & 0x3fffff) | 1;      // signalling NaN
    case 4: return s | (m | 1);                              // denormal
    case 5: return s | (rnd() & 1 ? 0x00800000 : 0x007fffff);
    case 6: return s | 0x7f7fffff - (uint32_t)(rnd() % 3);
    case 7: return s | (uint32_t)(127 + (int)(rnd() % 70) - 4) << 23 | (rnd() & 1 ? m : m & 0x700000);
    case 8: return s | (uint32_t)(rnd() % 60) << 23 | m;
    default: return (uint32_t)rnd();
    }
}
static uint64_t rnd_f64(void) {
    uint64_t s = (rnd() & 1) << 63, m = rnd() & 0xfffffffffffffull;
    switch (rnd() % 12) {
    case 0: return s;
    case 1: return s | 0x7ff0000000000000ull;
    case 2: return s | 0x7ff8000000000000ull | m;
    case 3: return s | 0x7ff0000000000000ull | (m & 0x7ffffffffffffull) | 1;
    case 4: return s | (m | 1);
    case 5: return s | (rnd() & 1 ? 0x0010000000000000ull : 0x000fffffffffffffull);
    case 6: return s | (0x7fefffffffffffffull - rnd() % 3);
    case 7: return s | (uint64_t)(1023 + (int)(rnd() % 140) - 8) << 52 | (rnd() & 1 ? m : m & 0xe000000000000ull);
    case 8: return s | (uint64_t)(870 + rnd() % 30) << 52 | m;  // about the single format's denormals
    default: return rnd();
    }
}
static void random_state(Cpu *c) {
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 31; i++) c->x[i] = rnd_x();
    c->sp = rnd_x();
    c->pc = rnd();
    c->nzcv = (rnd() & 15) << 28;
    c->tpidr = rnd(), c->tpidrro = rnd();
    c->excl_addr = rnd(), c->excl_val = rnd(), c->excl_val2 = rnd();
    c->thread = (void *)(uintptr_t)rnd();
    static const uint32_t modes[] = {0, 0, 0, 0x01000000, 0x01000000, 0x00400000, 0x00800000, 0x00c00000, 0x02000000,
                                     0x03000000, 0x01400000, 0x01c00000, 0x04000000, 0x07000000};
    c->fpcr = modes[rnd() % (sizeof modes / sizeof *modes)];
    c->fpsr = rnd() & 0xf800009full;
    int same = (int)(rnd() & 7);  // some registers with equal or nearly equal lanes (compares)
    for (int i = 0; i < 32; i++) {
        uint32_t *p = (uint32_t *)&c->v[i];
        uint64_t *q = (uint64_t *)&c->v[i];
        int kind = (int)(rnd() % 5);
        if (kind < 2) for (int j = 0; j < 4; j++) p[j] = rnd_f32();
        else if (kind < 4) for (int j = 0; j < 2; j++) q[j] = rnd_f64();
        else q[0] = rnd(), q[1] = rnd();
        if (same == 0 && i) c->v[i] = c->v[rnd() % i];
    }
}
// the host's state as the game has it for this FPCR (runtime/hle/fiber.c)
static void host_fpcr(const Cpu *c) { _mm_setcsr(0x1f80 | ((c->fpcr & 0x1c00000) == 0x1000000 ? 0x8040 : 0)); }

// base and index registers into the scratch block
static void point(Cpu *c, const Case *t) {
    if (!t->mem) return;
    uint64_t base = MID + (rnd() % 512) * 16;
    if (t->mem == 1 && rnd() % 3 == 0) base += rnd() % 16;
    if (t->rn >= 0) {
        if (t->rn == 31) c->sp = base;
        else c->x[t->rn] = base;
    }
    if (t->rm >= 0 && t->rm != 31 && t->rm != t->rn) {
        uint32_t option = (t->w >> 13) & 7;
        int64_t i = (int64_t)(rnd() % 1001) - (option >= 6 ? 500 : 0);  // (times 16 at most)
        if (option == 2) c->x[t->rm] = (rnd() << 32) | (uint32_t)i;
        else if (option == 6) c->x[t->rm] = (rnd() << 32) | (uint32_t)(int32_t)i;
        else c->x[t->rm] = (uint64_t)i;
    }
    if (rnd() & 1) {  // an exclusive store that can succeed
        c->excl_addr = base;
        memcpy(&c->excl_val, (void *)(uintptr_t)base, 8);
        memcpy(&c->excl_val2, (void *)(uintptr_t)(base + 8), 8);
    }
}

static int diff(const Cpu *a, const Cpu *b) {
    int n = 0;
#define F(name, x, y) if ((x) != (y)) printf(" %s %016llx/%016llx", name, (unsigned long long)(x), (unsigned long long)(y)), n++
    char s[8];
    for (int i = 0; i < 32; i++) { snprintf(s, sizeof s, "x%d", i); F(s, a->x[i], b->x[i]); }
    F("sp", a->sp, b->sp); F("pc", a->pc, b->pc); F("nzcv", a->nzcv, b->nzcv); F("tpidr", a->tpidr, b->tpidr);
    F("excl_addr", a->excl_addr, b->excl_addr); F("excl_val", a->excl_val, b->excl_val);
    F("excl_val2", a->excl_val2, b->excl_val2); F("fpcr", a->fpcr, b->fpcr); F("fpsr", a->fpsr, b->fpsr);
    for (int i = 0; i < 32; i++) {
        snprintf(s, sizeof s, "v%d.lo", i);
        F(s, (uint64_t)a->v[i], (uint64_t)b->v[i]);
        snprintf(s, sizeof s, "v%d.hi", i);
        F(s, (uint64_t)(a->v[i] >> 64), (uint64_t)(b->v[i] >> 64));
    }
    if (!n && memcmp(a, b, sizeof *a)) printf(" (other bytes of Cpu)"), n++;
    return n;
}

int main(void) {
#ifdef _WIN32
    void *m = VirtualAlloc(BUF, BUF_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *m = mmap(BUF, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (m != BUF) return puts("cannot map the scratch block"), 2;
    static uint8_t pristine[BUF_SIZE], after[BUF_SIZE];
    for (int i = 0; i < BUF_SIZE; i += 8) {
        uint64_t v = rnd();
        memcpy(pristine + i, &v, 8);
    }
    memcpy(BUF, pristine, BUF_SIZE);
    int failures = 0, total = 0;
    for (int k = 0; k < (int)(sizeof tables / sizeof *tables); k++) {
        for (const Case *t = tables[k]; t->pc != ~0ull; t++, total++) {
            int want = t->fn != NULL, got = interp_op(NULL, t->w, t->pc), bad = 0;
            if (got != want) {
                bad = 1;
                if (failures < 20) printf("case %d: interp_op(NULL) says %d\n", total, got);
            }
            for (int round = 0; round < (t->run || !want ? (t->mem ? 3 : 4) : 0) && !bad; round++) {
                Cpu start, a, b;
                random_state(&start);
                point(&start, t);
                a = start, b = start;
                unsigned csr = 0x1f80;
                int ok;
                if (want) {
                    host_fpcr(&start);
                    t->fn(&a);
                    csr = _mm_getcsr();
                    if (t->mem) memcpy(after, BUF, BUF_SIZE), memcpy(BUF, pristine, BUF_SIZE);
                }
                host_fpcr(&start);
                ok = interp_op(&b, t->w, t->pc);
                unsigned csr2 = _mm_getcsr();
                _mm_setcsr(0x1f80);
                int memory = 0;
                if (t->mem) {
                    memory = memcmp(want ? after : pristine, BUF, BUF_SIZE) != 0;
                    memcpy(BUF, pristine, BUF_SIZE);
                }
                if (ok != want || memcmp(&a, &b, sizeof a) || memory || (want && (csr ^ csr2) & ~0x3fu)) {
                    bad = 1;
                    if (failures < 20) {
                        printf("case %d (fpcr %08llx):", total, (unsigned long long)start.fpcr);
                        if (ok != want) printf(" returned %d", ok);
                        if (memory) printf(" memory differs");
                        if (want && (csr ^ csr2) & ~0x3fu) printf(" MXCSR %x/%x", csr, csr2);
                        diff(&a, &b);
                        printf("\n");
                    }
                }
            }
            failures += bad;
        }
    }
    printf("done %d %d\n", total, failures);
    return failures != 0;
}
'''


def build_and_run(cases, work):
    cc = shlex.split(os.environ.get('CC', 'clang'))
    exe = work / ('interp-test.exe' if os.name == 'nt' else 'interp-test')
    game = ['-std=gnu11', '-O1', '-march=x86-64-v3', '-fno-strict-aliasing', '-DGUEST_VOLATILE', '-w',
            '-I' + str(ROOT / 'runtime')]
    runtime = ['-std=gnu11', '-O2', '-mcx16', '-Wall', '-Wextra', '-fno-strict-aliasing', '-I' + str(ROOT / 'runtime')]
    files = max(1, min(32, len(cases) // 1200 + 1, 2 * (os.cpu_count() or 4)))
    per = (len(cases) + files - 1) // files
    jobs, names = [], []
    for j in range(files):
        src = work / f'lifted_{j}.c'
        with open(src, 'w') as f:
            f.write('#include <stdint.h>\n#include "cpu.h"\n#include "simd.h"\n'
                    'typedef struct { uint32_t w; uint64_t pc; GuestFn fn; int run, mem, rn, rm; } Case;\n')
            rows = []
            for k in range(j * per, min(len(cases), (j + 1) * per)):
                t = cases[k]
                if t.code is not None and t.run:
                    f.write(f'static void t{k}(Cpu *c) {{ (void)c; {t.code} }}\n')
                    fn = f't{k}'
                else:  # a refused word, or one only asked about
                    fn = 'none' if t.code is not None else '0'
                rows.append(f'{{0x{t.w:08x}u, 0x{t.pc:x}ull, {fn}, {int(t.run)}, {t.mem}, {t.rn}, {t.rm}}},')
            table = f'const Case cases_{j}[] = {{\n' + '\n'.join(rows) + '\n{0, ~0ull, 0, 0, 0, 0, 0}};\n'
            f.write('static void none(Cpu *c) { (void)c; }\n' + table)
        names.append(f'cases_{j}')
        jobs.append(cc + game + ['-c', str(src), '-o', str(src.with_suffix('.o'))])
    harness = work / 'harness.c'
    tables = ''.join(f'extern const Case {n}[];\n' for n in names) + \
             f'static const Case *const tables[] = {{{", ".join(names)}}};'
    harness.write_text(HARNESS.replace('@TABLES@', tables).replace('@BUF_SIZE@', str(BUF_SIZE))
                       .replace('@BUF@', hex(BUF)).replace('@MID@', hex(MID)))
    jobs.append(cc + runtime + ['-c', str(harness), '-o', str(work / 'harness.o')])
    jobs.append(cc + runtime + ['-c', str(ROOT / 'runtime' / 'hle' / 'interp.c'), '-o', str(work / 'interp.o')])
    with ThreadPoolExecutor(os.cpu_count() or 4) as pool:
        if any(pool.map(lambda cmd: subprocess.run(cmd).returncode, jobs)):
            print('FAILED: compile')
            raise SystemExit(1)
    objs = [str(work / f'lifted_{j}.o') for j in range(files)] + [str(work / 'harness.o'), str(work / 'interp.o')]
    subprocess.run(cc + ['-o', str(exe)] + objs + ([] if os.name == 'nt' else ['-lm']), check=True)
    return subprocess.run([str(exe)], capture_output=True, text=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--words', help='little-endian u32 instruction words to test as well')
    ap.add_argument('--seed', type=int, default=1)
    args = ap.parse_args()
    if platform.machine().lower() not in ('amd64', 'x86_64'):
        print('OK: skipped (interp_op is x86-64 only)')
        return
    extra = []
    if args.words:
        data = Path(args.words).read_bytes()
        extra = list(dict.fromkeys(struct.unpack(f'<{len(data) // 4}I', data[:len(data) // 4 * 4])))
    r = random.Random(args.seed)
    cases = generate(Lifter(0, simd='c'), r, extra)
    with tempfile.TemporaryDirectory() as d:
        res = build_and_run(cases, Path(d))
    count = {}
    for t in cases:
        c = count.setdefault(t.cls, [0, 0, 0])
        c[0 if t.code is None else 1 if t.run else 2] += 1
    for cls, (refused, run, asked) in count.items():
        print(f'  {cls}: {run} compared, {refused} refused' + (f', {asked} only asked about' if asked else ''))
    for line in res.stdout.splitlines():
        m = re.match(r'case (\d+)(.*)', line)
        if m:
            t = cases[int(m.group(1))]
            print(f'MISMATCH {t.w:08x} pc {t.pc:x}: {t.code}\n   {m.group(2)[:300]}')
        else:
            print(line[:300])
    if args.words:
        refused = sum(1 for t in cases if t.cls == 'words' and t.code is None)
        print(f'--words: {len(extra)} distinct words, {len(extra) - refused} the translator handles')
    if res.returncode:
        print(f'FAILED (exit {res.returncode}) {res.stderr[:500]}')
        sys.exit(1)
    print(f'OK: {len(cases)} words')


if __name__ == '__main__':
    main()
