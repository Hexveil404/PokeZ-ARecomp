// Frame generation: the presenter. See vk_framegen.h; the frames themselves are made in framegen.c.
//
// With it on, the window image is drawn n times for each frame of the game: the made frames first, the game's own last,
// each in a swapchain image of its own and each a submission. Drawing them takes no time to speak of, so without more
// they would all be shown at once. So the recorder thread (record.c) doesn't present: it hands each frame to the threads
// here. The first waits until the GPU has drawn it and notes when that was, the second presents it at its time, evenly
// spaced. (Two, because the second is asleep until one frame's time while the GPU finishes the next.)
//
// The presents go to a second queue of the same family: on the one queue a present waits behind whatever the recorder
// submitted meanwhile, which is the next frame's work, and the spacing would follow that. Where the family has only one
// queue (AMD's and Intel's graphics families), the two threads share it under a lock.
//
// When. The game's frames arrive when the GPU is done, not evenly. `at` is when the first frame of a batch is shown: a
// frame time after the last batch's, or when it is ready if that is later (then all after it move too). What a late one
// has added is given back over the next frames, a quarter each time of what the last 16 batches all had to spare and at
// most an eighth of a frame time. All of it has to go: frames waiting here hold their window images, and with those gone
// the game waits for one, which keeps the frames waiting for good - a delay of two more frames that Reflex, which looks at
// the GPU, doesn't see. The rest of the batch follows a n-th of a frame time apart. A batch without made frames (a cut,
// a movie) shows its one frame where the game's would have been, so that it keeps the rhythm.
//
// So a frame of the game's is shown (n - 1) / n of a frame time later than without this, and what the lateness adds.
//
//   LARECOMP_FRAMEGEN=0           not available at all, nor the second queue; =2, =3, =4: on, whatever the setting says
//   LARECOMP_FG_QUEUE=0           the presents on the one queue (tests what cards with one queue get)
//   LARECOMP_FG_REPORT=<s>        every <s> seconds the spacing of the shown frames, frame generation off too
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../../platform.h"
#include "../../settings.h"
#include "../rqueue.h"
#include "record.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_framegen.h"
#include "vk_reflex.h"
#include "vrr.h"

extern volatile uint32_t g_display_any_mhz;  // (device.c ui_run: the display's rate, waited for or not)
extern volatile uint32_t g_display_mhz;      // (framepace.c: ... 0 when the frames don't wait for it)
uint64_t za_frame_period(void);              // (framepace.c)
int za_fps_fixed(void);                      // (framepace.c)

static VkQueue queue2;             // (VK_NULL_HANDLE: the one queue)
static bool device_up;
static _Atomic int fg_n = 1;       // what the swapchain is made for
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;  // the one queue, shared

// ================================================================== the setting
static bool env_off(void) {
    static int off = -1;
    if (off < 0) off = ENV("LARECOMP_FRAMEGEN") && !atoi(ENV("LARECOMP_FRAMEGEN"));
    return off;
}
int vk_fg_state(void) {
    if (g_vk.dozen) return FG_DX12;
    if (g_vkc.render_pass || g_vkc.sync1 || env_off() || !vk_fg_gpu_ok() || vk_fg_programs() < 0) return FG_GPU;
    return vk_fg_most() > 1 ? FG_READY : za_fps_fixed() > 30 ? FG_FIXED : FG_DISPLAY;
}
// The time n shown frames take, ns: n refreshes. Where they don't wait for the display, a little more, so that a G-SYNC or
// FreeSync display stays the one that waits (the margin NVIDIA's own limiter leaves: 157 of 165, 224 of 240)
static double shown_time(int n) {
    double hz = g_display_any_mhz / 1000.0;
    if (!g_display_mhz) hz -= hz * hz / 3600;
    return 1e9 * n / hz;
}
// n is what leaves the game 30 frames a second, the least it is made for: 3x and not 4x on 120 Hz with the margin, and on
// 119.88. 2x also on 60 Hz, where the choice is that or nothing: without the margin, which only G-SYNC has a use for, and at
// 29.97 on a 59.94 Hz display that is waited for (at normal speed: framepace.c rt_za_action_clock). Game versions without
// the any-rate patches can't be slowed down for the display: it must have room for n times their 60 (or 30). With
// DLSS chosen, no more than it makes on this card, also when it stopped after errors: the built-in engine goes on with as
// many, not with the 4x of the setting and the lower frame rate that brings (Auto: it makes what DLSS can't)
int vk_fg_most(void) {
    int hz = (int)((g_display_any_mhz + 500) / 1000), fixed = za_fps_fixed(), n = FG_MAX;
    while (hz && n > 1 && (fixed || n == 2 ? n * (fixed ? fixed : 30) > hz : shown_time(n) > 33333400)) n--;
    int dlss = g_settings.fg_engine == FG_ENGINE_DLSS ? vk_dlssg_card() : 0;
    if (dlss && n > dlss + 1) n = dlss + 1;
    return n;
}
int vk_fg_want(void) {
    int n = ENV("LARECOMP_FRAMEGEN") ? atoi(ENV("LARECOMP_FRAMEGEN")) : g_settings.frame_generation;
    if (n < 2 || !device_up || vk_fg_state() != FG_READY) return 1;
    if (vk_fg_programs() != 1) return 1;  // (being built, framegen.c vk_fg_prepare: the swapchain follows once they are)
    return n < vk_fg_most() ? n : vk_fg_most();
}
int vk_fg_n(void) { return atomic_load_explicit(&fg_n, memory_order_relaxed); }
bool vk_fg_stale(void) { return vk_fg_want() != vk_fg_n(); }

// More frames than the display shows would be made for nothing, and with the frames waiting for the display they would
// queue up: each picture too many stays as delay
uint64_t vk_fg_period(void) {
    int n = vk_fg_n();
    if (n < 2 || g_display_any_mhz < 1000) return 0;
    return vrr_period(g_display_any_mhz / 1000.0, n, g_display_mhz != 0, vrr_state());
}

// (F1's start screen, on a display of hz) The game's frames a second that vk_fg_period will come to; 0: no limit
double vk_fg_game_rate(double hz, bool waits) {
    int n = vk_fg_want();  // (no rate of its own yet: the setting, or DLSS's most)
    if (n < 2 || hz < 1) return 0;
    const int whole = (int)(hz + .5);
    if (!waits) hz -= hz * hz / 3600;          // (shown_time)
    while (n > 2 && 1e9 * n / hz > 33333400) n--;  // (vk_fg_most)
    if (n == 2 && 2 * 30 > whole) return 0;
    double p = 1e9 * n / hz;
    if (!waits && p > 33333334) p = 33333334;
    return 1e9 / ceil(p);
}

// One batch of window images waits to be shown, one is on the GPU, one is being recorded, and the display has one or two.
// With fewer the game sometimes waits for one, after it has read the controller: a frame of delay that Reflex can't take away.
// (NVIDIA's driver gives 8 at most: enough for 2x; 3x and 4x lower the game's own rate, so its frames seldom need more)
uint32_t vk_fg_images(void) { return 3 * (uint32_t)vk_fg_want() + 2; }

// ================================================================== the thread
enum { QN = 32 };
static struct { FgPresent p; uint64_t ready; } q[QN];
static uint32_t q_in, q_drawn, q_out;  // frames handed over, drawn by the GPU, shown so far
static bool stop, hurry;
static int running;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static SDL_Thread *threads[2];

static struct {
    uint64_t at, ready, period;    // the last batch: its first frame's time, when it was drawn, the frame time gone by
    double mean;                   // (0: not known yet)
    int odd;                       // hitches in a row
    uint64_t spare[16];            // ... and how long each of the last 16 waited
    uint32_t i;
    uint64_t late, batches, waited;
} pace;

// The game's frame time: the cap's when the frames come at it, else a running mean of when they arrive
static uint64_t frame_time(uint64_t ready) {
    uint64_t cap = za_frame_period(), dt = ready - pace.ready;
    // (a frame of four times that is a hitch and says nothing. The third in a row is the frame rate: with a cap of 208 fps
    // - a 480 Hz display, 2x - a game at 50 is always that slow, and without this the made frames were shown for 5 ms, the
    // game's own for 15)
    if (dt < 4 * (uint64_t)pace.mean) pace.mean += ((double)dt - pace.mean) * 0.08, pace.odd = 0;
    else if (++pace.odd >= 3) pace.mean = (double)dt, pace.odd = 0;
    return cap && fabs(pace.mean - (double)cap) < (double)cap * 0.03 ? cap : (uint64_t)pace.mean;
}

static uint64_t batch_start(uint64_t ready) {
    bool again = !pace.ready || ready - pace.ready > 100000000ull;  // (a load, a pause: nothing to go by)
    if (!pace.mean) pace.mean = za_frame_period() ? (double)za_frame_period() : 16666667;
    pace.period = again ? (uint64_t)pace.mean : frame_time(ready);  // (after a load: the frame time from before it)
    uint64_t at = again ? ready : pace.at + pace.period;
    pace.batches++;
    if (at < ready) at = ready, pace.late++;
    else if (at > ready + 2 * pace.period) at = ready;  // (the frame rate went up)
    uint64_t s = pace.spare[pace.i++ % 16] = at - ready, least = s;
    for (int i = 0; i < 16; i++) if (pace.spare[i] < least) least = pace.spare[i];
    if (s > pace.period && least < s / 2) least = s / 2;  // (a whole frame behind: no need to look at the last 16)
    if (!again && least > 300000) {
        uint64_t back = (least - 300000) / 4 < pace.period / 8 ? (least - 300000) / 4 : pace.period / 8;
        at -= back;
        for (int i = 0; i < 16; i++) pace.spare[i] -= pace.spare[i] < back ? pace.spare[i] : back;
    }
    pace.at = at, pace.ready = ready;
    pace.waited += at - ready;
    return at;
}

static _Atomic bool lost;
bool vk_fg_lost(void) { return atomic_load_explicit(&lost, memory_order_relaxed); }
static bool drawn(uint64_t seq) {  // (false: quitting, or the device is lost)
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline, .pValues = &seq};
    for (int tries = 0; tries < 100; tries++) {
        VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 100000000ull);
        if (r == VK_SUCCESS) return true;
        if (r == VK_ERROR_DEVICE_LOST) {  // (the render thread's own waits report it and end the game; vk_fg_lost gets it there)
            LOG("[framegen] the GPU device is lost: no more frames are shown\n");
            atomic_store(&lost, true);
            return false;
        }
        if (r != VK_TIMEOUT) SDL_DelayNS(1000000);  // (no memory for the wait: again)
        pthread_mutex_lock(&mu);
        bool s = stop;
        pthread_mutex_unlock(&mu);
        if (s) return false;
    }
    return true;
}

static void show(const FgPresent *p, uint64_t ready) {
    static uint64_t batch, of = ~0ull;  // (the schedule's batch: its first frame's time, and the game's frame it is for)
    uint64_t at = ready;
    if (p->n) {
        if (p->frame != of) batch = batch_start(ready), of = p->frame;
        at = batch + pace.period * (uint64_t)p->k / (uint64_t)p->n;
    } else pace.ready = 0;  // (the start screen's)
    pthread_mutex_lock(&mu);
    bool now = hurry || stop;
    pthread_mutex_unlock(&mu);
    if (!now) plat_sleep_until_ns(at);
    rec_present_on(queue2 ? queue2 : g_vk.queue, p, !queue2);
}

static int drawn_thread(void *arg) {
    (void)arg;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL);  // (both: asleep nearly always, on time when not)
    pthread_mutex_lock(&mu);
    for (;;) {
        while (q_drawn == q_in && !stop) pthread_cond_wait(&cv, &mu);
        if (stop) break;
        uint64_t seq = q[q_drawn % QN].p.seq;
        pthread_mutex_unlock(&mu);
        bool ok = drawn(seq);
        uint64_t t = plat_now_ns();
        pthread_mutex_lock(&mu);
        if (!ok) stop = true;
        q[q_drawn++ % QN].ready = t;
        pthread_cond_broadcast(&cv);
    }
    running--;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return 0;
}

static int present_thread(void *arg) {
    (void)arg;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL);
    pthread_mutex_lock(&mu);
    for (;;) {
        while (q_out == q_drawn && !stop) pthread_cond_wait(&cv, &mu);
        if (stop) break;
        FgPresent p = q[q_out % QN].p;
        uint64_t ready = q[q_out % QN].ready;
        pthread_mutex_unlock(&mu);
        show(&p, ready);
        pthread_mutex_lock(&mu);
        q_out++;
        pthread_cond_broadcast(&cv);
    }
    running--;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return 0;
}

void vk_fg_push(const FgPresent *p) {
    pthread_mutex_lock(&mu);
    while (q_in - q_out == QN && !stop) pthread_cond_wait(&cv, &mu);  // (never: there are fewer images)
    if (!stop) q[q_in++ % QN].p = *p;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
}

void vk_fg_flush(void) {
    pthread_mutex_lock(&mu);
    hurry = true;
    while (q_out != q_in && running == 2) pthread_cond_wait(&cv, &mu);
    hurry = false;
    pthread_mutex_unlock(&mu);
}

void vk_fg_quit(void) {
    pthread_mutex_lock(&mu);
    stop = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < 2; i++) if (threads[i]) SDL_WaitThread(threads[i], NULL), threads[i] = NULL;
}

// (needed only with the presents on the one queue; nothing with frame generation off)
void vk_fg_queue_lock(void) { if (vk_fg_n() > 1 && !queue2) pthread_mutex_lock(&q_lock); }
void vk_fg_queue_unlock(void) { if (vk_fg_n() > 1 && !queue2) pthread_mutex_unlock(&q_lock); }

// ================================================================== device, swapchain
void vk_fg_device(VkQueue second) {
    queue2 = second;
    device_up = true;
    if (!env_off()) LOG("[framegen] the presents %s\n", second ? "can have a queue of their own" : "share the game's queue");
}

void vk_fg_made_swapchain(void) {  // (the render thread; the recorder and the presenter have nothing left to do)
    int n = vk_fg_want(), was = vk_fg_n();
    atomic_store(&fg_n, n);
    if (n > 1 && !threads[0]) {
        running = 2;
        if (queue2) vk_rfx_present_queue(queue2);
        threads[0] = SDL_CreateThread(drawn_thread, "framegen drawn", NULL);
        threads[1] = SDL_CreateThread(present_thread, "framegen present", NULL);
        if (!threads[0] || !threads[1]) FATAL("[framegen] no thread: %s\n", SDL_GetError());
    }
    if (n == was) return;
    pace.ready = 0, pace.mean = 0, pace.odd = 0;
    if (was > 1) LOG("[framegen] %llu of the game's frames shown, %llu of them late\n", (unsigned long long)pace.batches, (unsigned long long)pace.late);
    pace.batches = pace.late = 0;
    if (n > 1) LOG("[framegen] on: %d frames shown for each of the game's\n", n);
    else LOG("[framegen] off\n");
}

// ================================================================== what was shown
static _Atomic uint32_t rate_game, rate_shown;  // 1/100 frames a second
void vk_fg_rates(double *game, double *shown) {
    bool on = vk_fg_n() > 1;
    *game = on ? atomic_load(&rate_game) / 100.0 : 0;
    *shown = on ? atomic_load(&rate_shown) / 100.0 : 0;
}

static int cmp_f(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
void vk_fg_shown(const FgPresent *p, uint64_t at) {
    static double every = -1;
    if (every < 0) every = ENV("LARECOMP_FG_REPORT") ? atof(ENV("LARECOMP_FG_REPORT")) : 0;
    bool own = !p->n || p->k == p->n - 1;  // (the game's own frame)
    if (vk_fg_n() > 1) {
        static uint64_t from;
        static uint32_t ng, ns;
        if (at - from > 2000000000ull) from = at, ng = ns = 0;
        ng += own, ns++;
        if (at - from >= 500000000ull) {
            atomic_store(&rate_game, (uint32_t)(ng * 1e11 / (double)(at - from) + 0.5));
            atomic_store(&rate_shown, (uint32_t)(ns * 1e11 / (double)(at - from) + 0.5));
            from = at, ng = ns = 0;
        }
    }
    if (every <= 0) return;
    // the time between two presents, and from the game reading the controller to its frame's present (first: the first
    // frame that has any of it, a made one; own: the game's)
    enum { KEEP = 4096 };
    static float gap[KEEP];
    static uint64_t last, from, seen;
    static uint32_t n, n_own, n_first;
    static uint64_t late;
    static double first, all;
    if (!from) from = at;
    if (last && n < KEEP) gap[n++] = (float)(at - last) / 1e6f;
    last = at;
    uint64_t in = vk_rfx_input_at(p->frame_id);
    if (in && at > in) {
        if (p->frame_id != seen) first += (double)(at - in) / 1e6, n_first++, seen = p->frame_id;
        if (own) all += (double)(at - in) / 1e6, n_own++;
    }
    if (at - from < (uint64_t)(every * 1e9) || n < 2) return;
    double sum = 0, sq = 0;
    for (uint32_t i = 0; i < n; i++) sum += gap[i], sq += (double)gap[i] * gap[i];
    sum /= n, sq = sq / n - sum * sum;
    qsort(gap, n, sizeof *gap, cmp_f);
    uint32_t w = n / 100 ? n / 100 : 1;
    double worst = 0;
    for (uint32_t i = n - w; i < n; i++) worst += gap[i];
    LOG("[framegen] report: %u shown, one every %.2f ms +- %.2f, the worst 1 %% %.2f, the shortest 1 %% under %.2f; controller to "
        "the first frame with it %.2f ms, to the game's own %.2f; %llu late; made in %.2f ms on the GPU\n", n + 1, sum, sqrt(sq > 0 ? sq : 0), worst / w,
        gap[w - 1], n_first ? first / n_first : 0.0, n_own ? all / n_own : 0.0, (unsigned long long)(pace.late < late ? pace.late : pace.late - late),
        vk_fg_gpu_ms());
    extern uint64_t g_vk_frame_waits[4];
    static uint64_t w0, b0, a0;
    uint64_t aw = __atomic_load_n(&g_vk_frame_waits[1], __ATOMIC_RELAXED), db = pace.batches - b0;
    LOG("[framegen] waits: drawn frames for their turn %.2f ms, the game for a window image %.2f ms a frame (%u images)\n",
        db ? (double)(pace.waited - w0) / 1e6 / (double)db : 0.0, db ? (double)(aw - a0) / 1e6 / (double)db : 0.0, g_vk.sc_count);
    w0 = pace.waited, b0 = pace.batches, a0 = aw;
    late = pace.late;
    n = n_own = n_first = 0, first = all = 0, from = at;
}
