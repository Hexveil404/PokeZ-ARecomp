// Pokémon Z-A 2.0.2: a party Pokémon made from another Pokémon's record (#506).
// Beside the party the save keeps a record for each of its slots (block 0x5e8e1711): where that Pokémon stood, its species,
// form, gender and more. Loading a save, the game makes the party's Pokémon by these records, and it writes them again from
// what it made. A save editor that changes the party alone leaves the old ones behind, and the game never notices: a Yveltal
// made as the Xerneas that was there can't fly after the player, a Xerneas made as a Gengar hangs in the air, until they are
// put into a box and taken out again. Where the two name different species the record is left out here: the game then makes
// that Pokémon from its own data, as one just put into the party, and the next save is right.
// Species only: a record may hold a form for the moment (a Mega Evolution's), so another form isn't taken for a fault. Other
// game versions: not tried, so left alone. LARECOMP_PARTY_RECORDS=0: off.
#include "../hle.h"
#include <stdlib.h>
#include <string.h>

#define AT(T, p) (*(T *)(uintptr_t)(p))
enum { MAKE = 0x83671c,        // makes a slot's Pokémon (x1: where the party's one is, x2: the record, first byte: is there one)
       COPY = 0x836a0c,        // in it: the record's identity over the Pokémon's own
       RECORD_SPECIES = 0x3e,
       V_SPECIES = 0x1b0 };    // a party Pokémon's own species, as the function asks for it itself just before

static GuestFn g_make;  // (its body: codehooks_entry_body)
static bool g_tried;
RT_ON_RESET(party_record_reset) { g_make = NULL, g_tried = false; }

static void make(Cpu *c) {
    uint64_t record = c->x[2], pokemon = AT(uint8_t, record) ? AT(uint64_t, c->x[1]) : 0;
    if (pokemon) {
        Cpu keep = *c;
        c->x[0] = pokemon;
        guest_call(c, AT(uint64_t, AT(uint64_t, pokemon) + V_SPECIES));
        uint16_t is = (uint16_t)c->x[0], was = AT(uint16_t, record + RECORD_SPECIES);
        // (the call's registers only: the rest of a Cpu is the thread's, see runtime/hle/firststep.c)
        memcpy(c->x, keep.x, sizeof c->x), c->sp = keep.sp, c->nzcv = keep.nzcv, memcpy(c->v, keep.v, sizeof c->v);
        if (is && is != was) {
            LOG("[party] a slot's record is of species %u, its Pokémon of species %u: made from its own data\n", was, is);
            AT(uint8_t, record) = 0;
        }
    }
    g_make(c);
}

// Each frame (runtime/hle/widescreen.c, the present): hooked at the first one, before a save is loaded
void party_record_frame(void) {
    extern bool effects_supported(void);
    if (g_tried || !effects_supported()) return;
    g_tried = true;
    if (ENV("LARECOMP_PARTY_RECORDS") && !atoi(ENV("LARECOMP_PARTY_RECORDS"))) return;
    static const uint32_t entry[5] = {0xa9ba7bfd, 0xa9016ffc, 0x910003fd, 0xa90267fa, 0xa9035ff8},
                          copy[4] = {0xb843e2c8, 0xb81943a8, 0x9104c3e8, 0x39410ac9};
    uint64_t base = g_modules[0].base;
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    // (a code mod's own hook there, put in before this one, stays: it may make the Pokémon its own way)
    const uint8_t *f = (const uint8_t *)(void *)dispatch_lookup(base + MAKE);
    bool ok = !memcmp((const void *)(uintptr_t)(base + MAKE), entry, sizeof entry) &&
              !memcmp((const void *)(uintptr_t)(base + COPY), copy, sizeof copy) && f && *f != 0xE9 &&
              codehooks_entry_body(base + MAKE, make, &g_make);
    LOG("[party] records %schecked against the party%s\n", ok ? "" : "not ", f && *f == 0xE9 && !ok ? ": a mod hooks it" : "");
}
