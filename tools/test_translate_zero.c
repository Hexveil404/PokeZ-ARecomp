// Test of the Maxwell shader translator's track_zero (runtime/nvn/maxwell/translate.c). The game's compiler writes n / d for
// whole numbers as a chain of about 17 instructions, also where n is 0. The translator then writes the chain's two float
// products as 0, which a driver may not do itself (0.0 * x isn't 0 for an infinite x).
//
// Random registers, orders and copies, a dividend of 0 or not, unrelated instructions in between and ways that part and meet
// again (by branches, SSY / SYNC, PBK / BRK or a jump table), and in three of four programs a fault: any bit of any word, any
// register, a step that only copies, a register of the chain written over (always, or on one of the ways), or steps that one
// of the ways leaves out. In some a loop goes round a few of the steps and may write over their registers for its next turn.
// Each program runs here, instruction by instruction, every branch either way: wherever the translation has 0 for a product,
// the instruction has to give 0, for d = 0 too. In a 0 / d without a fault or a loop both products have to be found.
//
// usage: test_translate_zero [programs] [seed]
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/maxwell/shader.h"
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; }  // (rt_grow, out of memory)
void rt_fatal_trace(void) { abort(); }

static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float flt(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static float cut(double e) {  // towards zero (e: exact)
    const float f = (float)e;
    return isfinite(e) && fabs((double)f) > fabs(e) ? flt(bits(f) - 1) : f;
}
static uint32_t to_u32(float f) { return f >= 4294967296.0f ? 0xFFFFFFFFu : f > 0 ? (uint32_t)f : 0; }

static uint32_t rs;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13, rs ^= rs >> 17, rs ^= rs << 5; return (rs >> 8) % n; }
static uint32_t rnd32(void) { return (rnd(1 << 16) << 16 | rnd(1 << 16)) >> rnd(32); }

enum { MAX = 200, TABLES = 32, ENTRIES = 5 };
typedef enum { WORD, BRA, SSY, PBK, SYNC, BRK, LDC, BRX } Kind;  // LDC and BRX: `to` is the table
static uint64_t prog[MAX];  // (WORD)
static Kind kind[MAX];
static bool cond[MAX];      // (BRA, SYNC, BRK: if p0)
static int to[MAX];         // (BRA, SSY, PBK: which instruction)
static int nprog;
static int table[TABLES][ENTRIES], ntables;  // (which instruction; -1: the end)
static uint64_t ra(int r) { return (uint64_t)r << 8; }
static uint64_t rb(int r) { return (uint64_t)r << 20; }
static uint64_t rc(int r) { return (uint64_t)r << 39; }
static int trap;  // (a fault, one in `trap` places: a register of the chain is written, always or on one way, or one way leaves a step out)
static int flow(Kind k, bool cond_) {
    if (nprog == MAX) return MAX - 1;
    prog[nprog] = 0, kind[nprog] = k, cond[nprog] = cond_, to[nprog] = 0;
    return nprog++;
}
static void add(uint64_t w) { prog[flow(WORD, false)] = w; }
static uint64_t unrelated(void) { return 0x5c10000000070000ull | (40 + rnd(8)) | ra((int)rnd(48)) | rb((int)rnd(48)); }  // (sets registers 40 and up)
static uint64_t overwrite(void) {  // (MOV32I, no step of the chain, or a copy)
    return rnd(2) ? 0x010000000007f000ull | (1 + rnd(34)) | (uint64_t)(rnd(4) ? rnd32() : 0x7F800002u) << 20 : 0x5c98078000070000ull | (1 + rnd(34)) | rb((int)rnd(48));
}
static int jump_table(void) {
    const int t = ntables < TABLES ? ntables++ : 0;
    for (int k = 0; k < ENTRIES; k++) table[t][k] = -1;
    to[flow(LDC, false)] = t, to[flow(BRX, false)] = t;
    return t;
}
static void ways(uint64_t last) {  // ways that meet again after this; `last` is on one of them only
    const bool brk = rnd(2);
    const Kind push = brk ? PBK : SSY, pop = brk ? BRK : SYNC;
    int a, b, t;
    switch (rnd(5)) {
    case 0:  // if
        a = flow(BRA, true);
        for (int i = rnd(3); i > 0; i--) add(unrelated());
        add(last), to[a] = nprog;
        break;
    case 1:  // both ways end with a SYNC (or BRK)
        a = flow(push, false), flow(pop, true);
        if (rnd(2)) add(unrelated());
        add(last), flow(pop, false), to[a] = nprog;
        break;
    case 2:  // one with a SYNC (or BRK), the other one goes on there
        a = flow(BRA, true), b = flow(push, false), add(last), flow(pop, false);
        to[a] = nprog, add(unrelated()), to[b] = nprog;
        break;
    case 3:  // a jump table: two cases and past them
        t = jump_table();
        table[t][0] = nprog, add(unrelated()), a = flow(BRA, false);
        table[t][1] = nprog, add(last);
        table[t][2] = to[a] = nprog;
        break;
    default:  // a jump table on one way, into the other one
        a = flow(BRA, true), add(last), t = jump_table();
        to[a] = nprog, add(unrelated());
        table[t][0] = nprog, add(unrelated());
        table[t][1] = nprog;
    }
}
static int loops, loop_at, loop_out;  // loops: 0 none, 1 to come, 2 inside (from loop_at; loop_out: its PBK or -1), 3 done
static void loop_end(void) {
    if (rnd(4)) add(overwrite());
    if (loop_out >= 0) flow(BRK, true);
    to[flow(BRA, loop_out < 0)] = loop_at;
    if (loop_out >= 0) to[loop_out] = nprog;
    loops = 3;
}
static void put(uint64_t w) {
    const bool fault = trap && rnd((uint32_t)trap) == 0;
    const int way = fault ? (int)rnd(3) : 3;
    if (loops == 1 && rnd(10) == 0) loop_out = rnd(2) ? flow(PBK, false) : -1, loop_at = nprog, loops = 2;
    if (rnd(3) == 0) add(unrelated());
    if (rnd(12) == 0 || way == 0) ways(way == 0 ? overwrite() : unrelated());
    if (way == 1) add(overwrite());
    if (way == 2) ways(w);
    else add(w);
    if (loops == 2 && rnd(4) == 0) loop_end();
}
static int pool[32], npool;
static int mul[2], muls;  // (where the chain's float products are)
static int fresh(void) { return npool ? pool[--npool] : 0; }
static int product(int x, int y) {
    if (rnd(2)) { const int k = x; x = y, y = k; }
    const int lo = fresh(), mid = fresh(), r = fresh();
    const uint64_t a = 0x5b007f8000070000ull | lo | ra(x) | rb(y), b = 0x5b007fa800070000ull | mid | ra(x) | rb(y);
    const bool swap = rnd(2);
    put(swap ? b : a), put(swap ? a : b);
    put(0x5b30001800070000ull | r | ra(x) | rb(mid) | rc(lo));
    return r;
}
static int minus(int x, int y) {
    const int r = fresh();
    put(rnd(2) ? 0x5c11000000070000ull | r | ra(x) | rb(y) : 0x5c12000000070000ull | r | ra(y) | rb(x));
    return r;
}
static int plus(int x, int y) {
    const int r = fresh();
    const bool swap = rnd(2);
    put(0x5c10000000070000ull | r | ra(swap ? y : x) | rb(swap ? x : y));
    return r;
}
static int round_of(int x, int inv) {
    const int f = fresh(), m = fresh(), q = fresh();
    put(0x5cb8018000070a00ull | f | rb(x));
    const bool swap = rnd(2);
    put(0x5c68118000070000ull | m | ra(swap ? f : inv) | rb(swap ? inv : f)), mul[muls++] = nprog - 1;
    put(0x5cb0118000070a00ull | q | rb(m));
    return q;
}
static int copy(int r) { if (rnd(6)) return r; const int k = fresh(); put(0x5c98078000070000ull | k | rb(r)); return k; }
enum { D = 2 };
static void build(int n) {  // n / d or -(n / d), n: a register, 255: 0
    nprog = npool = muls = ntables = 0;
    for (int i = 0; i < 32; i++) pool[i] = 3 + i;
    for (int i = 31; i > 0; i--) { const int k = (int)rnd((uint32_t)i + 1), x = pool[i]; pool[i] = pool[k], pool[k] = x; }
    npool = 32;
    if (rnd(3) == 0) {  // (registers that hold one thing or another when the chain starts)
        const int over = flow(BRA, true);
        for (int i = 0; i < 4; i++) add(0x010000000007f000ull | (1 + rnd(34)) | (uint64_t)rnd32() << 20);
        to[over] = nprog;
    }
    const int f = fresh(), r = fresh(), inv = fresh();
    put((rnd(2) ? 0x5cb8000000070a00ull : 0x5cb8018000070a00ull) | f | rb(D));
    put(0x5080000000470000ull | r | ra(f)), put(0x1c0fffffffe70000ull | inv | ra(r));
    const int q1 = round_of(copy(n), inv), rest1 = minus(n, product(q1, copy(D))), q2 = round_of(rest1, inv);
    const int q = plus(copy(q1), q2), rest = minus(n, product(q, D)), ge = rnd(2) ? D : fresh();
    put(0x5b5c038000070000ull | ge | ra(rest) | rb(D));
    put(rnd(2) ? 0x5c11000000070000ull | 36 | ra(q) | rb(ge) : 0x5c12000000070000ull | 36 | ra(ge) | rb(q));
    if (loops == 2) loop_end();
}
// Runs the steps the chain is made of; false: a word this doesn't know.
static bool step(uint64_t w, uint32_t *r) {
    r[255] = 0;
    const int d = w & 255, a = w >> 8 & 255, b = w >> 20 & 255, c = w >> 39 & 255;
    const uint64_t A = 255ull << 8, B = 255ull << 20, C = 255ull << 39, k = w & ~255ull;
    uint32_t x;
    if ((k & ~B) == 0x5cb8000000070a00ull) x = bits((float)r[b]);
    else if ((k & ~B) == 0x5cb8018000070a00ull) x = bits(cut(r[b]));
    else if ((k & ~A) == 0x5080000000470000ull) x = bits(1.0f / flt(r[a]));
    else if ((k & ~(A | 0xFFFFFFFFull << 20)) == 0x1c00000000070000ull) x = r[a] + (uint32_t)(w >> 20);
    else if ((k & ~(A | B)) == 0x5c68118000070000ull) x = bits(cut((double)flt(r[a]) * flt(r[b])));
    else if ((k & ~(A | B)) == 0x5c68100000070000ull) x = bits(flt(r[a]) * flt(r[b]));
    else if ((k & ~B) == 0x5cb0118000070a00ull) x = to_u32(flt(r[b]));
    else if ((k & ~(A | B)) == 0x5b007f8000070000ull) x = (r[a] & 0xFFFF) * (r[b] & 0xFFFF);
    else if ((k & ~(A | B)) == 0x5b007fa800070000ull) x = ((r[a] & 0xFFFF) * (r[b] >> 16) & 0xFFFF) | r[b] << 16;
    else if ((k & ~(A | B | C)) == 0x5b30001800070000ull) x = ((r[a] >> 16) * (r[b] >> 16) << 16) + r[c] + (r[b] << 16);
    else if ((k & ~(A | B)) == 0x5c10000000070000ull) x = r[a] + r[b];
    else if ((k & ~(A | B)) == 0x5c11000000070000ull) x = r[a] - r[b];
    else if ((k & ~(A | B)) == 0x5c12000000070000ull) x = r[b] - r[a];
    else if ((k & ~(A | B)) == 0x5b5c038000070000ull) x = r[a] >= r[b] ? 0xFFFFFFFFu : 0;
    else if ((k & ~B) == 0x5c98078000070000ull) x = r[b];
    else if ((k & ~(0xFFFFFFFFull << 20)) == 0x010000000007f000ull) x = (uint32_t)(w >> 20);
    else return false;
    if (d != 255) r[d] = x;
    return true;
}

int main(int argc, char **argv) {
    const int programs = argc > 1 ? atoi(argv[1]) : 40000;
    rs = argc > 2 ? (uint32_t)atoi(argv[2]) * 2654435761u + 1 : 1;
    int found = 0, missed = 0, taken = 0, bad = 0, ran = 0, unknown = 0, with[8] = {0}, looped = 0;
#ifdef _WIN32
    _putenv("LARECOMP_SAVE_MSL=1");  // (the translation says which instruction each line is from)
#else
    setenv("LARECOMP_SAVE_MSL", "1", 1);
#endif
    for (int i = 0; i < programs; i++) {
        const int n = rnd(4) ? 255 : 1, fault = (int)rnd(4);  // 1: a bit, 2: a register or only a copy, 3: `trap`
        trap = fault == 3 ? 12 : 0, loops = rnd(5) == 0;
        build(n);
        if (nprog >= MAX - 1) continue;
        if (fault == 1 || fault == 2) {
            int at;
            do at = (int)rnd((uint32_t)nprog); while (kind[at] != WORD);
            if (fault == 1) prog[at] ^= 1ull << rnd(64);
            else if (rnd(3) == 0) prog[at] = 0x5c98078000070000ull | (prog[at] & 255) | rb((int)(prog[at] >> (rnd(2) ? 8 : 20) & 255));
            else { const int f = (int[]){0, 8, 20, 39}[rnd(4)]; prog[at] = (prog[at] & ~(255ull << f)) | (uint64_t)(rnd(4) ? 1 + rnd(48) : 255) << f; }
        }
        // (every fourth word is no instruction; the constants, here the jump tables, come after the code)
        enum { CODE = 0x80 + (MAX + 8) * 2 * 8 };
        static uint8_t code[CODE + 4 * TABLES * ENTRIES + 1024];
        memset(code, 0, sizeof code);
        uint64_t *w = (uint64_t *)(code + 0x80);
        int32_t *constants = (int32_t *)(code + CODE);
        bool has[8] = {false};
        #define WORD_OF(k) ((k) + (k) / 3 + 1)
        for (int k = 0; k < nprog; k++) {
            const uint64_t g = cond[k] ? 0 : 7ull << 16, rel = (uint64_t)((int64_t)(WORD_OF(to[k]) - WORD_OF(k) - 1) * 8 & 0xFFFFFF) << 20;
            uint64_t x = prog[k];
            switch (kind[k]) {
            case WORD: break;
            case BRA: x = 0xe24000000000000full | g | rel; break;
            case SSY: x = 0xe290000000000000ull | rel; break;
            case PBK: x = 0xe2a0000000000000ull | rel; break;
            case SYNC: x = 0xf0f800000000000full | g; break;
            case BRK: x = 0xe34000000000000full | g; break;
            case LDC: x = 0xef94001000070000ull | 48 | ra(49) | (uint64_t)(to[k] * ENTRIES * 4) << 20; break;  // (r48 = c[1][r49 + table])
            case BRX:
                x = 0xe25000000007000full | ra(48);
                for (int q = 0; q < ENTRIES; q++)  // (an entry: the target, from the instruction after the BRX)
                    constants[to[k] * ENTRIES + q] = table[to[k]][q] < 0 ? INT32_MIN : (WORD_OF(table[to[k]][q]) - WORD_OF(k) - 1) * 8;
            }
            w[WORD_OF(k)] = x, has[kind[k]] = true;
        }
        w[WORD_OF(nprog)] = 0xe30000000007000full;  // EXIT
        ShaderKey key = {0};
        key.glsl = 1;
        ShaderInfo *s = maxwell_translate(code, CODE, STAGE_VERTEX, &key);
        const char *text = s && s->msl ? strstr(s->msl, "void main()") : NULL;
        bool zero[MAX] = {false}, any = false;  // (products written as 0)
        int at = -1;
        for (const char *t = text; t; t = strchr(t, '\n') ? strchr(t, '\n') + 1 : NULL) {
            unsigned pc;
            int r, len = 0;
            if (sscanf(t, " // pc %x:", &pc) == 1) at = (int)(pc / 8) - (int)(pc / 32) - 1;
            else if (at >= 0 && at < nprog && sscanf(t, " r%d = 0u;%n", &r, &len) == 1 && len && (prog[at] >> 48 & 0xFFF8) == 0x5c68 && r == (int)(prog[at] & 255))
                zero[at] = any = true, taken++;
        }
        for (int k = 0; k < 24 && any; k++) {
            uint32_t r[256] = {0};
            for (int q = 0; q < 255; q++) r[q] = rnd(8) ? rnd32() : 0x7F800000u;
            if (k % 3 == 0) r[D] = 0;
            int stack[8], depth = 0;  // (SSY and PBK: ways() leaves none behind and takes back its own)
            for (int q = 0, steps = 0; q < nprog && steps < 1000; steps++) {
                const int here = q++;
                if (cond[here] && rnd(2)) continue;
                switch (kind[here]) {
                case BRA: q = to[here]; continue;
                case SSY: case PBK: if (depth < 8) stack[depth++] = to[here]; continue;
                case SYNC: case BRK: q = depth ? stack[--depth] : nprog; continue;
                case LDC: r[48] = rnd32(); continue;
                case BRX: do q = table[to[here]][rnd(ENTRIES)]; while (q < 0); continue;
                case WORD: break;
                }
                if (!step(prog[here], r)) { unknown++; if (zero[here]) bad++; break; }  // (a changed word, not known here)
                if (!zero[here]) continue;
                ran++;
                if (r[prog[here] & 255] && !bad++) printf("program %d, instruction %d: not 0\n", i, here);
            }
        }
        if (!fault && n == 255 && loops < 2) {
            const bool both = zero[mul[0]] && zero[mul[1]];
            if (both) found++; else missed++;
            for (int k = 0; k < 8; k++) with[k] += both && has[k];
        }
        looped += loops == 3;
        maxwell_free(s);
    }
    printf("programs: %d, %d with a loop; 0 / d without a fault: %d found (%d with SYNC, %d with BRK, %d with a jump table), %d not; "
           "products written as 0: %d, run %d times, not 0: %d (%d runs ended at an unknown word)\n",
           programs, looped, found, with[SYNC], with[BRK], with[BRX], missed, taken, ran, bad, unknown);
    return missed || bad || !looped || !with[SYNC] || !with[BRK] || !with[BRX];
}
