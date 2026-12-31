// Control flow test for the Maxwell shader translator (runtime/nvn/maxwell/translate.c): are a shader's branches, written
// as nested blocks (nest_emit), as straight-line code or as the state machine, still the program they came from?
//
// Random programs of the shapes a compiler writes (if, if / else by branches and by SSY / SYNC, loops with BRK, `continue`
// and a test at either end, early EXIT, a jump table) and of ones it rarely does (a branch out of several blocks at once, a
// jump table in a loop with targets past the loop). In between they read an input through a register that holds 1 / w, or
// did until something else was written to it (translate.c track_w). Each one is
// run here, instruction by instruction, for a few inputs. Its fragment GLSL's main() goes into a C++ file as a function,
// and that gets the same inputs. The registers have to agree. tools/test_translate_flow.sh does it for both settings of
// LARECOMP_SHADER_FLAT.
//
// usage: test_translate_flow <out.cpp> [programs] [seed]
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/maxwell/shader.h"
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; }  // (rt_grow, out of memory)
void rt_fatal_trace(void) { abort(); }

enum { MAX_OPS = 900, INPUTS = 12, STEPS = 3000, MAX_TABLES = 24, TABLE = 17 };  // (a table: 16 entries, then a word that is no address)
typedef enum { ADD, SHL1, MOVI, SETLT, BRA, SSY, SYNC, PBK, BRK, EXIT, LDC, BRX, POSW, RCP, IPA } Kind;
typedef struct { Kind k; int guard; bool neg; int d, a; uint32_t imm; int label; } Op;  // guard < 0: none; SETLT: p<d> = r<a> < imm
static Op ops[MAX_OPS];
static int nops, labels[MAX_OPS], nlabels;
static bool forward_only;  // (a program without loops)
static int tables[MAX_TABLES][16], ntables, tables_in_loops;  // labels; LDC and BRX: label = the table
static uint32_t rs;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13, rs ^= rs >> 17, rs ^= rs << 5; return (rs >> 8) % n; }

static Op *op(Kind k) {
    if (nops >= MAX_OPS - 1) return &ops[MAX_OPS - 1];
    ops[nops] = (Op){.k = k, .guard = -1};
    return &ops[nops++];
}
static int new_label(void) { return nlabels++; }
static void place(int l) { labels[l] = nops; }
static void jump(Kind k, int guard, bool neg, int label) { Op *o = op(k); o->guard = guard, o->neg = neg, o->label = label; }
static void one_over_w(void) { Op *o = op(POSW); o->d = 14; o = op(RCP); o->d = 14, o->a = 14; }  // (r14)
static void input_work(void) {
    const uint32_t what = rnd(8);
    if (what == 0) one_over_w();
    else if (what == 1) { Op *o = op(MOVI); o->d = 14, o->imm = 0x40400000u; }  // (3.0: not 1 / w)
    else if (what == 2) { Op *o = op(POSW); o->d = 14 + (int)rnd(2); }
    else {
        Op *o = op(IPA); o->d = 15, o->a = 14;
        o = op(ADD); o->d = (int)rnd(4), o->a = 15, o->imm = rnd(1000);
    }
}
static void work(void) {  // (r0..r3: what ran, and in which order)
    const int r = (int)rnd(4);
    Op *o = op(SHL1); o->d = r, o->a = r;
    o = op(ADD); o->d = r, o->a = rnd(3) ? r : (int)rnd(4), o->imm = 1 + rnd(1000);
    if (rnd(3) == 0) input_work();
}
static int cond(void) {  // -> a predicate from an input (r4..r7: 0..15)
    const int p = (int)rnd(3);
    Op *o = op(SETLT); o->d = p, o->a = 4 + (int)rnd(4), o->imm = 1 + rnd(15);
    return p;
}
typedef struct { int end[8], n; int brk; int next; } Around;  // the ends of the blocks around; the innermost loop's PBK, `continue`
static void block(int depth, Around ar) {
    for (int i = 0, n = 1 + (int)rnd(3); i < n && nops < 160; i++) {
        const uint32_t what = depth >= 4 ? rnd(3) : rnd(forward_only ? 11 : 14);
        Around in = ar;
        const int end = new_label();
        if (in.n < 8) in.end[in.n++] = end;
        switch (what) {
        case 0: case 1: work(); break;
        case 2: {  // away: out of blocks, on with the loop, out of it, the shader's end
            const int p = cond(), how = (int)rnd(6);
            if (how == 0) op(EXIT)->guard = p;
            else if (how == 1 && ar.brk) jump(BRK, p, rnd(2), 0);
            else if (how == 2 && ar.next >= 0) jump(BRA, p, rnd(2), ar.next);
            else if (ar.n) jump(BRA, p, rnd(2), ar.end[rnd((uint32_t)ar.n)]);
            break;
        }
        case 3: case 4: case 5: {  // if
            const int p = cond();
            jump(BRA, p, rnd(2), end);
            block(depth + 1, in);
            break;
        }
        case 6: case 7: {  // if / else by branches
            const int p = cond(), other = new_label();
            jump(BRA, p, rnd(2), other);
            block(depth + 1, in);
            jump(BRA, -1, false, end);
            place(other);
            block(depth + 1, in);
            break;
        }
        case 8: case 9: {  // if / else by SSY / SYNC (a branch out of it would leave its entry on the stack: none)
            const int p = cond(), other = new_label();
            jump(SSY, -1, false, end);
            jump(BRA, p, rnd(2), other);
            block(depth + 1, (Around){.next = -1});
            op(SYNC);
            place(other);
            block(depth + 1, (Around){.next = -1});
            op(SYNC);
            break;
        }
        case 10: {  // a jump table by an input: two to four cases, the end, out of blocks, on with the loop
            if (ntables == MAX_TABLES) break;
            const int t = ntables++, cases = 2 + (int)rnd(3), x = 13;
            int at[4];
            for (int k = 0; k < cases; k++) at[k] = new_label();
            for (int k = 0; k < 16; k++) {
                const uint32_t to = rnd(10);
                tables[t][k] = to == 0 ? end : to == 1 && ar.next >= 0 ? ar.next : to == 2 && ar.n ? ar.end[rnd((uint32_t)ar.n)] : at[rnd((uint32_t)cases)];
            }
            tables_in_loops += ar.next >= 0;
            Op *o = op(SHL1); o->d = x, o->a = 4 + (int)rnd(4);
            o = op(SHL1); o->d = x, o->a = x;
            o = op(LDC); o->d = x, o->a = x, o->label = t;
            o = op(BRX); o->a = x, o->label = t;
            for (int k = 0; k < cases; k++) {
                place(at[k]);
                block(depth + 1, in);
                if (rnd(4)) jump(BRA, -1, false, end);  // (else on into the next case)
            }
            break;
        }
        default: {  // a loop: counted (r8 + depth), left by its test, a BRK or a branch
            const int c = 8 + depth, head = new_label(), next = new_label(), p = 3 + depth % 3;
            const bool pbk = what == 11, top = what == 12;
            Op *o = op(MOVI); o->d = c, o->imm = 0;
            if (pbk) jump(PBK, -1, false, end);
            place(head);
            if (top) { o = op(SETLT); o->d = p, o->a = c, o->imm = 1 + rnd(3); jump(BRA, p, true, end); }
            // (a PBK's own entry goes with BRK alone: no branch past its end from inside)
            Around body = {.brk = pbk, .next = next};
            if (!pbk) body = in, body.next = next, body.brk = 0;
            block(depth + 1, body);
            place(next);
            o = op(ADD); o->d = c, o->a = c, o->imm = 1;
            if (top) jump(BRA, -1, false, head);
            else {
                o = op(SETLT); o->d = p, o->a = c, o->imm = 1 + rnd(3);
                jump(BRA, p, false, head);
                if (pbk) op(BRK);
            }
        }
        }
        place(end);
        work();
    }
}

// One loop with a jump table in it whose targets are its cases, the loop's next turn, just past the loop or further on
static void small_loop(void) {
    const int t = ntables++, head = new_label(), next = new_label(), past = new_label(), after = new_label(), x = 13, c = 8;
    const int cases = 2 + (int)rnd(2);
    int at[3];
    tables_in_loops++;
    for (int k = 0; k < cases; k++) at[k] = new_label();
    for (int k = 0; k < 16; k++) { const uint32_t to = rnd(6); tables[t][k] = to == 0 ? past : to == 1 ? after : to == 2 ? next : at[rnd((uint32_t)cases)]; }
    Op *o = op(MOVI); o->d = c, o->imm = 0;
    place(head);
    work();
    o = op(SHL1); o->d = x, o->a = rnd(2) ? c : 4 + (int)rnd(4);  // (the count: another entry each turn)
    o = op(SHL1); o->d = x, o->a = x;
    o = op(LDC); o->d = x, o->a = x, o->label = t;
    o = op(BRX); o->a = x, o->label = t;
    for (int k = 0; k < cases; k++) {
        place(at[k]);
        work();
        if (rnd(2)) jump(BRA, -1, false, next);
    }
    place(next);
    o = op(ADD); o->d = c, o->a = c, o->imm = 1;
    o = op(SETLT); o->d = 3, o->a = c, o->imm = 2 + rnd(3);
    jump(BRA, 3, false, head);
    place(past);
    work();
    place(after);
    work();
}

// Loops whose 1 / w a look at the loop alone gets wrong: written by a block after it that goes back into its middle, set only
// on the way through its start and entered past it, and a SYNC back to a target pushed before another one
static void odd_loop(void) {
    const int head = new_label(), mid = new_label(), out = new_label(), end = new_label(), c = 8, p = 3, kind = (int)rnd(3);
    Op *o;
    if (rnd(2)) one_over_w();
    else { o = op(MOVI); o->d = 14, o->imm = 0x40400000u; }
    o = op(MOVI); o->d = c, o->imm = 0;
    if (kind == 1) { const int q = cond(); jump(BRA, q, rnd(2), mid); one_over_w(); }
    if (kind == 2) jump(SSY, -1, false, out);
    place(head);
    input_work(), work();
    if (kind == 0) { const int q = cond(); jump(BRA, q, rnd(2), out); }
    if (kind != 2) place(mid);
    input_work();
    o = op(ADD); o->d = c, o->a = c, o->imm = 1;
    o = op(SETLT); o->d = p, o->a = c, o->imm = 2 + rnd(2);
    if (kind == 2) {  // (the way back is a SYNC, to the later one of the two)
        jump(BRA, p, true, out);
        jump(SSY, -1, false, head);
        input_work();
        op(SYNC);
        place(out);
    } else {
        jump(BRA, p, false, head);
        jump(BRA, -1, false, end);
        place(out);
        input_work(), work();
        if (kind == 0) jump(BRA, -1, false, mid);
    }
    place(end);
    input_work(), work();
}

static size_t word_of(int i) { return (size_t)(i + i / 3 + 1); }  // (a scheduling word before every three)
static size_t encode(uint64_t *w, int32_t *constants) {
    int64_t table_pc[MAX_TABLES] = {0};
    memset(w, 0, 8 * (MAX_OPS * 2));
    for (int i = 0; i < nops; i++) {
        const Op *o = &ops[i];
        const uint64_t g = (uint64_t)(o->guard < 0 ? 7 : o->guard | (o->neg ? 8 : 0)) << 16, d = (uint64_t)o->d, a = (uint64_t)o->a << 8;
        uint64_t rel = 0;
        if (o->k == BRA || o->k == SSY || o->k == PBK)
            rel = (uint64_t)(((int64_t)word_of(labels[o->label]) - (int64_t)word_of(i) - 1) * 8 & 0xFFFFFF) << 20;
        uint64_t x = 0;
        switch (o->k) {
        case ADD: x = 0x1c00000000000000ull | g | d | a | (uint64_t)o->imm << 20; break;
        case SHL1: x = 0x3848000000000000ull | g | d | a | 1ull << 20; break;
        case MOVI: x = 0x0100000000000000ull | g | d | 0xFull << 12 | (uint64_t)o->imm << 20; break;
        case SETLT: x = 0x3660000000000000ull | g | 1ull << 49 | 7ull << 39 | d << 3 | 7 | a | (uint64_t)o->imm << 20; break;
        case BRA: x = 0xe24000000000000full | g | rel; break;
        case SSY: x = 0xe290000000000000ull | rel; break;
        case PBK: x = 0xe2a0000000000000ull | rel; break;
        case SYNC: x = 0xf0f800000000000full | g; break;
        case BRK: x = 0xe34000000000000full | g; break;
        case EXIT: x = 0xe30000000000000full | g; break;
        case LDC: x = 0xef94000000000000ull | g | d | a | 1ull << 36 | (uint64_t)(o->label * TABLE * 4) << 20; break;  // (c[1][r + table])
        case POSW: x = 0xe00000000000ff00ull | g | d | 0xFFull << 20 | 0x7Cull << 28; break;            // (IPA.PASS of the position's w)
        case IPA: x = 0xe04000000000ff00ull | g | d | (uint64_t)o->a << 20 | 0x80ull << 28; break;      // (input 0's x, times r<a>)
        case RCP: x = 0x5080000000000000ull | g | d | a | 4ull << 20; break;
        case BRX: x = 0xe25000000000000full | g | a; table_pc[o->label] = (int64_t)word_of(i) * 8; break;
        }
        w[word_of(i)] = x;
    }
    size_t n = word_of(nops - 1) + 1;
    while (n % 4) w[n++] = 0x50b0000000070f00ull;  // (NOP)
    for (int t = 0; t < ntables; t++) {  // (an entry: the target, from the instruction after the BRX)
        for (int k = 0; k < 16; k++) constants[t * TABLE + k] = (int32_t)((int64_t)word_of(labels[tables[t][k]]) * 8 - table_pc[t] - 8);
        constants[t * TABLE + 16] = INT32_MIN;
    }
    return n;
}

// (powers of two: v x w x (1 / w) is v to the bit)
#define POS_W 0.5f
#define INPUT 12.0f
static uint32_t bits_of(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float float_of(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// the program as it is: false, it ran too long
static bool run(uint32_t r[16]) {
    bool p[8] = {[7] = true};
    int ssy[64], pbk[64], ns = 0, np = 0;
    for (int pc = 0, steps = 0; pc < nops; steps++) {
        if (steps > STEPS || ns > 60 || np > 60) return false;
        const Op *o = &ops[pc++];
        if (o->guard >= 0 && p[o->guard] == o->neg) continue;
        switch (o->k) {
        case ADD: r[o->d] = r[o->a] + o->imm; break;
        case SHL1: r[o->d] = r[o->a] << 1; break;
        case MOVI: r[o->d] = o->imm; break;
        case SETLT: p[o->d] = r[o->a] < o->imm; break;
        case BRA: pc = labels[o->label]; break;
        case SSY: ssy[ns++] = labels[o->label]; break;
        case PBK: pbk[np++] = labels[o->label]; break;
        case SYNC: pc = ssy[--ns]; break;
        case BRK: pc = pbk[--np]; break;
        case EXIT: return true;
        case LDC: r[o->d] = (uint32_t)labels[tables[o->label][(r[o->a] >> 2) & 15]]; break;  // (r13 isn't compared)
        case BRX: pc = (int)r[o->a]; break;
        case POSW: r[o->d] = bits_of(POS_W); break;
        case RCP: r[o->d] = bits_of(1.0f / float_of(r[o->a])); break;
        case IPA: r[o->d] = bits_of(INPUT * POS_W * float_of(r[o->a])); break;
        }
    }
    return true;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <out.cpp> [programs] [seed]\n", argv[0]); return 2; }
    const int count = argc > 2 ? atoi(argv[2]) : 1500;
    const uint32_t seed = argc > 3 ? (uint32_t)atoi(argv[3]) : 1;
    FILE *f = fopen(argv[1], "w");
    if (!f) { perror(argv[1]); return 2; }
    fprintf(f, "#include <bit>\n#include <stdint.h>\n#include <stdio.h>\ntypedef uint32_t uint;\nstatic int fails;\n"
               "#define as_u(f) std::bit_cast<uint>(float(f))\n#define as_f(u) std::bit_cast<float>(uint(u))\n"
               "static const struct { float w; float operator[](int) const { return w; } } gl_FragCoord = {0.5f};\nstatic const float v0[4] = {12.0f};\n"
               "#define cbr(cb, off) uint(C1[(off) >> 2])\n"  // (the jump tables are the only constants)
               "static void check(int program, const uint *in, const uint *got, const uint *want) {\n"
               "  for (int i = 0; i < 4; i++) if (got[i] != want[i]) {\n"
               "    if (fails++ < 10) printf(\"program %%d (%%u %%u %%u %%u): r%%d = %%u, not %%u\\n\", program, in[0], in[1], in[2], in[3], i, got[i], want[i]);\n"
               "    return; }\n}\n");
    static uint64_t words[MAX_OPS * 2 + 16];
    int machine = 0, loops = 0, written = 0, bad = 0, inputs = 0, products = 0, with_table = 0, table_in_loop = 0, table_machine = 0, table_nested = 0;
    for (int n = 0; n < count; n++) {
        rs = (seed * 1000003u + (uint32_t)n) * 2654435761u | 1;
        for (int i = 0; i < 8; i++) rnd(2);
        nops = nlabels = ntables = tables_in_loops = 0;
        forward_only = n % 3 == 2;
        if (n % 4) one_over_w();
        for (int r = 0; r < 4; r++) { Op *o = op(ADD); o->d = r, o->a = 4 + r, o->imm = 1; }  // (every input and output is used)
        if (n % 3 == 0) small_loop();
        else if (n % 6 == 1) odd_loop();
        else block(0, (Around){.next = -1}), block(0, (Around){.next = -1});
        op(EXIT);
        uint32_t in[INPUTS][4], out[INPUTS][4];
        bool ok = nops < MAX_OPS - 1;
        for (int k = 0; k < INPUTS && ok; k++) {
            uint32_t r[16] = {0};
            for (int i = 0; i < 4; i++) in[k][i] = r[4 + i] = rnd(16);
            ok = run(r);
            memcpy(out[k], r, sizeof out[k]);
        }
        if (!ok) continue;
        static uint8_t buf[0x80 + sizeof words + 4 * MAX_TABLES * TABLE + 1024];
        memset(buf, 0, 0x80);
        buf[0x30 + 0x48] = 0xF;  // (colour 0: r0..r3)
        int32_t constants[MAX_TABLES * TABLE];
        const size_t nw = encode(words, constants);
        memcpy(buf + 0x80, words, nw * 8);
        memset(buf + 0x80 + nw * 8, 0xFF, 1024);
        memcpy(buf + 0x80 + nw * 8, constants, (size_t)ntables * TABLE * 4);
        ShaderKey key = {0};
        key.glsl = 1, key.vs_out_mask = 1;
        ShaderInfo *s = maxwell_translate(buf, 0x80 + nw * 8, STAGE_FRAGMENT, &key);
        char *b = s->msl ? strstr(s->msl, "void main() {\n") : NULL, *e = b ? strstr(b, "  c0[0] = ") : NULL;
        if (!e) { printf("program %d: %s\n", n, s->msl ? "unexpected layout" : s->error); bad++; maxwell_free(s); continue; }
        *e = 0;
        const bool sm = strstr(b, "switch (pc)") != NULL;
        for (const char *p = b; (p = strstr(p, "= as_u(v0[0]")); p++) inputs++, products += !strncmp(p, "= as_u(v0[0] * gl_FragCoord.w", 29);
        machine += sm, loops += strstr(b, "for (; g_ <") != NULL, written++;
        with_table += ntables > 0, table_in_loop += tables_in_loops > 0, table_machine += sm && ntables > 0 && !tables_in_loops;
        table_nested += !sm && tables_in_loops > 0;
        fprintf(f, "static const int c%d[] = {", n);
        for (int i = 0; i < ntables * TABLE; i++) fprintf(f, "%lld,", (long long)constants[i]);
        fprintf(f, "0};\n#undef C1\n#define C1 c%d\nstatic void p%d(const uint *in, uint *out) {\n", n, n);
        for (char *l = strchr(b, '\n') + 1, *nl; *l; l = nl) {
            int r = -1, used = 0;
            nl = strchr(l, '\n'), nl = nl ? nl + 1 : l + strlen(l);
            if (sscanf(l, "  uint r%d = 0u;%n", &r, &used) == 1 && used && r >= 4 && r < 8) fprintf(f, "  uint r%d = in[%d];\n", r, r - 4);
            else fwrite(l, 1, (size_t)(nl - l), f);
        }
        fprintf(f, "  out[0] = r0, out[1] = r1, out[2] = r2, out[3] = r3;\n}\nstatic void t%d() {\n  static const uint v[%d][8] = {", n, INPUTS);
        for (int k = 0; k < INPUTS; k++)
            fprintf(f, "{%uu,%uu,%uu,%uu,%uu,%uu,%uu,%uu},", in[k][0], in[k][1], in[k][2], in[k][3], out[k][0], out[k][1], out[k][2], out[k][3]);
        fprintf(f, "};\n  for (auto &x : v) { uint got[4]; p%d(x, got); check(%d, x, got, x + 4); }\n}\nstatic const int d%d = (t%d(), 0);\n", n, n, n, n);
        maxwell_free(s);
    }
    fprintf(f, "int main() { printf(\"%d programs run, %%d wrong\\n\", fails); return fails != 0; }\n", written);
    fclose(f);
    printf("%d programs, %d as the state machine, %d with loops as loops, %d not translated\n", written, machine, loops, bad);
    printf("jump tables: in %d programs, in %d of them inside a loop (%d not as the state machine); %d of the others as the state machine\n",
           with_table, table_in_loop, table_nested, table_machine);
    printf("inputs times a register: %d, %d of them read as they are (the register holds 1 / w)\n", inputs, inputs - products);
    return bad != 0;
}
