// The blocks of Lumiose under F1 > Loading distance (runtime/hle/distances.c blocks_update) on made-up groups, and the
// memory for models (pools_make): no game files, no window. Build + run: tools/test_distances.py.
#include <assert.h>
#include "../runtime/hle/distances.c"

// ---- what distances.c reads
Settings g_settings;
Module g_modules[6];
int g_popin_appear = 100, g_popin_load = 100, g_drawdist_pct = 100;
static void game_call(Cpu *c, uint64_t a);
void guest_call(Cpu *c, uint64_t a) { game_call(c, a); }
uint64_t kernel_phys_largest(uint64_t *a) { *a = 0x7676b00000; return 0xc9500000; }
#ifndef __APPLE__
static bool all_pools;  // (a renderer whose window holds the pools as they are)
bool gmem_holds_pools(void) { return all_pools; }
#endif
void rt_unwind_point(void) {}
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

// ---- the pool models lie in: the size its maker sees, and the game's settings as they were afterwards
static uint64_t pool_seen[3];
static void pools_body(Cpu *c) { memcpy(pool_seen, (void *)(uintptr_t)c->x[1], sizeof pool_seen); }
static void pool(uint64_t asked, uint64_t made, uint64_t uncached) {
    uint64_t sizes[3] = {asked, 490ull << 20, 36ull << 20};
    Cpu c = {0};
    c.x[1] = (uintptr_t)sizes, memset(pool_seen, 0, sizeof pool_seen);
    pools_make(&c);
    assert(pool_seen[0] == made && pool_seen[1] == 490ull << 20 && pool_seen[2] == uncached);
    assert(sizes[0] == asked && sizes[1] == 490ull << 20 && sizes[2] == 36ull << 20);
}

// ---- a full pool: the game's side of pool_take. A pool: what is left in it, its own memory's place
typedef struct { uint64_t vt, left, refs; uint8_t pad[0x250]; } Pool;
enum { FULL_TAKE = 1, MEM_GET = 2, MEM_FREE = 3, DESTROY = 4, SMALL_AT = 0x7449000000, BIG_AT = 0x76f0000000 };
static uint64_t pool_vt[8] = {[V_TAKE / 8] = FULL_TAKE, [V_DESTROY / 8] = DESTROY}, mem_vt[8] = {[V_GET / 8] = MEM_GET, [V_FREE / 8] = MEM_FREE};
static struct { uint64_t vt; } memory = {(uintptr_t)mem_vt};
static Pool full, uncached, textures, small, more[24];
static uint64_t pools_[3] = {(uintptr_t)&full, (uintptr_t)&uncached, (uintptr_t)&textures}, graphics_[3] = {0, (uintptr_t)&memory, (uintptr_t)pools_}, graphics_p = (uintptr_t)graphics_, graphics_at = (uintptr_t)&graphics_p;
static uint64_t mem_max = 1ull << 30, mem_at = BIG_AT, small_at = SMALL_AT, asked_last, held, made_flags;
static int made, given, destroyed, astray;  // (astray: the next pools whose memory comes from elsewhere)
static void take_from(Pool *p, uint64_t size, Taken *t) {
    if (p->left < size) { *t = (Taken){0, 0, -1, 0}; return; }
    p->left -= size, p->refs++;
    *t = (Taken){1, (uintptr_t)p, (int64_t)p->left, size};
}
static void game_call(Cpu *c, uint64_t a) {
    if (a == FULL_TAKE) take_from(&AT(Pool, c->x[0]), c->x[1], &AT(Taken, c->x[8]));
    else if (a == MEM_GET) { asked_last = c->x[1]; if (c->x[1] <= mem_max) c->x[0] = mem_at, held++; else c->x[0] = 0; }
    else if (a == MEM_FREE) { assert(c->x[1] == mem_at && c->x[2] == asked_last); held--; }
    else if (a == g_modules[0].base + POOL_MAKE) {
        Pool *p = &more[made++];
        assert(AT(uint64_t, c->x[1]) == (uintptr_t)&memory);
        *p = (Pool){(uintptr_t)pool_vt, AT(uint64_t, c->x[2]), 1, {0}};
        AT(uint64_t, (uintptr_t)p + P_STORAGE) = astray > 0 ? astray--, SMALL_AT : mem_at, made_flags = AT(uint64_t, c->x[3] + 8);
        AT(uint64_t, c->x[8]) = (uintptr_t)p;
    } else if (a == g_modules[0].base + POOL_GIVE) { assert(AT(Taken, c->x[0]).pool == (uintptr_t)&small); given++; }
    else if (a == DESTROY) { assert(AT(uint64_t, c->x[0] + P_STORAGE) == SMALL_AT); destroyed++; }
    else assert(0);
}
static void take_body(Cpu *c) {  // (the game's: the pool, else a small one of the buffer's own)
    Taken *t = &AT(Taken, c->x[8]);
    take_from(&AT(Pool, AT(uint64_t, c->x[0] + 8 * (uint32_t)c->x[1])), c->x[2], t);
    if (t->at < 0) *t = (Taken){0, (uintptr_t)&small, 0, c->x[2]}, AT(uint64_t, (uintptr_t)&small + P_OWN_STORAGE) = small_at;
}
static uint64_t take(uint32_t kind, uint64_t size) {  // the pool it came from
    Taken t = {0};
    Cpu c = {0};
    c.x[8] = (uintptr_t)&t, c.x[0] = (uintptr_t)pools_, c.x[1] = kind, c.x[2] = size, c.x[3] = 256;
    pool_take(&c);
    assert(t.size == size && t.at >= 0);
    return t.pool;
}
static void full_pools(void) {
    g_modules[0].base = (uintptr_t)&graphics_at - GRAPHICS, g_take = take_body;
    uint64_t flags[3] = {0x22, 0x12, 0xa1};
    for (int i = 0; i < 3; i++) *(Pool *)(uintptr_t)pools_[i] = (Pool){(uintptr_t)pool_vt, 1 << 20, 1, {0}}, AT(uint64_t, pools_[i] + P_DEVICE + 8) = flags[i];
    assert(take(0, 1 << 20) == (uintptr_t)&full && !made && !given);  // (room: the game's own answer)
    assert(take(0, 4096) == (uintptr_t)&more[0] && made == 1 && given == 1 && made_flags == 0x22 && asked_last == 64 << 20 && !held);
    assert(take(0, 40 << 20) == (uintptr_t)&more[0] && given == 2);
    assert(take(0, 40 << 20) == (uintptr_t)&small && given == 2 && made == 1);  // (over half of one more: left to the game)
    assert(take(0, 30 << 20) == (uintptr_t)&more[1] && take(0, 4096) == (uintptr_t)&more[0] && made == 2);
    assert(take(1, 1 << 20) == (uintptr_t)&uncached && take(1, 1024) == (uintptr_t)&more[2] && made_flags == 0x12);
    assert(take(2, 1 << 20) == (uintptr_t)&textures && take(2, 4096) == (uintptr_t)&small && made == 3);
    small_at = BIG_AT, more[2].left = 0, given = 0;
    assert(take(1, 4096) == (uintptr_t)&small && !given && made == 3);  // (a small pool shaders reach: stays)
    small_at = SMALL_AT, mem_max = 16 << 20;
    assert(take(1, 4096) == (uintptr_t)&more[3] && asked_last == 16 << 20);  // (what there is room for)
    more[3].left = 0, mem_max = 0;
    assert(take(1, 4096) == (uintptr_t)&small && made == 4);  // (no room: the game's small pool, and not asked for again at once)
    mem_max = 1 << 30;
    assert(take(1, 4096) == (uintptr_t)&small && made == 4);
    atomic_fetch_add(&g_now, 2000);
    assert(take(1, 4096) == (uintptr_t)&more[4] && made == 5);
    more[4].left = 0, mem_at = SMALL_AT;
    assert(take(1, 4096) == (uintptr_t)&small && made == 5 && !held);  // (memory shaders don't reach)
    mem_at = BIG_AT, astray = 3, atomic_fetch_add(&g_now, 2000);
    assert(take(1, 4096) == (uintptr_t)&small && made == 8 && destroyed == 3);  // (the pool's own piece neither: given back)
    astray = 2, atomic_fetch_add(&g_now, 2000);
    assert(take(1, 4096) == (uintptr_t)&more[10] && made == 11 && destroyed == 5);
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

    g_pools = pools_body;
    pool(245 << 20, 512 << 20, 96 << 20), pool(300 << 20, 300 << 20, 36 << 20);  // (another size than this game's: left alone)
#ifndef __APPLE__
    all_pools = true, pool(245 << 20, 245 << 20, 36 << 20), all_pools = false;
#endif
    assert(model_memory() == 512 << 20);
    full_pools();
    puts("PASS: Loading distance - a block's sizes for the update only, everything else as it was; memory for models, a full pool");
    return 0;
}
