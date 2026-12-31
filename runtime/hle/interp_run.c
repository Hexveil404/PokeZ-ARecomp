// Runs code that was never lifted: what a code mod wrote into the guest's memory (runtime/hle/codehooks_rt.c) - a
// function it changed inside, the thunks and trampolines it makes while running. One instruction at a time (interp.c)
// with the branches here; every call and every jump to a lifted function leaves for the lifted code, so only the
// changed code itself is slow. A guest `ret` is a return here as in the lifted code: a call comes back to its caller.
#include <stdatomic.h>

#include "../hle.h"
#include "../kernel.h"
#include "../rt.h"
#include "interp.h"
#include "interp_run.h"

static inline uint32_t word_at(uint64_t a) { return __atomic_load_n((const uint32_t *)(uintptr_t)a, __ATOMIC_RELAXED); }
static inline uint64_t reg(const Cpu *c, unsigned r) { return r == 31 ? 0 : c->x[r]; }
static inline uint64_t offset(uint32_t w, int at, int bits) {  // (a signed field, in instructions)
    return (uint64_t)((int64_t)((uint64_t)w << (64 - at - bits)) >> (64 - bits)) * 4;
}

enum { NOT_A_BRANCH, NEXT, JUMP, JUMP_REG, CALL, CALL_REG, RETURN };  // (NEXT: a branch not taken)

// Where the branch w at pc goes (*to); c NULL: only what kind it is.
static int branch(const Cpu *c, uint32_t w, uint64_t pc, uint64_t *to) {
    if ((w & 0x7C000000) == 0x14000000) {  // b, bl
        *to = pc + offset(w, 0, 26);
        return w >> 31 ? CALL : JUMP;
    }
    if ((w & 0xFF000010) == 0x54000000) {  // b.cond
        *to = pc + offset(w, 5, 19);
        if (!c) return JUMP;
        bool yes;
        switch ((w & 15) >> 1) {
        case 0: yes = COND_EQ(c); break;
        case 1: yes = COND_CS(c); break;
        case 2: yes = COND_MI(c); break;
        case 3: yes = COND_VS(c); break;
        case 4: yes = COND_HI(c); break;
        case 5: yes = COND_GE(c); break;
        case 6: yes = COND_GT(c); break;
        default: return JUMP;  // al, nv
        }
        return yes != (bool)(w & 1) ? JUMP : NEXT;
    }
    if ((w & 0x7E000000) == 0x34000000) {  // cbz, cbnz
        *to = pc + offset(w, 5, 19);
        if (!c) return JUMP;
        uint64_t v = reg(c, w & 31);
        if (!(w >> 31)) v = (uint32_t)v;
        return (v != 0) == (w >> 24 & 1) ? JUMP : NEXT;
    }
    if ((w & 0x7E000000) == 0x36000000) {  // tbz, tbnz
        *to = pc + offset(w, 5, 14);
        if (!c) return JUMP;
        return (reg(c, w & 31) >> ((w >> 31) << 5 | (w >> 19 & 31)) & 1) == (w >> 24 & 1) ? JUMP : NEXT;
    }
    unsigned rn = w >> 5 & 31;
    switch (w & 0xFFFFFC1F) {
    case 0xD61F0000: *to = c ? reg(c, rn) : 0; return JUMP_REG;
    case 0xD63F0000: *to = c ? reg(c, rn) : 0; return CALL_REG;
    case 0xD65F0000: return RETURN;
    }
    return NOT_A_BRANCH;
}

#define IS_SVC(w) (((w) & 0xFFE0001F) == 0xD4000001)
#define IS_BRK(w) (((w) & 0xFFE0001F) == 0xD4200000)
#define IMM16(w) ((w) >> 5 & 0xFFFF)

bool interp_known(uint32_t w) {
    uint64_t to;
    return branch(NULL, w, 0, &to) != NOT_A_BRANCH || IS_SVC(w) || IS_BRK(w) || interp_op(NULL, w, 0);
}

// The lifted function at a (a direct call or jump in the game's own code: no override asked, as in the lifted code)
GuestFn codehooks_stub(uint64_t pc, uint64_t to);  // (codehooks_rt.c)
static _Atomic unsigned g_boot;
RT_ON_RESET(interp_reset) { atomic_fetch_add(&g_boot, 1); }
static GuestFn lifted_at(uint64_t a) {
    static __thread struct { unsigned boot; struct { uint64_t at; GuestFn fn; } e[256]; } seen;
    unsigned boot = atomic_load_explicit(&g_boot, memory_order_relaxed);
    if (seen.boot != boot) memset(&seen, 0, sizeof seen), seen.boot = boot;
    unsigned h = (unsigned)(a >> 2 ^ a >> 10) & 255;
    if (seen.e[h].at != a) {
        for (int i = 2; i < g_nmodules; i++)  // (a mod's: through the dispatcher - its trampolines are overrides)
            if (a >= g_modules[i].base && a < g_modules[i].base + g_modules[i].size) return NULL;
        GuestFn f = dispatch_lookup(a);
        if (!f) return NULL;
        seen.e[h].at = a, seen.e[h].fn = f;
    }
    return seen.e[h].fn;
}

// (entered through a thunk, as any lifted function is, with c->pc = the Interp: nothing reads the pc a function is
// entered with. Leaving it by a tail call keeps chains of jumps off the host's stack, as rt_dispatch does.)
void interp_run(Cpu *c) {
    const Interp *e = (const Interp *)(uintptr_t)c->pc;
    const uint64_t lo = e->lo, hi = e->hi;
    uint64_t pc = e->pc, to;
    c->pc = pc;
    for (;;) {
        uint32_t w = word_at(pc);
        int kind = branch(c, w, pc, &to);
        switch (kind) {
        case NOT_A_BRANCH:
            if (interp_op(c, w, pc)) break;
            if (IS_SVC(w)) rt_svc(c, IMM16(w), pc);
            else if (IS_BRK(w)) rt_brk(c, IMM16(w), pc);
            else rt_udf(c, pc);
            break;
        case NEXT: break;
        case CALL:
        case CALL_REG: {
            GuestFn f = kind == CALL ? lifted_at(to) : NULL;
            if (!f) f = codehooks_stub(pc, to);
            c->x[30] = pc + 4;
            if (f) f(c);
            else c->pc = to, rt_dispatch(c);
            break;
        }
        case RETURN: return;
        default:  // a jump
            if (to >= lo && to < hi) { pc = to; continue; }
            goto leave;
        }
        pc += 4;
        if (pc == hi) { to = pc, kind = JUMP; goto leave; }  // (on into the next function)
        continue;
    leave:;
        GuestFn f = kind == JUMP ? lifted_at(to) : NULL;
        if (f) __attribute__((musttail)) return f(c);
        c->pc = to;
        __attribute__((musttail)) return rt_dispatch(c);
    }
}
