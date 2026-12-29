// Pokémon Z-A: a start that never leaves its first loading screen.
//
// The distances the world's pieces are loaded at by default are a small object that a component of the first scene makes.
// The game puts the object in place first (0x10d3500 on 2.0.2, its four distances still what was left on the stack) and
// only then fills them in, one call each. Once a frame another thread copies the object in place to where every scene
// looks it up, but only when it is another object than the last time (0x10d1210). A copy between the two keeps what was
// on the stack for good: loading reads as off, most of the world is never asked for, and the picture goes on behind the
// loading screen. The gap is short, but Windows can take the thread off its processor right in it: seen in 1 of about 200
// starts with other games running.
//
// So when the last distance is in (0x10cc334, only ever called for this) and the object was copied before that, it is
// copied once more: the note of the last one copied gets the address of a finished copy of it, which is not the object
// in place, so the game's own next frame copies that again. (Not 0: the game reads other settings through that note.)
// Nothing is held while the game's code runs, and in a start that goes well nothing is changed. Not on ARM, where the
// hook finds no room in the game's code (codehooks_rt.c patch_entry).
// LARECOMP_LOAD_DEFAULT_AGAIN=0: not hooked.
#include "../game_addresses.h"
#include "../hle.h"
#include "../platform.h"
#include "../rt.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { LOCK_OWNER = 0xa102, LOCK_FREE = 0x5f,  // in the manager: the lock the copy is made under, by thread tag
       COPIED = 0xa260,                        // the object copied last
       OBJECT = 0xb0 };                        // an object's size
enum { NOTES = 0x20, COPY = 0x61c };           // in the copying function: where it finds COPIED, and the copy

typedef struct { uint8_t id[8]; uint32_t last, copying, manager; uint32_t code[12]; } Build;
static const Build builds[] = {  // (2.0.0: not looked at yet)
    {{0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A}, 0x10cc334, 0x10d1210, 0x3ec26e8,  // 2.0.2
     {0xf9400008, 0xb40002e8, 0xfc1e0fe8, 0xa9017bfd, 0x910043fd, 0xd0016fa8, 0x5294c009, 0x1e204008, 0xf9437508, 0xb8696909, 0xd50339bf, 0xf9400001}},
    {{0x72, 0x22, 0xE1, 0x3E, 0xCF, 0x6A, 0xDB, 0x32}, 0xf87814, 0xf8c6f0, 0x3cc4ab8,  // 1.0.0: the same code
     {0xf9400008, 0xb40002e8, 0xfc1e0fe8, 0xa9017bfd, 0x910043fd, 0xb00169e8, 0x5294c009, 0x1e204008, 0xf9455d08, 0xb8696909, 0xd50339bf, 0xf9400001}},
};
static const uint32_t notes_code[4] = {0x52943408, 0xaa0103f5, 0xaa0003f3, 0x8b080019},
                      copy_code[9] = {0xf9006320, 0x52944208, 0x3dc00000, 0xf840d009, 0x8b080268, 0xf800d109, 0xf84062c0, 0x3da88660, 0xb4000040};
static const Build *g_build;
static GuestFn g_last;  // (the last distance's own code: codehooks_entry_body)
static _Alignas(16) uint8_t g_finished[OBJECT];

static void last_distance(Cpu *c) {
    uint64_t object = LD64(c->x[0]);
    g_last(c);
    uint64_t manager = LD64(g_modules[0].base + g_build->manager);
    if (!object || !manager) return;
    // A copy going on may have read the object before the distances were in, and not have noted it yet: it is over once
    // its lock was seen free. One that starts later finds them. (The component took the same lock just before, to put the
    // object in place; the time limit is for a game that is being ended.)
    _Atomic uint8_t *owner = (_Atomic uint8_t *)(uintptr_t)(manager + LOCK_OWNER);
    _Atomic uint64_t *copied = (_Atomic uint64_t *)(uintptr_t)(manager + COPIED);
    uint8_t self = c->tpidr >> 13 & 0x7f, by;
    atomic_thread_fence(memory_order_seq_cst);
    for (uint64_t t0 = plat_now_ns(); (by = atomic_load(owner)) != LOCK_FREE && by != self && plat_now_ns() - t0 < 2000000000ull;)
        plat_sleep_until_ns(plat_now_ns() + 50000);
    if (atomic_load(copied) != object) return;
    memcpy(g_finished, (const void *)(uintptr_t)object, OBJECT);
    if (atomic_compare_exchange_strong(copied, &object, (uint64_t)(uintptr_t)g_finished))
        LOG("[world] the default load distances were copied before they were set: copied again\n");
}

// Before the game's own start (main.c), at every boot
void load_default_hook(void) {
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    const char *e = getenv("LARECOMP_LOAD_DEFAULT_AGAIN");
    if (g_game_is_la || (e && !atoi(e))) return;
    g_build = NULL;
    for (size_t i = 0; i < sizeof builds / sizeof *builds; i++)
        if (!memcmp(g_main_build_id, builds[i].id, sizeof builds[i].id)) g_build = &builds[i];
    uint64_t base = g_modules[0].base;
    bool ok = g_build && !memcmp((const void *)(uintptr_t)(base + g_build->last), g_build->code, sizeof g_build->code) &&
              !memcmp((const void *)(uintptr_t)(base + g_build->copying + NOTES), notes_code, sizeof notes_code) &&
              !memcmp((const void *)(uintptr_t)(base + g_build->copying + COPY), copy_code, sizeof copy_code) &&
              codehooks_entry_body(base + g_build->last, last_distance, &g_last);
    if (!ok) LOG("[world] the default load distances: another game version, or no hook possible here; left alone\n");
}
