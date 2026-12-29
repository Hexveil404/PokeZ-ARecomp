// Ways out of animations a character could stay in for good (runtime/hle/deadends.c) against a small stand-in for the
// game's animation states. Built and run by tools/test_deadends.py; no game data.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../runtime/hle/deadends.c"

Module g_modules[6];
int g_nmodules = 1;
static bool supported = true, hookable = true;
bool effects_supported(void) { return supported; }
bool codehooks_entry_ok(uint64_t a) { (void)a; return hookable; }
static GuestFn hook;
static void game_build(Cpu *c) { (void)c; }
bool codehooks_entry_body(uint64_t a, GuestFn to, GuestFn *body) { (void)a; hook = to, *body = game_build; return true; }

static uint64_t fnv(const char *s) {
    uint64_t h = 0xcbf29ce484222645ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}
// A state with one way out at its end, asked in the one tick in which the clock gets there
typedef struct { uint8_t state[STATE_SIZE], def[0x40], out[2][0x58], out_def[2][0x48], cond[0x28], one[0x40], how_far[0x30]; } Made;
#define P(p) ((uint64_t)(uintptr_t)(p))
#define PUT(type, p, o, v) (*(type *)(void *)((uint8_t *)(p) + (o)) = (v))
static void make(Made *m, const char *name, const char *to, int at_end, int kind, int type, int how, float with) {
    memset(m, 0, sizeof *m);
    PUT(uint64_t, m->state, S_DEF, P(m->def)), PUT(uint64_t, m->state, S_OUT, P(m->out)), PUT(uint64_t, m->state, S_OUTS, 2), PUT(uint64_t, m->state, S_OUT_STEP, 0x58);
    PUT(uint64_t, m->def, STATE_NAME, fnv(name));
    for (int i = 0; i < 2; i++) PUT(uint64_t, m->out[i], O_DEF, P(m->out_def[i]));  // (the first: another, without a condition)
    PUT(uint64_t, m->out_def[1], OUT_TO, fnv(to)), PUT(uint8_t, m->out_def[1], OUT_AT_END, at_end);
    PUT(uint64_t, m->out[1], O_CONDITION, P(m->cond)), PUT(uint32_t, m->cond, C_KIND, kind), PUT(uint64_t, m->cond, C_ONE, P(m->one));
    PUT(uint8_t, m->one, ONE_TYPE, type), PUT(uint32_t, m->one, ONE_HOW, how), PUT(uint64_t, m->one, 0x10, P(m->how_far)), PUT(float, m->one, ONE_WITH, with);
}
static bool leaves(Made *m, float push) {  // (the game's comparison, 0x1df9388)
    PUT(float, m->how_far, 0x28, push);
    uint32_t how = *(uint32_t *)(void *)(m->one + ONE_HOW);
    float with = *(float *)(void *)(m->one + ONE_WITH);
    return how == EQUAL ? push == with : how == AT_LEAST ? push >= with : false;
}
static int failed;
static void check(const char *what, bool ok) { printf("%s: %s\n", what, ok ? "ok" : "FAILED"); failed += !ok; }

int main(void) {
#define G "Top/pc_default/0_ground/"
    static const uint32_t code[] = {CODE};
    static uint8_t text[64], graph[0x230], owner[0x200], states[3 * STATE_SIZE];
    memcpy(text, code, sizeof code);
    g_modules[0].base = P(text) - GRAPH_BUILD;
    static Cpu c;
    static Made m[3];
    supported = false, deadends_frame();
    check("another game version: left alone", !hook);
    supported = true, hookable = false, deadends_frame();
    check("code that can't be hooked: left alone", !hook);
    hookable = true, g_tried = false, deadends_frame();
    check("2.0.2: hooked", hook != NULL);
    c.x[0] = P(owner);
    hook(&c);
    check("a character without animations", true);
    PUT(uint64_t, owner, GRAPH, P(graph)), PUT(uint64_t, graph, G_STATES, P(states)), PUT(uint64_t, graph, G_STATES_END, P(states + sizeof states));
#define RUN() do { for (int i_ = 0; i_ < 3; i_++) memcpy(states + i_ * STATE_SIZE, m[i_].state, STATE_SIZE); hook(&c); } while (0)
    make(&m[0], G "0_move_end", G "0_wait", 1, 0, FLOAT, EQUAL, 0);
    make(&m[1], G "0_ev_move_end_1", G "0_wait", 1, 0, FLOAT, EQUAL, 0);
    make(&m[2], G "0_ev_move_end", G "0_wait", 1, 0, FLOAT, EQUAL, 0);
    check("before: the stick pushed at the end keeps the player", leaves(&m[1], 0) && !leaves(&m[1], 1));
    RUN();
    check("the stop after a scene ends with the stick pushed", leaves(&m[1], 1) && leaves(&m[1], .01f));
    check("and with the stick let go", leaves(&m[1], 0));
    check("the states beside it are the game's", !leaves(&m[0], 1) && !leaves(&m[2], 1));
    make(&m[0], G "0_ev_move_end_1", G "0_wait", 0, 0, FLOAT, EQUAL, 0);
    make(&m[1], G "0_ev_move_end_1", G "0_turn", 1, 0, FLOAT, EQUAL, 0);
    make(&m[2], G "0_ev_move_end_1", G "0_wait", 1, 1, FLOAT, EQUAL, 0);
    RUN();
    check("not at the end, elsewhere, two conditions: the game's", !leaves(&m[0], 1) && !leaves(&m[1], 1) && !leaves(&m[2], 1));
    make(&m[0], G "0_ev_move_end_1", G "0_wait", 1, 0, 1, EQUAL, 0);
    make(&m[1], G "0_ev_move_end_1", G "0_wait", 1, 0, FLOAT, 2, 0);
    make(&m[2], G "0_ev_move_end_1", G "0_wait", 1, 0, FLOAT, EQUAL, 1);
    RUN();
    check("another comparison (a mod's animations): left alone", *(uint32_t *)(void *)(m[0].one + ONE_HOW) == EQUAL && *(uint32_t *)(void *)(m[1].one + ONE_HOW) == 2 && *(uint32_t *)(void *)(m[2].one + ONE_HOW) == EQUAL);
    return failed != 0;
}
