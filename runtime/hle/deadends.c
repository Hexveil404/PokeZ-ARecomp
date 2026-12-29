// Pokémon Z-A 2.0.2: ways out of animations a character could stay in for good.
// A character's animations are states with ways out of them. A way out "at the end" is asked once, in the one tick in
// which the animation's clock gets there, together with its condition; a clock that stands at the end never gets there
// again. A state whose only way out is such a one, with a condition that can be false in that tick, keeps its character.
// The player's stop at the start of a story scene (0_ev_move_end_1) is one: at its end, 0.1 s after it began, it goes on
// to standing if the player isn't to walk. Many scenes make the player walk a few updates after the stop: at 60 fps it is
// over by then, at 120 and 165 it wasn't, and the player stood still for the scene and never walked again (the hotel room,
// Ev_m01_0210). A push of the stick in that tick did the same at any frame rate. Its sister (0_ev_move_end) has a way out
// to walking as well.
// The condition of such a way out is made one that always holds, when the game has built the animations of a character
// (0x1de9f00: once for each). Standing then starts to walk by its own rules.
// Log: LARECOMP_LOG_DEADENDS=1. The game's own: LARECOMP_DEADENDS=0.
#include "../hle.h"
#include <stdlib.h>
#include <string.h>

enum { GRAPH_BUILD = 0x1de9f00, GRAPH = 0x180 };  // (x0: who it is for, there its place)
// What it builds: the states and their number of bytes; a state: its definition, its ways out; a way out: its definition,
// its condition; a condition: its kind (0: one comparison), the comparison: its type, how, with what
enum { G_STATES = 0, G_STATES_END = 8, STATE_SIZE = 0x98, S_DEF = 8, S_OUT = 0x30, S_OUTS = 0x38, S_OUT_STEP = 0x40 };
enum { O_DEF = 8, O_CONDITION = 0x20, C_KIND = 8, C_ONE = 0x10, ONE_TYPE = 8, ONE_HOW = 0xc, ONE_WITH = 0x18 };
enum { STATE_NAME = 0x18, OUT_TO = 0x10, OUT_AT_END = 0x30, FLOAT = 2, AT_LEAST = 3, EQUAL = 4 };
#define CODE 0xd10283ff, 0xa9047bfd, 0xa9056ffc, 0xa90667fa, 0xa9075ff8, 0xa90857f6  // (its first words)
#define AT(type, a) (*(type *)(uintptr_t)(a))

// The state, where its way out leads: FNV-1a, 64 bits, of their names
static const struct { uint64_t state, to; } g_ends[] = {
    {0x69248f467bb7dc96ull /* Top/pc_default/0_ground/0_ev_move_end_1 */, 0xea4864acb68ad45eull /* .../0_wait */},
};
enum { ENDS = sizeof g_ends / sizeof *g_ends };

static GuestFn g_build;
static bool g_tried;
RT_ON_RESET(deadends_reset) { g_tried = false; }

static void open_end(uint64_t state, uint64_t to) {
    uint64_t out = AT(uint64_t, state + S_OUT), step = AT(uint64_t, state + S_OUT_STEP);
    for (uint64_t n = AT(uint64_t, state + S_OUTS); n--; out += step) {
        uint64_t def = AT(uint64_t, out + O_DEF), cond = AT(uint64_t, out + O_CONDITION);
        if (AT(uint64_t, def + OUT_TO) != to || !AT(uint8_t, def + OUT_AT_END) || !cond || AT(uint32_t, cond + C_KIND)) continue;
        uint64_t one = AT(uint64_t, cond + C_ONE);  // (this way out's own, nobody else's)
        if (!one || AT(uint8_t, one + ONE_TYPE) != FLOAT || AT(uint32_t, one + ONE_HOW) != EQUAL || AT(float, one + ONE_WITH) != 0) continue;
        AT(uint32_t, one + ONE_HOW) = AT_LEAST;  // (how fast to walk: 0 or more)
        if (ENV("LARECOMP_LOG_DEADENDS")) LOG("[dead ends] %016llx: open\n", (unsigned long long)AT(uint64_t, AT(uint64_t, state + S_DEF) + STATE_NAME));
    }
}

static void graph_build(Cpu *c) {
    uint64_t owner = c->x[0];
    g_build(c);
    uint64_t graph = AT(uint64_t, owner + GRAPH);
    if (!graph) return;
    for (uint64_t s = AT(uint64_t, graph + G_STATES), end = AT(uint64_t, graph + G_STATES_END); s < end; s += STATE_SIZE) {
        uint64_t def = AT(uint64_t, s + S_DEF), name = def ? AT(uint64_t, def + STATE_NAME) : 0;
        for (int i = 0; i < ENDS; i++) if (name == g_ends[i].state) open_end(s, g_ends[i].to);
    }
}

// Each frame (runtime/hle/widescreen.c, the present): hooked at the first, before there is a character
void deadends_frame(void) {
    extern bool effects_supported(void);  // (2.0.2)
    if (g_tried || !effects_supported()) return;
    g_tried = true;
    const char *e = getenv("LARECOMP_DEADENDS");
    if (e && !atoi(e)) return;
    static const uint32_t code[] = {CODE};
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    extern bool codehooks_entry_ok(uint64_t addr);
    uint64_t at = g_modules[0].base + GRAPH_BUILD;
    bool ok = !memcmp((const void *)(uintptr_t)at, code, sizeof code) && codehooks_entry_ok(at) && codehooks_entry_body(at, graph_build, &g_build);
    if (!ok || ENV("LARECOMP_LOG_DEADENDS")) LOG("[dead ends] %s\n", ok ? "on" : "the game's own (its code not recognised)");
}
