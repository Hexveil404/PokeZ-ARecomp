// Pokémon Z-A 2.0.2: cutscenes at the resolution chosen in F1. A cutscene can ask for less (its command
// Title/Resolution/Set, Type 0 to 3: 1, 0.8, 0.65 and 0.65 of the width and the height), to fit the console's GPU: most of
// the opening is drawn at 0.65 and stretched, blocky at full resolution too, and an upscaler took the picture for one in a part
// of its image and showed only its corner. One function (0xcf2120) takes what a cutscene asks for; asked for less, it gets what
// the game passes for all of it. Normal play isn't touched: only cutscenes have the command.
// LARECOMP_CUTSCENE_SCALE=0: as the game asks. (The game's own dynamic resolution left F1 with #514: Dynamic resolution
// takes its place, so a cutscene's smaller size is always taken back.)
#include "../hle.h"
#include "../settings.h"
#include <string.h>

static GuestFn g_set;  // (its body: codehooks_entry_body)
static bool g_tried;
RT_ON_RESET(cutscene_scale_reset) { g_set = NULL, g_tried = false; }

static void set(Cpu *c) {  // x0: the scene's resolution, s0 and s1: the shares, w1: 0 where the game only sharpens it
    static const float one = 1;
    float w, h;
    memcpy(&w, &c->v[0], sizeof w), memcpy(&h, &c->v[1], sizeof h);
    if (w < 1 || h < 1) {
        c->v[0] = c->v[1] = 0, c->x[1] = 1;  // (as for Type 0)
        memcpy(&c->v[0], &one, sizeof one), memcpy(&c->v[1], &one, sizeof one);
    }
    g_set(c);
}
// Each frame (runtime/hle/widescreen.c, the present): hooked at the first one, until the next boot
void cutscene_scale_frame(void) {
    extern bool effects_supported(void), codehooks_entry_ok(uint64_t addr), codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    static const uint32_t code[5] = {0x528000c8, 0xbd003400, 0xbd003801, 0x3900f001, 0xb9001008};
    if (g_tried || !effects_supported()) return;
    g_tried = true;
    const char *e = ENV("LARECOMP_CUTSCENE_SCALE");
    if (e && !atoi(e)) return;
    const uint64_t at = g_modules[0].base + 0xcf2120;
    const bool ok = !memcmp((const void *)(uintptr_t)at, code, sizeof code) && codehooks_entry_ok(at) && codehooks_entry_body(at, set, &g_set);
    LOG("[cutscene] full resolution: %s\n", ok ? "hooked" : "not hooked");
}
