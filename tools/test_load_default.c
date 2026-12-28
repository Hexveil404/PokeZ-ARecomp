// The default load distances copied before they are set (runtime/hle/loaddefault.c) against a small stand-in for the
// game's three functions: a component puts its object in place and fills it in, a frame copies the one in place when it
// is another than the last time, under the manager's lock. Built by tools/test_load_default.py, which runs each case in
// its own process; no game data.
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include "rt.h"
static int lines;
#undef LOG
#define LOG(...) (lines++)
#include LOAD_DEFAULT_C
// (as the game has them: the lock's owner, the free lock, the object copied last, an object's size)
_Static_assert(LOCK_OWNER == 0xa102 && LOCK_FREE == 0x5f && COPIED == 0xa260 && OBJECT == 0xb0, "the manager's layout");

Module g_modules[6];
int g_nmodules = 1, g_game_is_la;
uint8_t g_main_build_id[8];
uint64_t plat_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec; }
void plat_sleep_until_ns(uint64_t t) { while (plat_now_ns() < t) sched_yield(); }

// ---- the stand-in
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static uint8_t *image;
static _Alignas(16) uint8_t manager[0xb000], object[OBJECT];
static uint64_t handle;          // (what a setter gets: the address of the object's address)
static float set_to[5], live[5]; // the object's distances and its "on"; what the scenes look up
static int copies, hooked;
static _Atomic int in_copy, go_on;
static GuestFn to_run;
#define AT(T, a) (*(_Atomic T *)(a))
static void fourth(Cpu *c) { uint64_t o = LD64(c->x[0]); c->x[0] = 1; memcpy((void *)(uintptr_t)(o + 12), &set_to[3], 4); }
bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body) {
    CHECK(addr == g_modules[0].base + g_build->last);
    return hooked++, *body = fourth, to_run = to, true;
}
static void frame(int slowly) {  // the game's own copy
    uint8_t is_free = LOCK_FREE;
    while (!atomic_compare_exchange_weak(&AT(uint8_t, manager + LOCK_OWNER), &is_free, 9)) is_free = LOCK_FREE;
    if (AT(uint64_t, manager + COPIED) != (uint64_t)(uintptr_t)object) {
        float now[5];
        memcpy(now, object, sizeof now);  // (read first, noted later: what another thread may see of the two)
        if (slowly) { in_copy = 1; while (!go_on) sched_yield(); plat_sleep_until_ns(plat_now_ns() + 30000000); }
        AT(uint64_t, manager + COPIED) = (uint64_t)(uintptr_t)object;
        memcpy(live, now, sizeof live), copies++;
    }
    AT(uint8_t, manager + LOCK_OWNER) = LOCK_FREE;
}
static void *slow_frame(void *a) { return frame(1), a; }
static void put_in_place(void) { memset(object, 0x5a, sizeof object); handle = (uint64_t)(uintptr_t)object; }
static void fill(void) {
    static Cpu c;
    memcpy(object, set_to, 12), memcpy(object + 16, &set_to[4], 4);
    c.x[0] = (uint64_t)(uintptr_t)&handle, c.tpidr = 5 << 13;
    to_run(&c);
    CHECK(c.x[0] == 1);  // (the setter's own registers)
}
static void game(const Build *b) {
    image = calloc(1, 0x3f00000);
    g_modules[0].base = (uint64_t)(uintptr_t)image;
    memcpy(g_main_build_id, b->id, 8);
    memcpy(image + b->last, b->code, sizeof b->code);
    memcpy(image + b->copying + NOTES, notes_code, sizeof notes_code), memcpy(image + b->copying + COPY, copy_code, sizeof copy_code);
    *(uint64_t *)(image + b->manager) = (uint64_t)(uintptr_t)manager;
    manager[LOCK_OWNER] = LOCK_FREE;
    for (int i = 0; i < 5; i++) set_to[i] = 100 + i;
}

int main(int argc, char **argv) {
    int k = argc > 1 ? atoi(argv[1]) : 0;
    game(&builds[k == 2]);
    if (k == 5) image[builds[0].last + 9] ^= 1;
    if (k == 6) image[builds[0].copying + COPY + 4] ^= 1;
    if (k == 7) g_main_build_id[0] ^= 1;
    load_default_hook();
    if (k >= 5) {  // other code, another version: nothing hooked, one line
        CHECK(!hooked && lines == 1);
        return printf("%d: left alone\n", k), 0;
    }
    CHECK(hooked == 1 && !lines);
    put_in_place();
    if (k == 1 || k == 2) {  // a frame in the gap: the next one has the distances, and the ones after copy nothing
        frame(0);
        CHECK(memcmp(live, set_to, sizeof live));
        fill();
        uint64_t noted = AT(uint64_t, manager + COPIED);
        CHECK(noted && noted != handle && !memcmp((void *)(uintptr_t)noted, object, OBJECT));  // (its readers: the same)
        frame(0), frame(0);
        CHECK(!memcmp(live, set_to, sizeof live) && copies == 2 && lines == 1);
    } else if (k == 3) {  // none in the gap: as if not hooked
        fill();
        CHECK(!AT(uint64_t, manager + COPIED));
        frame(0), frame(0);
        CHECK(!memcmp(live, set_to, sizeof live) && copies == 1 && !lines);
    } else {  // one that read the object in the gap and notes it only after the last distance is in
        pthread_t t;
        pthread_create(&t, NULL, slow_frame, NULL);
        while (!in_copy) sched_yield();
        go_on = 1;
        fill();
        pthread_join(t, NULL);
        CHECK(memcmp(live, set_to, sizeof live));
        frame(0);
        CHECK(!memcmp(live, set_to, sizeof live) && copies == 2 && lines == 1);
    }
    return printf("%d: the distances are in\n", k), 0;
}
