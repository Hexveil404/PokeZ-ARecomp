// NVIDIA Reflex through VK_NV_low_latency2: see vk_reflex.h.
//
// Adapted from mkw-recomp's runtime/gfx/vk/device/vk_reflex.c and vk_reflex_frame.c (github.com/adriadam10/mkw-recomp,
// commit f2789d6), under its licence:
//
//   MIT License
//
//   Copyright (c) 2026 Adrià
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all
//   copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE.
//
// What it does. When the GPU is the slower side, each frame's work waits behind the frames before it (overlap_defer in
// exec.c lets two queue), and the controller was read before that wait. So the game's frame clock asks the driver when to
// start (vkLatencySleepNV: it signals a timeline semaphore) and waits there, before the controller is read: the frame
// then reaches the GPU about when the GPU is done with the one before. A frame rate cap has the same flaw, and worse: its
// wait sits in the present, the next frame is made meanwhile and then waits for its own turn, so at 60 fps what is shown
// was read from the controller two frames, 33 ms, before. With Reflex on that wait is made at the frame clock too
// (framepace.c rt_za_frame_dt).
//
// The markers tell the driver which work belongs to which frame. Everything goes through one queue in order, so the
// spec's implicit rules do that by themselves: submissions belong to the next present, a present to the last
// PRESENT_START. (VkLatencySubmissionPresentIdNV isn't needed until frame
// generation has run: record.c rec_QueueSubmit2. Marker ids have nothing to do with VkPresentIdKHR.)
//
// Threads. vkSetLatencyMarkerNV and vkSetLatencySleepModeNV may name the swapchain while others use it, anything but its
// destruction; vkLatencySleepNV has no such exception, so it takes sc_lock, which the acquire and the present hold.
//   tick           the id of the frame the game makes now: its frame thread counts it up at a frame clock
//                  (tick / handed / id_of are counted while Reflex or Anti-Lag 2 is on: antilag.c uses the same ids)
//   handed         the last one whose lists were submitted; id_of: which one each present (by its number) shows
//   open / users   calls are let in while `open`; vk_rfx_detach closes and waits for those inside (never the wait on
//                  the semaphore, which names no swapchain and may take a while)
//   sem, sem_want  the game's frame thread's, between enter and leave; attach (closed, nobody inside) may replace them
//   sleep_due      sleeps since the last present: the spec wants one per present, and with the window minimised or
//                  nothing acquired there is none
//
//   LARECOMP_REFLEX=0             VK_NV_low_latency2 isn't enabled at all; =1, =2: On, On + Boost whatever the setting says
//   LARECOMP_REFLEX_REPORT=<s>    every <s> seconds the driver's own times (vkGetLatencyTimingsNV), with Reflex off too
#include "vk_reflex.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../platform.h"
#include "../../settings.h"
#include "../rqueue.h"
#include "vk.h"
#include "vk_antilag.h"
#include "vk_framegen.h"

uint64_t renderer_present_count(void);
extern __thread uint64_t g_blocked_ns;  // (kernel.c: this thread's idle time)

static uint32_t rev;  // (the extension's revision; 0: not enabled)
static PFN_vkSetLatencySleepModeNV set_sleep_mode;
static PFN_vkLatencySleepNV latency_sleep;
static PFN_vkSetLatencyMarkerNV set_marker;
static PFN_vkGetLatencyTimingsNV get_timings;
static PFN_vkQueueNotifyOutOfBandNV notify_oob;

static pthread_mutex_t sc_lock = PTHREAD_MUTEX_INITIALIZER;
static VkSwapchainKHR sc;
static bool sc_low;                // (made with latencyModeEnable)
static _Atomic bool open_, quit;
static _Atomic int users;
static _Atomic int mode;           // as the driver was last told: 0 off, 1 on, 2 on + boost
static VkSemaphore sem;
static uint64_t sem_want;          // the last value asked for
static _Atomic int sleep_due;
static _Atomic uint64_t tick, handed, id_of[16];
static _Atomic uint64_t begun[16]; // the ids given a SIMULATION_START, by id % 16 (others get no marker)
static _Atomic uint64_t paced[16]; // ... and those that waited for the cap then
static _Atomic uint64_t input_at[16];
static _Atomic uint64_t n_sleeps, sleep_ns, n_late, n_no_present, n_pending, n_busy, n_failed;

int background_fps(void);  // (../objects.c: the limit without the focus, 0: none now)
static int wanted(void) {
    const char *e = ENV("LARECOMP_REFLEX");
    int m = e ? atoi(e) : g_settings.reflex;
    if (m < 1 && vk_fg_want() > 1) m = 1;  // (frame generation shows the game's frames later: Reflex comes with it)
    if (m > 1 && background_fps()) m = 1;  // (Boost holds the GPU's clocks up: not in the background with a limit there)
    return m < 0 ? 0 : m > 2 ? 2 : m;
}
static double report_every(void) {  // (seconds; 0: no report)
    static double s = -1;
    if (s < 0) s = ENV("LARECOMP_REFLEX_REPORT") ? atof(ENV("LARECOMP_REFLEX_REPORT")) : 0;
    return s;
}
static const char *mode_name(int m) { return m == 2 ? "on + boost" : m ? "on" : "off"; }

static bool enter(void) {
    if (!atomic_load(&open_)) return false;
    atomic_fetch_add(&users, 1);
    if (atomic_load(&open_)) return true;
    atomic_fetch_sub(&users, 1);
    return false;
}
static void leave(void) { atomic_fetch_sub(&users, 1); }
static bool counting(void) { return atomic_load(&open_) || vk_alag_on(); }  // (whether frame ids are counted)

// ================================================================== device, swapchain
void vk_rfx_device(uint32_t revision) {
    if (revision) {
        set_sleep_mode = (PFN_vkSetLatencySleepModeNV)vkGetDeviceProcAddr(g_vk.dev, "vkSetLatencySleepModeNV");
        latency_sleep = (PFN_vkLatencySleepNV)vkGetDeviceProcAddr(g_vk.dev, "vkLatencySleepNV");
        set_marker = (PFN_vkSetLatencyMarkerNV)vkGetDeviceProcAddr(g_vk.dev, "vkSetLatencyMarkerNV");
        get_timings = (PFN_vkGetLatencyTimingsNV)vkGetDeviceProcAddr(g_vk.dev, "vkGetLatencyTimingsNV");
        notify_oob = (PFN_vkQueueNotifyOutOfBandNV)vkGetDeviceProcAddr(g_vk.dev, "vkQueueNotifyOutOfBandNV");
        if (set_sleep_mode && latency_sleep && set_marker && get_timings) rev = revision;
    }
    if (rev) LOG("[reflex] available: VK_NV_low_latency2 revision %u\n", rev);
    else LOG("[reflex] not available: %s\n", vk_rfx_state() == RFX_NOT_NVIDIA ? "not an NVIDIA GPU" :
             vk_rfx_state() == RFX_DX12 ? "running on DirectX 12" :
             ENV("LARECOMP_REFLEX") && !atoi(ENV("LARECOMP_REFLEX")) ? "LARECOMP_REFLEX=0" :
             "no VK_NV_low_latency2 with VK_KHR_present_id and VK_KHR_present_wait in this driver");
}

int vk_rfx_state(void) {
    return rev ? RFX_READY : g_vk.dozen ? RFX_DX12 : g_vk.props.vendorID != 0x10de ? RFX_NOT_NVIDIA : RFX_OLD_DRIVER;
}

bool vk_rfx_stale(void) { return rev && sc && sc_low != (wanted() != 0); }

// latencyModeEnable only while the setting is on: it changes the driver's present path, and off is to be exactly what it
// was. So switching between off and on makes a new swapchain (as HDR and V-Sync do); On and Boost share one.
const void *vk_rfx_swapchain_next(VkSwapchainLatencyCreateInfoNV *own, const void *next) {
    if (!rev || !wanted()) return next;
    *own = (VkSwapchainLatencyCreateInfoNV){.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV, .pNext = next,
                                            .latencyModeEnable = VK_TRUE};
    return own;
}

static void log_counts(void) {
    uint64_t n = atomic_load(&n_sleeps);
    LOG("[reflex] %llu sleeps, %.2f ms on average, %llu over 100 ms; skipped: %llu with nothing presented, %llu with the one before "
        "still pending, %llu with the swapchain busy, %llu refused by the driver\n", (unsigned long long)n,
        n ? atomic_load(&sleep_ns) / 1e6 / (double)n : 0.0, (unsigned long long)atomic_load(&n_late),
        (unsigned long long)atomic_load(&n_no_present), (unsigned long long)atomic_load(&n_pending),
        (unsigned long long)atomic_load(&n_busy), (unsigned long long)atomic_load(&n_failed));
}

// Off is a structure of zeroes, never NULL, which the spec allows as well: NVIDIA's driver 621.01 read through the
// pointer all the same and crashed (mkw-recomp, on an RTX 5080)
static void tell_mode(int m) {
    VkLatencySleepModeInfoNV mi = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, .lowLatencyMode = m != 0,
                                   .lowLatencyBoost = m == 2, .minimumIntervalUs = 0};
    VkResult r = set_sleep_mode(g_vk.dev, sc, &mi);
    if (r != VK_SUCCESS) { LOG("[reflex] the driver refused the mode \"%s\" (%d)\n", mode_name(m), r); m = 0; }
    atomic_store(&mode, m);
}

void vk_rfx_attach(VkSwapchainKHR made) {
    if (!rev || atomic_load(&quit)) return;
    sc = made, sc_low = wanted() != 0;
    if (!sc_low && report_every() <= 0) return;  // (off: no call at all names the swapchain)
    uint64_t v = 0;
    if (sem) vkGetSemaphoreCounterValue(g_vk.dev, sem, &v);
    if (!sem || v < sem_want) {  // (a signal still owed to the old one may yet come: left alone, a swapchain is rarely made)
        VkSemaphoreTypeCreateInfo ti = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ti};
        VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &sem));
        sem_want = 0;
    }
    atomic_store(&sleep_due, 0);
    if (sc_low) tell_mode(wanted());
    LOG("[reflex] %s%s\n", mode_name(atomic_load(&mode)), atomic_load(&mode) ? ": the driver's sleep and the frame rate cap "
        "wait before the game reads the controller" : ", measuring only (LARECOMP_REFLEX_REPORT)");
    atomic_store(&open_, true);
}

void vk_rfx_detach(void) {
    if (!sc) return;
    bool was = atomic_exchange(&open_, false);
    while (atomic_load(&users)) SDL_Delay(0);  // (driver calls that return at once; the wait on the semaphore isn't one)
    if (was && atomic_load(&mode)) { log_counts(); tell_mode(0); }
    atomic_store(&mode, 0);
    sc = VK_NULL_HANDLE, sc_low = false;
}

// Quitting: the game's threads run on until the process ends, and layers tear their swapchain state down before that
// (device.c backend_quit). At most 0.2 s: a call stuck in the driver must not keep the window open.
void vk_rfx_quit(void) {
    atomic_store(&quit, true);
    bool was = atomic_exchange(&open_, false);
    for (int i = 0; i < 200 && atomic_load(&users); i++) SDL_Delay(1);
    if (was && atomic_load(&mode)) log_counts();
    atomic_store(&mode, 0);
}

// (without Reflex only frame generation presents on another thread than the one that acquires)
void vk_rfx_lock(void) { if (rev || vk_fg_n() > 1) pthread_mutex_lock(&sc_lock); }
void vk_rfx_unlock(void) { if (rev || vk_fg_n() > 1) pthread_mutex_unlock(&sc_lock); }

// ================================================================== the frame
bool vk_rfx_on(void) { return atomic_load(&mode) != 0 && atomic_load(&open_); }

static void mark(VkLatencyMarkerNV m, uint64_t id) {
    if (!id || atomic_load(&begun[id % 16]) != id || !enter()) return;
    VkSetLatencyMarkerInfoNV mi = {.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .presentID = id, .marker = m};
    set_marker(g_vk.dev, sc, &mi);
    leave();
}

static bool lock_for(long ms) {  // (sc_lock: held by a present or an acquire that waits for the display)
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += ms * 1000000;
    if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
    return pthread_mutex_timedlock(&sc_lock, &ts) == 0;
}

// Asks for one sleep (entered; leaves). False: no sleep this time
static bool sleep_ask(VkSemaphore *s, uint64_t *value) {
    bool asked = false;
    uint64_t v = 0;
    if (atomic_load(&sleep_due) >= 3) atomic_fetch_add(&n_no_present, 1);  // (up to two frames are on their way at any time)
    else if (vkGetSemaphoreCounterValue(g_vk.dev, sem, &v) == VK_SUCCESS && v < sem_want) atomic_fetch_add(&n_pending, 1);
    else if (!lock_for(50)) atomic_fetch_add(&n_busy, 1);
    else {
        VkLatencySleepInfoNV si = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, .signalSemaphore = sem, .value = sem_want + 1};
        VkResult r = latency_sleep(g_vk.dev, sc, &si);
        pthread_mutex_unlock(&sc_lock);
        asked = r == VK_SUCCESS;
        if (asked) *s = sem, *value = ++sem_want, atomic_fetch_add(&sleep_due, 1);
        else if (atomic_fetch_add(&n_failed, 1) == 0) LOG("[reflex] vkLatencySleepNV failed (%d)\n", r);
    }
    leave();
    return asked;
}

// The game's frame clock, on its frame thread. A tick while the last frame's lists aren't submitted yet belongs to that
// frame (a loading screen runs many ticks for a present): no second sleep, no second start.
bool vk_rfx_new_frame(void) { return counting() && atomic_load(&tick) == atomic_load(&handed); }
uint64_t vk_rfx_tick(void) { return atomic_load(&tick); }

void vk_rfx_frame_start(bool cap_waited) {
    bool rfx = enter();
    if (!rfx && !vk_alag_on()) return;
    int m = rfx ? atomic_load(&mode) : 0, w = wanted();
    if (m && w && m != w) {  // (On <-> On + Boost; off needs a new swapchain, vk_rfx_stale)
        tell_mode(w), m = atomic_load(&mode);
        LOG("[reflex] %s\n", mode_name(m));
    }
    VkSemaphore s;
    uint64_t value;
    if (!m) { if (rfx) leave(); }
    else if (sleep_ask(&s, &value)) {
        VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &s, .pValues = &value};
        uint64_t t0 = plat_now_ns();
        rq_watch("Reflex's sleep", value);
        VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 100000000ull);  // (longer isn't a sleep any more: the frame goes on)
        rq_watch(NULL, 0);
        uint64_t dt = plat_now_ns() - t0, n = atomic_fetch_add(&n_sleeps, 1) + 1;
        g_blocked_ns += dt;
        atomic_fetch_add(&sleep_ns, dt);
        if (r != VK_SUCCESS && atomic_fetch_add(&n_late, 1) == 0) LOG("[reflex] a sleep didn't end within 100 ms (%d)\n", r);
        static uint64_t next;  // (the counts in the log: after 600 sleeps, then every 5 minutes)
        if (n == 600 || (next && t0 > next)) log_counts(), next = t0 + 300000000000ull;
    }
    uint64_t id = atomic_load(&tick) + 1;
    if (rfx) atomic_store(&begun[id % 16], id);
    atomic_store(&paced[id % 16], cap_waited ? id : 0);
    atomic_store(&tick, id);
    mark(VK_LATENCY_MARKER_SIMULATION_START_NV, id);
}

static void mark_once(VkLatencyMarkerNV m, _Atomic uint64_t *last, uint64_t id) {
    if (atomic_load(last) != id && atomic_exchange(last, id) != id) mark(m, id);
}
void vk_rfx_input(void) {
    static _Atomic uint64_t last;
    if (!atomic_load(&open_)) return;
    uint64_t id = atomic_load(&tick);
    if (atomic_load(&last) != id) atomic_store(&input_at[id % 16], plat_now_ns());
    mark_once(VK_LATENCY_MARKER_INPUT_SAMPLE_NV, &last, id);
}
uint64_t vk_rfx_input_at(uint64_t id) {
    return id && id <= atomic_load(&tick) && id + 16 > atomic_load(&tick) ? atomic_load(&input_at[id % 16]) : 0;
}

uint64_t vk_rfx_frame_id(uint64_t frame) { return atomic_load(&id_of[frame % 16]); }  // (too old: vk_rfx_present_start ignores it)

uint64_t vk_rfx_frame_id_now(void) { return vk_rfx_on() ? vk_rfx_frame_id(vk_frame_counter()) : 0; }

// The first submission after a present is the next one's (the presents are counted on this thread)
void vk_rfx_submitted(void) {
    static uint64_t last = ~0ull;
    uint64_t frame = renderer_present_count(), id = atomic_load(&tick);
    if (frame == last || !counting()) return;
    last = frame;
    atomic_store(&id_of[frame % 16], id);
    atomic_store(&handed, id);
    static _Atomic uint64_t ended;
    mark_once(VK_LATENCY_MARKER_SIMULATION_END_NV, &ended, id);
}
bool vk_rfx_paced(void) {
    static uint64_t last;
    uint64_t id = vk_rfx_frame_id(renderer_present_count());
    if (!(vk_rfx_on() || vk_alag_on()) || id <= last || atomic_load(&paced[id % 16]) != id) return false;
    last = id;
    return true;
}

void vk_rfx_render_start(void) {
    static _Atomic uint64_t last;
    if (atomic_load(&open_)) mark_once(VK_LATENCY_MARKER_RENDERSUBMIT_START_NV, &last, vk_rfx_frame_id(vk_frame_counter()));
}

// An id is marked once: a repeated present (backend_represent), or one of a frame that began before Reflex was on, gets none
static uint64_t presenting;
void vk_rfx_present_start(uint64_t id) {
    static uint64_t last;
    presenting = id > last ? id : 0;
    if (!presenting) return;
    last = id;
    mark(VK_LATENCY_MARKER_RENDERSUBMIT_END_NV, id);
    mark(VK_LATENCY_MARKER_PRESENT_START_NV, id);
}

// The presents of frame generation: the driver is told that the queue carries nothing but presents that aren't the
// game's own steps, and each of them names the game's frame it comes from
void vk_rfx_present_queue(VkQueue q) {
    if (!rev || !notify_oob) return;
    VkOutOfBandQueueTypeInfoNV ti = {.sType = VK_STRUCTURE_TYPE_OUT_OF_BAND_QUEUE_TYPE_INFO_NV, .queueType = VK_OUT_OF_BAND_QUEUE_TYPE_PRESENT_NV};
    notify_oob(q, &ti);
}
void vk_rfx_late_present_start(uint64_t id) { mark(VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_START_NV, id); }
void vk_rfx_late_present_end(uint64_t id) { mark(VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_END_NV, id); }

static void report(void);
void vk_rfx_present_end(uint64_t id) {
    atomic_store(&sleep_due, 0);
    if (presenting && presenting == id) mark(VK_LATENCY_MARKER_PRESENT_END_NV, id);
    if (report_every() > 0) report();
}

// ================================================================== the driver's report (LARECOMP_REFLEX_REPORT)
// Averages over the frames since the last line. "Controller to picture": INPUT_SAMPLE to the GPU done with the frame,
// which leaves out the controller's own delay and the display's.
static int cmp_f(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static void report(void) {  // (the recorder, sc_lock held)
    enum { N = 64, KEEP = 8192 };
    static VkLatencyTimingsFrameReportNV t[N];
    static float lat[KEEP], gap[KEEP];
    static double cpu, after, gpu;
    static uint64_t seen, last_end, from_ns, slept_ns;
    static uint32_t n, ng, calls;
    if (++calls % 16 || !enter()) return;
    for (int i = 0; i < N; i++) t[i] = (VkLatencyTimingsFrameReportNV){.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV};
    VkGetLatencyMarkerInfoNV gi = {.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV, .timingCount = N, .pTimings = t};
    get_timings(g_vk.dev, sc, &gi);
    leave();
    for (uint32_t i = 0; i < gi.timingCount && i < N; i++) {
        const VkLatencyTimingsFrameReportNV *f = &t[i];
        if (f->presentID <= seen || !f->inputSampleTimeUs || !f->presentEndTimeUs || f->gpuRenderEndTimeUs <= f->inputSampleTimeUs) continue;
        seen = f->presentID;
        if (n < KEEP) {
            lat[n++] = (float)(f->gpuRenderEndTimeUs - f->inputSampleTimeUs) / 1000.f;
            cpu += (double)(f->presentStartTimeUs - f->inputSampleTimeUs) / 1000.;
            after += (double)((int64_t)f->gpuRenderEndTimeUs - (int64_t)f->presentEndTimeUs) / 1000.;
            gpu += (double)(f->gpuRenderEndTimeUs - f->gpuRenderStartTimeUs) / 1000.;
        }
        if (last_end && f->gpuRenderEndTimeUs > last_end && ng < KEEP) gap[ng++] = (float)(f->gpuRenderEndTimeUs - last_end) / 1000.f;
        last_end = f->gpuRenderEndTimeUs;
    }
    uint64_t now = plat_now_ns();
    if (!from_ns) from_ns = now;
    if (now - from_ns < (uint64_t)(report_every() * 1e9)) return;
    uint64_t sl = atomic_load(&sleep_ns);
    if (n && ng) {
        double sum = 0, g = 0, g2 = 0;
        for (uint32_t i = 0; i < n; i++) sum += lat[i];
        for (uint32_t i = 0; i < ng; i++) g += gap[i], g2 += (double)gap[i] * gap[i];
        g /= ng, g2 = g2 / ng - g * g;
        qsort(lat, n, sizeof *lat, cmp_f);
        LOG("[reflex] report (%s): %u frames, controller to picture %.2f ms (99 %% under %.2f): %.2f to the present, %.2f after it; "
            "GPU %.2f ms, a frame every %.2f ms +- %.2f, slept %.2f ms a frame\n", mode_name(atomic_load(&mode)), n, sum / n,
            lat[n * 99 / 100], cpu / n, after / n, gpu / n, g, sqrt(g2 > 0 ? g2 : 0), (double)(sl - slept_ns) / 1e6 / n);
    } else LOG("[reflex] report: the driver returned no frame times (%u)\n", gi.timingCount);
    n = ng = 0, cpu = after = gpu = 0, from_ns = now, slept_ns = sl;
}
