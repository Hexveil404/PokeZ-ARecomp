// Pokémon Z-A 2.0.2, F1 > Full-detail models, at once: the full mesh of a model at any distance, as with the files made
// for this (tools/za/lod_mod.py, which other game versions still use).
// People, Pokémon and most objects: one function (0x18f21d0) picks a model's level by its distance, or takes the one a
// cutscene asks for; a level that isn't there is loaded, and the last one stays in view until it is. Every level above 0
// (simpler) becomes 0; none at all (-1) stays.
// The world's models with their levels in the scenes' tables (0x108c9d0): the GPU picks, by the two distances the
// simpler meshes start at and the levels of the model's nearest and farthest part, which the game sets all the time. Out
// of reach (the game itself writes infinite for a model without simpler ones) and level 0 for both.
#include "../hle.h"
#include "../game_addresses.h"
#include "../settings.h"
#include <string.h>

static GuestFn g_level, g_distance, g_nearest, g_farthest;  // (their bodies: codehooks_entry_body)
static bool g_tried;
RT_ON_RESET(detail_reset) { g_level = g_distance = g_nearest = g_farthest = NULL, g_tried = false; }

static void level(Cpu *c) {  // -> x0: valid, and above it the level
    g_level(c);
    if (g_settings.full_detail && (c->x[0] & 0xff) && (int32_t)(c->x[0] >> 32) > 0) c->x[0] &= 0xffffffff;
}
static void distance(Cpu *c) {
    static const float out_of_reach = 1e9f;  // (not infinite: the game compares it with the last one by their difference)
    if (g_settings.full_detail) { c->v[0] = 0; memcpy(&c->v[0], &out_of_reach, sizeof out_of_reach); }
    g_distance(c);
}
static void nearest(Cpu *c) {
    if (g_settings.full_detail) c->x[1] = 0;
    g_nearest(c);
}
static void farthest(Cpu *c) {
    if (g_settings.full_detail) c->x[1] = 0;
    g_farthest(c);
}
static const struct { uint32_t at, code[5]; } g_fn[4] = {
    {0x18f21d0, {0xd10103ff, 0xa9017bfd, 0xa90257f6, 0xa9034ff4, 0x910043fd}},
    {0x1820c50, {0xfc1c0fe8, 0xa9017bfd, 0xa90257f6, 0xa9034ff4, 0x910043fd}},
    {0x18206a0, {0xa9bc7bfd, 0xf9000bf7, 0xa90257f6, 0xa9034ff4, 0x910003fd}},
    {0x1820880, {0xa9bc7bfd, 0xf9000bf7, 0xa90257f6, 0xa9034ff4, 0x910003fd}}};
// This game is known, its code as expected: the files made for the option stay out (runtime/services/fs.c)
bool detail_live(void) {
    extern bool effects_supported(void);
    if (g_farthest) return true;
    if (!effects_supported() || ENV("LARECOMP_DETAIL_FILES")) return false;
    extern bool codehooks_entry_ok(uint64_t addr);
    for (int i = 0; i < 4; i++)
        if (memcmp((const void *)(uintptr_t)(g_modules[0].base + g_fn[i].at), g_fn[i].code, sizeof g_fn[i].code) || !codehooks_entry_ok(g_modules[0].base + g_fn[i].at)) return false;
    return true;
}
// Each frame (runtime/hle/widescreen.c, the present): hooked the first time it is needed, until the next boot
void detail_frame(void) {
    if (g_tried || !g_settings.full_detail || !detail_live()) return;
    g_tried = true;
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    GuestFn to[4] = {level, distance, nearest, farthest}, *body[4] = {&g_level, &g_distance, &g_nearest, &g_farthest};
    bool ok = true;
    for (int i = 0; i < 4; i++) ok = ok && codehooks_entry_body(g_modules[0].base + g_fn[i].at, to[i], body[i]);
    LOG("[detail] full-detail models: %s\n", ok ? "at once" : "not hooked");
}
