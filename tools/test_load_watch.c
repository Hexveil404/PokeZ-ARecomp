// A loading screen that never ends (runtime/hle/loadwatch.c, runtime/services/trpfs_names.h) against a small stand-in for
// the game's loading screen and its lists of packs. Built and run by tools/test_load_watch.py; no game data.
#include <stdio.h>
#include <string.h>
#include "rt.h"
static char said[2000];
#undef LOG
#define LOG(...) snprintf(said + strlen(said), sizeof said - strlen(said), __VA_ARGS__)
#include "loadwatch.c"
#include "../services/trpfs_names.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
Module g_modules[6];
int g_nmodules = 1, g_game_is_la;
volatile int g_rt_unwind;
uint8_t g_main_build_id[8] = {0xb1, 0xf1, 0x2f, 0xd9, 0x19, 0xea, 0xe8, 0x6a};
static uint64_t now = 5, frames, reads;
static int hooked, listed;
static uint8_t screen[0x140];
static uint8_t change[0x100];  // (a scene change)
static uint32_t flags_5, flags_7;
static int closed, answer, opens;
static bool (*check)(uint64_t, char *, size_t);
static void (*report)(const char *);
static GuestFn to_run, updated;
uint64_t plat_now_ns(void) { return now; }
uint64_t renderer_present_count(void) { return frames; }
uint64_t fs_read_count(void) { return reads; }
void fs_log_last_reads(const char *prefix) { (void)prefix, listed++; }
void kernel_load_watch(bool (*c)(uint64_t, char *, size_t), void (*r)(const char *)) { check = c, report = r; }
static void own(Cpu *c) { (void)c; }
static void own_update(Cpu *c) {  // (the game's: what the case says)
    CHECK(c->x[0] == (uint64_t)(uintptr_t)change);
    if (opens) screen[0x130] = 1, screen[0x131] = 0, opens = 0;
    c->x[0] = (uint64_t)answer | 0x700000000ull;  // (only the low half is the answer)
}
void guest_call(Cpu *c, uint64_t addr) {
    CHECK(addr == g_modules[0].base + 0x9b45d4 && c->x[0] == (uint64_t)(uintptr_t)screen);
    closed++, screen[0x130] = 0, c->x[0] = 77;
}
bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body) {
    hooked++;
    if (addr == g_modules[0].base + 0xdff21c) return *body = own_update, updated = to, true;
    CHECK(addr == g_modules[0].base + 0xb62808);
    return *body = own, to_run = to, true;
}
// One update of the scene change: it puts the loading screen up in it, or its answer is that
static void update(int up, int says) {
    Cpu c = {0};
    c.x[0] = (uint64_t)(uintptr_t)change, opens = up, answer = says;
    updated(&c);
    CHECK(c.x[0] == ((uint64_t)says | 0x700000000ull));
}

// `s` seconds with the byte at `up`: how often it was said
static int watch(int s, int up, char *why) {
    int n = 0;
    screen[0x130] = (uint8_t)up;
    while (s--) now += 1000000000, frames += 60, reads += up == 1, n += check(60000000000ull, why, 128);
    return n;
}

// ---- the lists of packs: a table with two vectors, the second one's items `item` bytes
static uint32_t put(uint8_t *b, uint32_t at, uint64_t v, int n) { memcpy(b + at, &v, (size_t)n); return at + (uint32_t)n; }
static const char *const names[3] = {"arc/a.trpak", "arc/field_b.trpak", "arc/c.trpak"};
static const uint64_t begins[3] = {0x10, 0x500, 0x90000000ull};
static uint64_t fnv(const char *s) { uint64_t x = 0xCBF29CE484222645ull; for (; *s; s++) x = (x ^ (uint8_t)*s) * 0x100000001B3ull; return x; }
static uint32_t head(uint8_t *b) {  // root 16, its fields' places at 4 (2 fields)
    put(b, 0, 16, 4), put(b, 4, 8, 2), put(b, 6, 12, 2), put(b, 8, 4, 2), put(b, 10, 8, 2), put(b, 16, 12, 4);
    return 28;
}
static PackBuf copy(const uint8_t *b, uint32_t n) { uint8_t *d = malloc(n); memcpy(d, b, n); return (PackBuf){d, n}; }  // (of its size: a checker sees a read past it)

int main(void) {
    static uint8_t code[0x612d920 + 64];
    g_modules[0].base = (uint64_t)(uintptr_t)code;
    memcpy(code + 0xb62808, set_up_code, sizeof set_up_code), memcpy(code + 0xdff21c, update_code, sizeof update_code);
    memcpy(code + 0x9b45d4, close_code, sizeof close_code);
    char why[128] = "";
    // another version, other code, switched off: the game is left alone
    g_main_build_id[0] ^= 1, load_watch_hook(), g_main_build_id[0] ^= 1;
    CHECK(!hooked && !check);
    code[0xb62808] ^= 1, load_watch_hook(), code[0xb62808] ^= 1;
    CHECK(!hooked && !check && strstr(said, "no hook"));
    load_watch_hook();
    CHECK(hooked == 2 && check && report);
    CHECK(!watch(100, 1, why));  // (no loading screen made yet)
    Cpu c = {0};
    c.x[0] = (uint64_t)(uintptr_t)screen;
    uint64_t kind = g_modules[0].base + 0x3ded358;
    memcpy(screen, &kind, 8);
    to_run(&c);
    said[0] = 0;
    CHECK(!watch(200, 0, why));  // (down)
    for (int i = 0; i < 5; i++) CHECK(!watch(50, 1, why) && !watch(2, 0, why));  // (ordinary ones, each counted afresh)
    now += 600000000000ull;  // (the PC slept: just before a loading screen, and in one)
    CHECK(!watch(50, 1, why));
    now += 600000000000ull;
    CHECK(!watch(5, 1, why) && !watch(2, 0, why) && !said[0]);
    CHECK(watch(100, 1, why) == 1 && strstr(why, "up for 60 s"));  // (once)
    frames = frames - 100 * 60 + 60 * 60;
    report("[hang]");
    CHECK(listed == 1 && strstr(said, "3540 frames drawn"));
    CHECK(!watch(1, 0, why) && strstr(said, "went away after 100 s"));
    CHECK(watch(100, 1, why) == 1 && !watch(3, 0, why));
    said[0] = 0;
    CHECK(!watch(100, 1, why) && !watch(3, 0, why) && !said[0]);  // (two in a run)
    g_up.reports = 0;
    screen[0] ^= 1;
    CHECK(!watch(100, 1, why));  // (the object is something else now)

    // a scene change that ends with the loading screen it put up: taken away. Not one that is over as it should be, one that
    // goes on, or another's loading screen
    screen[0] ^= 1, screen[0x130] = 0;
    uint64_t f5 = (uint64_t)(uintptr_t)&flags_5, f7 = (uint64_t)(uintptr_t)&flags_7;
    memcpy(change + 0x70, &f5, 8), memcpy(change + 0x98, &f7, 8);
    change[0x60] = 7, flags_7 = 0x24, code[0x612d920] = 5;
    update(1, 1), update(0, 1), update(0, 0);
    CHECK(!closed && screen[0x130] == 1 && g_change.step == 7 && g_change.waits_7 == 0x24 && g_change.fade == 5);
    update(0, 2);
    CHECK(closed == 1 && !screen[0x130] && g_change.step == 9);
    update(1, 1), screen[0x130] = 0, update(0, 2);
    CHECK(closed == 1);
    update(1, 1), screen[0x130] = 0, update(0, 1), screen[0x130] = 1, update(0, 2);  // (its own had gone, this is another's)
    CHECK(closed == 1 && screen[0x130] == 1);
    screen[0x130] = 1, update(0, 1), update(0, 2);
    CHECK(closed == 1 && screen[0x130] == 1);
    g_fix = false, screen[0x130] = 0, update(1, 1), update(0, 2);
    CHECK(closed == 1 && screen[0x130] == 1);

    uint8_t index[256] = {0}, list[256] = {0};
    uint32_t a = head(index), b = head(list), h = a, o;
    put(index, 20, h - 20, 4), a = put(index, a, 3, 4);
    for (int i = 0; i < 3; i++) a = put(index, a, fnv(names[i]), 8);
    o = a, put(index, 24, o - 24, 4), a = put(index, a, 3, 4);
    for (int i = 0; i < 3; i++) a = put(index, a, begins[i], 8);
    put(list, 20, b - 20, 4), b = put(list, b, 0, 4);  // (the files: none here)
    put(list, 24, b - 24, 4), b = put(list, b, 3, 4);
    uint32_t at = b;
    b += 12;
    for (int i = 2; i >= 0; i--) {  // (the names, not in the packs' order)
        uint32_t e = at + 4 * (uint32_t)(2 - i);
        put(list, e, b - e, 4), b = put(list, b, strlen(names[i]), 4);
        memcpy(list + b, names[i], strlen(names[i])), b += (uint32_t)strlen(names[i]);
    }
    PackBuf pi = copy(index, a), pl = copy(list, b);
    static const struct { uint64_t off; int pack; } where[] = {{0, -1}, {0xf, -1}, {0x10, 0}, {0x4ff, 0}, {0x500, 1}, {0x8fffffff, 1}, {0x90000000, 2}, {~0ull, 2}};
    for (size_t i = 0; i < sizeof where / sizeof *where; i++) {
        uint64_t start = 0;
        int len = 0, k = where[i].pack;
        const char *name = pack_name_at(pi, pl, where[i].off, &start, &len);
        CHECK(k < 0 ? !name : name && len == (int)strlen(names[k]) && !memcmp(name, names[k], (size_t)len) && start == begins[k]);
    }
    CHECK(!pack_name_at((PackBuf){0}, (PackBuf){0}, 0x20, &(uint64_t){0}, &(int){0}));
    uint32_t seed = 1;  // (damaged ones: any answer, no read outside)
    for (int i = 0; i < 200000; i++) {
        PackBuf d = i & 1 ? pi : pl;
        uint32_t cut = 0;
        uint8_t was[4], *p = (uint8_t *)d.p + (seed = seed * 1664525 + 1013904223) / 7 % (d.n - 4);
        memcpy(was, p, 4), put(p, 0, (seed >> 3) & (i & 2 ? ~0u : 0xff), 4);
        if (i & 4) cut = seed / 11 % 64;
        uint64_t start;
        int len = 0;
        PackBuf x = pi, y = pl;
        *(i & 8 ? &x : &y) = (PackBuf){(i & 8 ? x : y).p, (i & 8 ? x : y).n - cut};
        const char *name = pack_name_at(x, y, seed, &start, &len);
        CHECK(!name || (name >= (const char *)y.p && name + len <= (const char *)y.p + y.n));
        memcpy(p, was, 4);
    }
    printf("loading screen watch: all passed\n");
    return 0;
}
