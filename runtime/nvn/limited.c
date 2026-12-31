// "Limited by": see limited.h. Each half second the counters the frame pacing has anyway are compared with the time that
// went by. A frame rate has one limit at a time, so the first one that explains it is the answer: our own waits first
// (the frame limit, V-Sync), then who had no time left. The game's own threads can't be measured that way (150 of them, and
// the one that matters changes), so they are what is left when nothing else was busy.
#include "limited.h"

#include <stdatomic.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../platform.h"
#include "../rt.h"
#include "../settings.h"

#define WINDOW_NS 500000000ull
#define HOLD_NS 1000000000ull  // a new answer has to last this long too, else the line flickers at an edge

Limit limit_of(const LimitLook *l) {
    if (l->longest > 0.25 || l->draws < 300) return LIMIT_NONE;  // (a load; a menu, a movie, the title)
    // (paced alone doesn't say it: below the limit a short frame after a long one waits too. half: the game's own 30 fps mode)
    bool half = !l->chosen && l->target > 45 && fabs(l->fps - 30) < 1 && l->paced > 0.1;
    // (just short of the limit it has to be seen waiting: a Deck at 61 of 63 fps never did. shown is 0.03 without any wait)
    const bool reached = l->target > 0 && (l->fps > l->target * 0.99 || (l->fps > l->target * 0.95 && (l->paced > 0.03 || l->shown > 0.1)));
    if (half || reached) return !l->held ? LIMIT_FRAMES : l->synced ? LIMIT_VSYNC : LIMIT_DISPLAY;
    if (l->build > 0.25 && l->longest * l->fps > 1.5) return LIMIT_SHADERS;  // (frames that waited for one, not only builds beside)
    // (no GPU timer: a wait for an image can be one for the GPU too, so it isn't known)
    if (l->shown > 0.1 && l->gpu < 0.85) return l->gpu < 0 ? LIMIT_NONE : l->synced ? LIMIT_VSYNC : LIMIT_OUTSIDE;
    // (never 1: the GPU waits for the next submission at each frame's start. A Deck at its limit, the busy street: 0.87..0.92)
    bool gpu = l->gpu > 0.85, draw = l->draw > 0.8;  // (a fast PC at 720p, the render thread its limit: 0.82..0.92. The Deck's mixed case below: up to 0.79)
    // One power budget for the CPU and the GPU, used up: what one of them saves the other one gets. In the Deck's busy street
    // 75 % of the resolution gave 42 fps for 40. With the GPU busy all the time a lower resolution does help
    // (a GPU busy half the time isn't it, whatever the flag says: 25 % of the resolution gave 44 fps)
    if (l->power && l->gpu > 0.7) return l->gpu > 0.95 ? LIMIT_GPU_POWER : LIMIT_POWER;
    if (gpu && draw) return LIMIT_BOTH;
    if (gpu) return LIMIT_GPU;
    // (else the game's own threads, or they and the drawing in turn: a Deck at 25 % of the resolution, 22 ms a frame. 4 ms more
    // in the render thread made it 24, in the presenting thread 22.8)
    return draw ? LIMIT_DRAW : LIMIT_CPU;
}

#ifdef __linux__
// The chip's own word on its power limit: amdgpu's gpu_metrics, the APUs' format 2.2 and later 2.x (indep_throttle_status, bits
// 0..7: the power limits). Desktop cards have another format, and reach theirs at every full load.
static bool card_is(int i) {  // (the GPU the game renders on, not an APU beside it)
    extern void vk_gpu_ids(uint32_t *vendor, uint32_t *device);
    uint32_t want[2], is[2] = {0, 0};
    vk_gpu_ids(&want[0], &want[1]);
    for (int k = 0; k < 2; k++) {
        char p[96];
        snprintf(p, sizeof p, "/sys/class/drm/card%d/device/%s", i, k ? "device" : "vendor");
        FILE *f = fopen(p, "r");
        if (f && fscanf(f, "%x", &is[k]) != 1) is[k] = 0;
        if (f) fclose(f);
    }
    return is[0] == want[0] && is[1] == want[1];
}
static bool power_limited(void) {
    static char path[96];
    static int st;  // 0: not looked yet, 1: there, -1: none
    unsigned char b[256];
    for (int i = st > 0 ? 99 : 0; !st && i < 8; i++) {
        snprintf(path, sizeof path, "/sys/class/drm/card%d/device/gpu_metrics", i);
        FILE *f = fopen(path, "rb");
        size_t n = f ? fread(b, 1, sizeof b, f) : 0;
        if (f) fclose(f);
        if (n >= 128 && b[2] == 2 && b[3] >= 2 && card_is(i)) st = 1;
        if (st) break;
    }
    if (!st) st = -1;
    if (st < 0) return false;
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(b, 1, sizeof b, f) : 0;
    if (f) fclose(f);
    return n >= 128 && b[120] != 0;
}
// (a thread of its own: a read takes 0.4 ms, now and then 2)
static _Atomic uint32_t power_looks, power_hits;
static _Atomic bool power_wanted;
static void *power_run(void *arg) {
    (void)arg;
    for (;;) {
        bool on = atomic_load(&power_wanted);
        struct timespec w = {on ? 0 : 1, on ? WINDOW_NS / 4 : 0};
        nanosleep(&w, NULL);
        if (!on) continue;
        if (power_limited()) atomic_fetch_add(&power_hits, 1);
        atomic_fetch_add(&power_looks, 1);
    }
    return NULL;
}
static bool power_since_last(bool wanted) {
    static bool started;
    static uint32_t looks0, hits0;
    pthread_t t;
    atomic_store(&power_wanted, wanted);
    if (!wanted) return false;
    if (!started) {
        started = true;
        if (pthread_create(&t, NULL, power_run, NULL) == 0) pthread_detach(t);
    }
    uint32_t n = atomic_load(&power_looks), h = atomic_load(&power_hits), dn = n - looks0, dh = h - hits0;
    looks0 = n, hits0 = h;
    return dn && dh * 2 >= dn;
}
#else
static bool power_since_last(bool wanted) { (void)wanted; return false; }
#endif

static _Atomic int answer;
Limit limited_by(void) { return (Limit)atomic_load_explicit(&answer, memory_order_relaxed); }

uint64_t g_limit_wait_ns;  // (objects.c present_pace: the frame limit's waits so far)
void limited_frame(uint64_t now) {
#ifndef __APPLE__
    extern uint64_t rq_render_cpu_ns(void), rec_cpu_ns(void), vk_draws_total(void), vk_shown_wait_ns(void);
    extern int64_t pace_gpu_ns(void);
    extern uint64_t vk_build_ns(void);
    extern int background_fps(void);
    extern int za_fps_target(void);
    extern bool za_fps_held(void);
    extern volatile uint32_t g_display_mhz;
    static int log = -1;  // LARECOMP_LOG_LIMIT=1: every look
    if (log < 0) log = getenv("LARECOMP_LOG_LIMIT") != NULL;
    typedef struct { uint64_t at, paced, shown, draw, rec, build, draws; int64_t gpu; } Sums;
    static Sums a;
    static uint64_t last, longest, since;
    static int frames;
    static Limit next;
    if (!log && g_settings.show_fps < 2) {
        if (a.at) power_since_last(false);
        a.at = 0, atomic_store_explicit(&answer, LIMIT_NONE, memory_order_relaxed);
        return;
    }
    if (now - last > longest) longest = now - last;
    last = now, frames++;
    if (a.at && now - a.at < WINDOW_NS) return;
    Sums b = {now, __atomic_load_n(&g_limit_wait_ns, __ATOMIC_RELAXED), vk_shown_wait_ns(), rq_render_cpu_ns(), rec_cpu_ns(),
              vk_build_ns(), vk_draws_total(), pace_gpu_ns()};
    if (a.at) {
        double t = (double)(now - a.at);
        double rq = (double)(b.draw - a.draw) / t, rec = (double)(b.rec - a.rec) / t;
        LimitLook l = {.fps = frames * 1e9 / t, .target = za_fps_target() ? za_fps_target() : g_settings.fps60 ? 60 : 30,
                       .paced = (double)(b.paced - a.paced) / t, .shown = (double)(b.shown - a.shown) / t,
                       .gpu = b.gpu < 0 ? -1 : (double)(b.gpu - a.gpu) / t, .draw = rq > rec ? rq : rec,
                       .build = (double)(b.build - a.build) / t, .draws = (double)(b.draws - a.draws) / frames,
                       .longest = (double)longest / 1e9, .synced = g_display_mhz != 0, .held = za_fps_held(), .chosen = za_fps_target() != 0, .power = power_since_last(true)};
        Limit is = background_fps() ? LIMIT_FRAMES : limit_of(&l);  // (F1 > Background limit: its wait is none of those above)
        if (is != next) next = is, since = now;
        if (is == LIMIT_NONE || now - since >= HOLD_NS) atomic_store_explicit(&answer, is, memory_order_relaxed);
        if (log) LOG("[limit] %d (shown %d): %.1f fps of %.0f, paced %.2f shown %.2f gpu %.2f render %.2f recorder %.2f build %.2f, "
                     "%.0f draws, longest %.0f ms, power limit %d\n", is, limited_by(), l.fps, l.target, l.paced, l.shown, l.gpu, rq,
                     rec, l.build, l.draws, l.longest * 1e3, l.power);
    }
    a = b, frames = 0, longest = 0;
#else
    (void)now;
#endif
}
