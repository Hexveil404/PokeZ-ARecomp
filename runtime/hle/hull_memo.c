// Pokémon Z-A: the distance between two convex shapes, not worked out again for the same question.
//
// The game's collision code asks how far apart two shapes are (main+0x48720 on 2.0.2: GJK over their corners) some two
// hundred times a frame in Lumiose, and while neither shape moves it asks the very same thing every frame: standing
// still, every call repeats one of the frame before; running, about one in five. The answer depends on nothing but the
// corners, their count, the relative transform and the float mode, so a call with all of those bit for bit the same
// gets the answer the game's own code gave then. Everything is compared, not only its hash.
//
// Called at the function's one call site (tools/za_patches.py HULL_DISTANCE). LARECOMP_HULL_MEMO=0: always the game's
// code; =2: both, and says when they differ.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../cpu.h"
#include "../rt.h"

GuestFn dispatch_lookup(uint64_t addr);

#define SETS 256
#define WAYS 4
#define CORNERS 64  // (both shapes' together; the city's pairs have about 35)
#define XFORM 0x50  // the transform (4 rows), then the distance and radius limits
#define UNSET 0x7f8a5bd17f8a5bd1ull  // in the result's vectors before the call: signalling NaNs, which no arithmetic gives

typedef struct {
    uint64_t tag;    // the hash; 0: free
    uint32_t na, nb;
    uint64_t fpcr, ret;
    bool full;       // the rest is filled in (from a question's second time on: a moving shape's never comes again)
    _Alignas(16) uint8_t xform[XFORM];
    _Alignas(16) uint64_t out[6];
    uint8_t corners[CORNERS * 12];
} Memo;
typedef struct { Memo m[SETS][WAYS]; uint8_t next[SETS]; } Table;
static __thread Table *t_table;  // (a thread's own: no lock)
static pthread_key_t table_key;  // (frees it with the thread: a restart of the game ends them all)
static pthread_once_t table_once = PTHREAD_ONCE_INIT;
static void table_init(void) { pthread_key_create(&table_key, free); }
static bool table_make(void) {
    pthread_once(&table_once, table_init);
    if ((t_table = calloc(1, sizeof *t_table))) pthread_setspecific(table_key, t_table);
    return t_table != NULL;
}

static uint64_t hash(const uint8_t *p, size_t n, uint64_t h) {
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h = (h ^ v) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

// The game's own code, its result into `out` (three 16-byte rows: the distance bound, the direction, the point; the last
// two stay UNSET where it leaves them alone)
static uint64_t work(Cpu *c, GuestFn fn, uint64_t out[6]) {
    uint64_t to = c->x[6];
    for (int i = 0; i < 6; i++) out[i] = UNSET;
    c->x[6] = (uint64_t)(uintptr_t)out;
    fn(c);
    c->x[6] = to;
    return c->x[0];
}
static void give(uint64_t to, const uint64_t out[6]) {
    ST64(to, out[0]);
    if (out[1] != UNSET) ST64(to + 8, out[1]);
    for (int i = 2; i < 6; i += 2)
        if (out[i] != UNSET || out[i + 1] != UNSET) ST64(to + 8 * i, out[i]), ST64(to + 8 * i + 8, out[i + 1]);
}

void rt_za_hull_distance(Cpu *c, uint64_t target) {
    static GuestFn fn;
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("LARECOMP_HULL_MEMO");
        fn = dispatch_lookup(target);
        mode = e ? atoi(e) : 1;
    }
    uint64_t a = c->x[0], b = c->x[2], xf = c->x[4], to = c->x[6];
    uint32_t na = (uint32_t)c->x[1], nb = (uint32_t)c->x[3];
    // (x5: a starting simplex the function would update; x7: counters. The call site passes neither)
    if (!mode || c->x[5] || c->x[7] || !to || na > CORNERS || nb > CORNERS || na + nb > CORNERS) {
        fn(c);
        return;
    }
    if (!t_table && !table_make()) {
        fn(c);
        return;
    }
    uint64_t h = hash((const uint8_t *)(uintptr_t)xf, XFORM, (uint64_t)na << 32 | nb) | 1;
    unsigned set = (unsigned)(h >> 40) % SETS;
    Memo *m = t_table->m[set];
    int w = 0;
    while (w < WAYS && m[w].tag != h) w++;
    if (w == WAYS) {  // (never asked: its hash only)
        w = t_table->next[set]++ % WAYS;
        m[w].tag = h, m[w].full = false;
        fn(c);
        return;
    }
    m += w;
    size_t la = na * 12u, lb = nb * 12u;
    if (m->full && m->na == na && m->nb == nb && m->fpcr == c->fpcr && !memcmp(m->xform, (const void *)(uintptr_t)xf, XFORM) &&
        !memcmp(m->corners, (const void *)(uintptr_t)a, la) && !memcmp(m->corners + la, (const void *)(uintptr_t)b, lb)) {
        if (mode == 2) {
            static _Atomic uint64_t same, other;
            _Alignas(16) uint64_t out[6];
            uint64_t r = work(c, fn, out);
            if (r == m->ret && !memcmp(out, m->out, sizeof out)) {
                if (++same % 100000 == 0) LOG("[hull] %llu repeated questions, the same answer; %llu another\n",
                                              (unsigned long long)same, (unsigned long long)other);
            } else if (++other <= 10)
                LOG("[hull] the same question, another answer: %llu, %llu\n", (unsigned long long)r, (unsigned long long)m->ret);
        }
        give(to, m->out);
        c->x[0] = m->ret;
        return;
    }
    m->na = na, m->nb = nb, m->fpcr = c->fpcr;
    memcpy(m->xform, (const void *)(uintptr_t)xf, XFORM);
    memcpy(m->corners, (const void *)(uintptr_t)a, la);
    memcpy(m->corners + la, (const void *)(uintptr_t)b, lb);
    m->ret = work(c, fn, m->out);
    m->full = true;
    give(to, m->out);
}
