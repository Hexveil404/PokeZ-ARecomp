// The blocks of Lumiose under F1 > City detail distance (runtime/hle/distances.c blocks_update) on made-up groups: no game
// files, no window. Build + run: tools/test_distances.py.
#include <assert.h>
#include "../runtime/hle/distances.c"

// ---- what distances.c reads
Settings g_settings;
Module g_modules[6];
int g_popin_appear = 100, g_popin_load = 100, g_drawdist_pct = 100;
void guest_call(Cpu *c, uint64_t a) { (void)c, (void)a; }
bool effects_supported(void) { return false; }
bool codehooks_entry_ok(uint64_t a) { (void)a; return false; }
bool codehooks_entry_body(uint64_t a, GuestFn to, GuestFn *body) { (void)a, (void)to, (void)body; return false; }

// ---- the game's side: a group with its areas, and what its update finds in them
static _Alignas(16) uint8_t group[0x300], areas[2 * AREA_SIZE];
static struct { int calls; float in[3], out[3], box[8]; } seen;
static void body(Cpu *c) {
    assert(c->x[0] == (uintptr_t)group);
    seen.calls++;
    memcpy(seen.in, areas + A_IN, 12), memcpy(seen.out, areas + A_OUT, 12), memcpy(seen.box, group + B_BOX, 32);
}
static void put(int n, uint32_t shape, float in, float out) {
    memset(group, 0, sizeof group), memset(areas, 0, sizeof areas), memset(&seen, 0, sizeof seen);
    AT(uint64_t, group + B_AREAS) = (uintptr_t)areas, AT(uint64_t, group + B_END) = (uintptr_t)areas + n * AREA_SIZE;
    for (int k = 0; k < n; k++) {
        float *half = (float *)(areas + k * AREA_SIZE + A_IN);
        AT(uint32_t, areas + k * AREA_SIZE + A_SHAPE) = shape;
        half[0] = half[1] = half[2] = in, half[4] = half[5] = half[6] = out;
    }
    float box[8] = {-900 - out, -out, -700 - out, 1, -900 + out, out, -700 + out, 1};
    memcpy(group + B_BOX, box, sizeof box);
}
// One update at `pct`: the sizes the game sees, and everything as it was afterwards
static void check(int pct, float in, float out) {
    uint8_t g[sizeof group], a[sizeof areas];
    memcpy(g, group, sizeof g), memcpy(a, areas, sizeof a);
    g_settings.load_dist = pct, seen.calls = 0;
    Cpu c = {0};
    c.x[0] = (uintptr_t)group;
    blocks_update(&c);
    assert(seen.calls == 1 && !memcmp(g, group, sizeof g) && !memcmp(a, areas, sizeof a));
    for (int i = 0; i < 3; i++) {
        static const float centre[3] = {-900, 0, -700};
        assert(seen.in[i] == in && seen.out[i] == out);
        assert(seen.box[i] == centre[i] - out && seen.box[4 + i] == centre[i] + out);
    }
    assert(seen.box[3] == 1 && seen.box[7] == 1);
}

int main(void) {
    g_blocks = body;
    put(1, SHAPE_BOX, 200, 205);  // a block
    check(100, 200, 205), check(150, 300, 307.5f), check(200, 400, 410), check(300, 600, 615), check(100, 200, 205);
    put(1, SHAPE_BOX, 150, 250);  // (the one of another size)
    check(200, 300, 500);
    put(1, SHAPE_BOX, 400, 450), check(300, 400, 450);  // the opening's own places
    put(1, SHAPE_BOX + 1, 200, 205), check(300, 200, 205);  // not a box
    put(2, SHAPE_BOX, 200, 205), check(300, 200, 205);  // not one area
    AT(uint64_t, group + B_AREAS) = AT(uint64_t, group + B_END) = 0;  // none
    check(300, 200, 205);

    assert(group_factor("world/t1_1_streaming_m_0.trscn", 1, 3) == 2);  // (3x is the blocks' only)
    assert(group_factor("world/t1_1_streaming_m_0.trscn", 1, 1.5f) == 1.5f);
    assert(group_factor("world/t1_1_pokemon_streaming_0.trscn", 1, 3) == 1);
    puts("PASS: City detail distance - a block's sizes for the update only, everything else as it was");
    return 0;
}
