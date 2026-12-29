// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <ctype.h>
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef __linux__
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "../../kernel.h"
#include "shaders.h"
#include "vk.h"
#include "record.h"
#include "rscale_limit.h"
#include "vk_fsr2.h"
#include "vk_dlaa.h"
#include "upscale_rules.h"
#include "../output_scale.h"
#include "vk_framegen.h"
#include "vk_reflex.h"
#include "../renderer.h"
#include "../pace.h"
#include "../recolour.h"
#include "../screen_filter.h"
#include "../shader_prep.h"
#include "../../settings.h"

// LARECOMP_SKIP_WHY=1: skipped draws / dispatches per source line, with the stats
static uint32_t skip_why[4096];
#define stat_skipped_here() (stat_skipped++, skip_why[__LINE__ & 4095]++)
static uint64_t stat_vtx_cached, stat_vtx_host, stat_xfb_sessions, stat_xfb_copies;  // vertex stream bytes bound from the vertex cache / from host memory
static uint64_t stat_scene_wait_ns;  // (wait_scene)
static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
// (the guest heap for shaders in chunks: with the heap import below)
static uint32_t gc_shift;
static uint32_t gmem_chunk_shift(void);
static VkDescriptorSetLayout gmem_chunk_layout(void);
static void gc_scan_pointers(const uint32_t *w, uint64_t bytes);
static bool gc_lazy;
static int gc_imported;
static uint64_t gc_imported_bytes, stat_gc_misses;
static uint64_t gmem_heap_size(void);
static void gc_frame(void);
static uint64_t stat_upload_bytes;
static uint64_t prof_cb_reused, prof_cb_copied;  // (VK_PROF) lean constant blocks: copies reused, made (cbuf_lean)
static bool cbuf_lean(void);
static uint64_t prof_prog_memo, prof_pipe_memo, prof_key_draws;  // (VK_PROF) key memo answers (get_program), draws
static bool key_memo_on(void);
static uint64_t prof_sets_reused, prof_sets_new;  // (VK_PROF) set reuse (allocations: record.c RecStats)
static bool set_reuse_on(void);
static uint64_t prof_slot_wait;  // (VK_PROF) sub(): ring slot waits (ns; GPU waits, inside "pre" when begin_pass starts a submission)
static uint64_t prof_hook_draws, prof_hook_known;  // (VK_PROF) draws through the texture hook pass, with a known texture
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;  // the GPU timer's timestamps (3 per ring slot: start, end, window image acquired)
static uint64_t prof_win, prof_span, prof_wframes;  // (profiling) the window image's submissions: GPU ns, frame spans, count
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint64_t submit_draws;  // cum_draws at the last submission (backend_execute_batch)
static bool list_fenced;       // the list being run has a FenceSync: its submission ends with it (backend_execute_batch)
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
// Every call on a command buffer, the descriptor pools and the queue goes through record.c (the recorder thread, or
// at once with it off): this file decides, the recorder calls. submit_seq counts what this thread handed to the
// recorder (what it will have submitted, in this order); rec_submitted() is what the driver has.
#define SUBS VK_SUBS
typedef struct {
    VkCommandBuffer main, upload;       // (allocated once, vk_exec_init: the pool is the recorder's from then on)
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (the GPU timer)
    bool ts_skip;                       // (waits on the window image: not counted, see vk_gpu_total_ns)
    bool ts_win;                        // the window image's submission: a 3rd timestamp after its acquire wait
    uint64_t seq;
    // (its descriptor pools: record.c, per slot)
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last handed to the recorder (= submitted, with the recorder off)
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
static int passes_in_sub;  // render passes in the submission being recorded (LARECOMP_CHUNK_PASSES, begin_pass)

// CPU / GPU overlap (as renderer.m: the Metal backend, metal-overlap). The game's frame loop submits a frame, presents
// it, and at once waits on that frame's fence (every SyncWait is on the newest submission), so it builds frame N+1
// only once the GPU has finished frame N: a frame costs CPU + GPU time in series. Here the wait is taken one frame
// late: SyncWait(a fence of frame N) waits for frame N-1's last submission (its present) and returns. The CPU builds
// frame N+1 while the GPU draws N; at most two frames of GPU work are queued; a fence already complete is never
// waited for. One frame, not one fence: Pokémon Z-A waits on two fences a frame (one mid-frame, one after the
// present), and with the wait one fence late the second waited for the first - the same frame's. That held only while
// the GPU had finished the mid-frame fence by then: one slow frame (a 44 ms hitch) and every frame after waited on
// it, the GPU idling while the CPU built, for good (Steam Deck: 54 -> 31 fps until a restart, 2026-10-29).
// Everything this backend recycles is keyed on the timeline (sub(), vk_transient, the set pools after the slot's
// wait, readbacks and screenshots wait on their own submission), not on the game's fence, so only the game thread's
// wait changes. What the game may touch in that frame while the GPU still reads it: its per-frame vertex /
// index data in the guest heap (bound in place; an engine built to overlap double-buffers it anyway), uniform data is
// copied at translation (guest_copy), GPU results the CPU reads (texture / buffer copies) are flushed synchronously,
// and the storage buffers it rewrites one frame ahead get copies (snap_storage; what both it and the GPU write: mr_scan). The timing counters are read a frame
// before their GPU time is known: in this mode an end counter reports the latest completed frame's GPU span
// (cq_resolve keeps it host side and no longer writes the game's memory late - the game may have reused the slot).
// LARECOMP_GPU_OVERLAP=0: off (the wait on the fence's own submission, as before); =1: on.
#define VK_OVERLAP_DEFAULT 1  // on where the write watch can run (overlap_on: off by itself without page write tracking, but for RADV)
static uint64_t deferred_seq[2];  // (seq_lock) the latest two fences the game waited on, newest first (overlap_defer)
static uint64_t present_seq[2];   // (seq_lock) the game's latest two presents' submissions, newest first: frames' ends
static uint64_t stat_deferred;  // SyncWaits returned without waiting (stats)
static uint64_t stat_snap_bytes, stat_snap_copies;  // storage copies made (snap_storage; stats, per period)
// The overlap needs the storage write watch (snap_storage: the OS's page write tracking), the only thing that catches
// the game rewriting its light lists with the same bytes while the GPU reads them. Where the OS gives no tracking
// (Linux over a userptr or dma-buf heap - AMD, the Steam Deck -, a kernel before 6.7 without PAGEMAP_SCAN, a
// container without userfaultfd, a Windows window reserved without write watch) the overlap turns itself off: the
// full fence wait as before. LARECOMP_GPU_OVERLAP=1 forces it on anyway (the hash probe stands in for the watch then),
// =0 turns it off. But for RADV (AMD on Linux, the Steam Deck): on there with the hash probe. Its heap is never tracked, and
// the overlap is worth a third more frames on a Deck; what the game rewrites in Pokémon Z-A has guards of its own since
// (ind_private.comp, the submit-time snapshots of the indirect records).
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);  // (the page tables below)
static const char *heap_tracking_reason(void);  // (why the heap has no page write tracking, for the log)
static bool overlap_decide(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_GPU_OVERLAP"), *w = getenv("LARECOMP_OVERLAP_WATCH");
        uint32_t g;
        bool tracked = (!w || atoi(w) != 0) && pages_cpu_written(HEAP_BASE, 4096, 0, &g) >= 0;
        int cs = g_settings.gpu_compat[GPU_OVERLAP];  // (F1 > Compatibility)
        if (e) on = atoi(e) != 0;
        else if (cs != GPU_AUTO) on = cs == GPU_ON;
        else if (VK_OVERLAP_DEFAULT && g_vk.props.vendorID == 0x1002 && !g_vk.radv) {
            // AMD's own drivers: off by default - new in v0.1.10 with the dynamic vertex input (device.c), and AMD GPUs lose the device
            // there at the first frames in the world, "read invalid 0xbeefdeadc000" (#39, #54)
            on = 0;
            LOG("[vk] GPU overlap off on this AMD GPU (#39; F1 > Compatibility or LARECOMP_GPU_OVERLAP=1: on)\n");
            return on;
        } else if (VK_OVERLAP_DEFAULT && !tracked && !g_vk.radv) {
            on = 0;
            LOG("[vk] GPU overlap off: no page write tracking on this system (%s); LARECOMP_GPU_OVERLAP=1 forces it on\n",
                w && atoi(w) == 0 ? "LARECOMP_OVERLAP_WATCH=0" : heap_tracking_reason());
            return on;
        } else on = VK_OVERLAP_DEFAULT;
        LOG("[vk] GPU overlap %s (the game's frame fence waited one frame late; LARECOMP_GPU_OVERLAP=%d: %s%s)\n", on ? "on" : "off",
            !on, on ? "off" : "on", on && !tracked ? "; no page write tracking here: the hash probe instead of the write watch" : "");
    }
    return on;
}
static bool overlap_on(void) {
    static int on = -1;
    if (on < 0) gpu_compat_note(GPU_OVERLAP, on = overlap_decide());
    return on;
}
bool vk_overlap_state(void) { return overlap_on(); }  // (device.c vk_device_fault_report)
static bool xm_on(void);
bool vk_xfb_mirror_state(void) { return xm_on(); }  // (device.c vk_device_fault_report)
static _Atomic uint64_t g_last_gpu_frame_ticks;  // (overlap) the latest resolved counter pair's GPU span, in Switch GPU ticks
static const uint64_t *cq_last_out;              // (cq_lock) the counter resolved last and its GPU ticks: a pair may straddle
static uint64_t cq_last_ticks;                   // two submissions
static uint64_t snap_ring_end(void);             // (snap_storage: the copies' ring after the game's heap, for gmem_heap_size)

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    VK_CHECK(vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v));
    return v;
}

// The indirect draws whose parameters the GPU reads in place (draw_indirect), the last IR_N of them - always on, some
// 160 KB: a GPU that never finishes a submission (the 10 s stop, #70 #81 #82 #86 #106) or loses the device shows the
// ones still in flight with their parameters as translated and as they are now, which is what the GPU reads. (256 of
// them didn't reach back to the stuck submission in 3 of #106's 4 logs: 4096, about a frame's.)
#define IR_N 4096  // (a power of two)
static struct { uint64_t seq, pa, vs; uint32_t rec[5]; } ir_ring[IR_N];
static unsigned ir_n;
static void ir_note(uint64_t pa, const uint32_t *p, uint64_t vs) {
    unsigned i = ir_n++ & (IR_N - 1);
    ir_ring[i].seq = submit_seq + 1; ir_ring[i].pa = pa; ir_ring[i].vs = vs;
    memcpy(ir_ring[i].rec, p, sizeof ir_ring[i].rec);
}
// What each of the last submissions held - always on, a few counters: a device lost gave nothing to go on when the GPU
// had no fault report and no indirect draws in flight (#108 #112: "GPU done up to submission 0: 0 of the last 0").
#define SUBR_N 32
typedef struct { uint64_t seq, ms, draws, passes, dispatches, vs, fs, cs; uint32_t w, h, ncolor, color0, depth; } SubRec;
static SubRec subr[SUBR_N], subr_now;
static uint64_t subr_n;
// Every pipeline drawn, in order, with the submission it went into - always on, runs of the same pair counted once:
// a GPU that never finishes a submission (#284: an RTX 5080 on Linux, Snarl in Wild Zone 6) showed only the last pair of
// each submission, not the draw it was stuck on. The pairs of the unfinished ones are logged with the hang; their
// hashes are the shader_seen ones, so the shaders can be found and translated again from the game's own files.
#define PRR_N 4096  // (a power of two)
static struct { uint64_t seq, vs, fs; uint32_t n; } prr[PRR_N];
static unsigned prr_n;
static void prr_note(uint64_t vs, uint64_t fs) {
    uint64_t seq = submit_seq + 1;
    if (prr_n) {
        typeof(prr[0]) *e = &prr[(prr_n - 1) & (PRR_N - 1)];
        if (e->seq == seq && e->vs == vs && e->fs == fs) { e->n++; return; }
    }
    prr[prr_n++ & (PRR_N - 1)] = (typeof(prr[0])){seq, vs, fs, 1};
}
void vk_builds_log(void);
static void lost_report(uint64_t done) {
    static bool once;
    if (once) return;
    once = true;
    LOG("[vk] last submissions (the GPU finished up to %llu):\n", (unsigned long long)done);
    for (uint64_t k = subr_n > SUBR_N ? subr_n - SUBR_N : 0; k < subr_n; k++) {
        const SubRec *e = &subr[k % SUBR_N];
        LOG("[vk]   %llu%s t=%llu ms: %llu draws, %llu passes, %llu dispatches; last vs %llx fs %llx cs %llx; last pass %ux%u, %u colour (format %u), depth %u\n",
            (unsigned long long)e->seq, e->seq > done ? " (unfinished)" : "", (unsigned long long)e->ms, (unsigned long long)e->draws,
            (unsigned long long)e->passes, (unsigned long long)e->dispatches, (unsigned long long)e->vs, (unsigned long long)e->fs,
            (unsigned long long)e->cs, e->w, e->h, e->ncolor, e->color0, e->depth);
    }
    {   // every pipeline the unfinished submissions draw with, in order (runs of one pair as one line)
        unsigned lo = prr_n > PRR_N ? prr_n - PRR_N : 0, shown = 0;
        LOG("[vk] pipelines in the unfinished submissions, in order (submission: vs fs x draws):\n");
        for (unsigned k = lo; k < prr_n && shown < 200; k++) {
            const typeof(prr[0]) *e = &prr[k & (PRR_N - 1)];
            if (e->seq <= done) continue;
            LOG("[vk]   %llu: vs %llx fs %llx x%u\n", (unsigned long long)e->seq, (unsigned long long)e->vs,
                (unsigned long long)e->fs, e->n);
            shown++;
        }
    }
    vk_log_memory("device lost");
    vk_builds_log();
}
static void ir_dump(void) {
    uint64_t done = 0;
    // (not VK_CHECK: the device may be lost - and then the value is UINT64_MAX or garbage: every entry is shown)
    if (vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &done) != VK_SUCCESS || done > submit_seq) done = 0;
    unsigned lo = ir_n > IR_N ? ir_n - IR_N : 0, n = 0;
    for (unsigned k = lo; k < ir_n; k++) n += ir_ring[k & (IR_N - 1)].seq > done;
    lost_report(done);
    LOG("[vk] indirect draws in flight (GPU done up to submission %llu): %u of the last %u\n", (unsigned long long)done, n, ir_n - lo);
    // Shown: the submission the GPU is on, then anything with a count or instances no draw has, or that changed since it
    // was translated, then the last 16
    unsigned shown = 0, seen = 0, oldest = 0;
    for (unsigned k = lo; k < ir_n; k++) {
        const typeof(ir_ring[0]) *e = &ir_ring[k & (IR_N - 1)];
        if (e->seq <= done) continue;
        seen++;
        if (!oldest) oldest = (unsigned)e->seq;
        const uint32_t *q = (const uint32_t *)(uintptr_t)e->pa, *w = e->rec;
        bool odd = q[0] > (1u << 22) || q[1] > (1u << 20) || w[0] > (1u << 22) || w[1] > (1u << 20) || q[0] != w[0] || q[2] != w[2] ||
                   q[3] != w[3] || q[4] != w[4] || q[1] != w[1];
        if (!((unsigned)e->seq == oldest && shown < 64) && !(odd && shown < 128) && seen + 16 <= n) continue;
        shown++;
        LOG("[vk]   submission %llu vs %llx args %llx: recorded %u %u %u %d %u, now %u %u %u %d %u\n", (unsigned long long)e->seq,
            (unsigned long long)e->vs, (unsigned long long)e->pa, w[0], w[1], w[2], (int)w[3], w[4], q[0], q[1], q[2], (int)q[3], q[4]);
    }
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    if (seq > rec_submitted()) {  // not handed to the driver yet: the recorder first (a timeline value can't be waited for sooner)
        pthread_mutex_lock(&seq_lock);
        uint64_t issued = submit_seq;
        pthread_mutex_unlock(&seq_lock);
        if (seq > issued) {  // (not even queued: a caller's mistake - everything queued so far instead, logged)
            static int n;
            if (n++ < 5) LOG("[vk] wait for submission %llu, only %llu queued\n", (unsigned long long)seq, (unsigned long long)issued);
            seq = issued;
            if (!seq) { wait_why = NULL; return; }
        }
        rec_wait_submitted(seq);
    }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    extern void rq_watch(const char *what, uint64_t arg);
    rq_watch("vkWaitSemaphores (GPU submission)", seq);
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    rq_watch(NULL, 0);
    uint64_t waited = SDL_GetTicksNS() - t0;  // (the game thread's fence waits and the render thread's: atomic sums)
    __atomic_fetch_add(&stat_wait_ns, waited, __ATOMIC_RELAXED);
    __atomic_fetch_add(&cum_wait, waited, __ATOMIC_RELAXED);
    wait_account(waited);
    // Callers recycle command buffers and allocations after this returns; a timeout is not completion.
    if (r == VK_TIMEOUT) {
        ir_dump();
        FATAL("[vk] GPU did not finish submission %llu within 10 s; stopping before reusing in-flight resources\n",
              (unsigned long long)seq);
    } else if (r == VK_SUCCESS) cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
    else {
        extern void vk_devlost_dump(void);
        ir_dump();
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

// Pokémon Z-A sizes its dynamic resolution from these counters - and the GPU time they show includes our translation's
// passes, so on any PC it sat at its floor (55-65% of 1080p: pixelated, aliased). Unless the setting dynamic_res =
// game, Z-A's counters show no GPU time (as "frozen"): it renders at full resolution, its frame mode being its own
// (rt_za_frame_cfg). F1 > Dynamic resolution; applies at once.
static int vk_counter_mode(void) {
    static bool env;
    if (counter_mode < 0) {
        const char *e = ENV("LARECOMP_VK_COUNTER");
        env = e != NULL;
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    extern bool g_za_frame_hook;
    if (!env && g_za_frame_hook && !g_settings.game_drs) return 1;
    return counter_mode;
}

// ---- frame pacing (runtime/nvn/pace.c): the game's 30 fps mode when frames don't fit 60, through these counters
static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = ENV("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            if (overlap_on()) {
                // kept host side: the pair's span becomes the next end counter's reading (the game has read this pair
                // already - its fence wait returned a frame early - and may have reused the slot for the next frame)
                if (cq_last_out && q->out[k] - cq_last_out == 2 && gpu >= cq_last_ticks && gpu - cq_last_ticks < 614400000ull)
                    atomic_store(&g_last_gpu_frame_ticks, gpu - cq_last_ticks);  // (an end counter 16 bytes after its start; under a second)
                cq_last_out = q->out[k], cq_last_ticks = gpu;
            } else {
                q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], gpu);
            }
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done, in submission order
    pthread_mutex_lock(&cq_lock);
    for (;;) {
        int best = -1;
        for (int i = 0; i < SUBS; i++)
            if (cq[i].n && cq[i].seq <= done && (best < 0 || cq[i].seq < cq[best].seq)) best = i;
        if (best < 0) break;
        cq_resolve(best);
    }
    pthread_mutex_unlock(&cq_lock);
}

// ---- GPU timer (dynamic resolution, runtime/nvn/output_scale.c; and LARECOMP_VK_PROF's "gpu"): a timestamp at the
// start and the end of each submission's main command buffer, read when its ring slot comes round again (so a few
// submissions late; the controller averages half a second). Submissions overlap a little (the next one's commands
// may start before the previous one's end): their union is counted, the time the GPU was busy.
// The window image's submission (device.c: the game's image drawn into the window - FSR / scaling - and the menu) waits
// for the image, which can be a vsync's wait, so its start timestamp isn't its work's: it has a 3rd timestamp, written
// after the barrier that waits for the image (vk_gpu_timer_window_start), and its time is counted from there - in a
// total of its own (vk_gpu_split_ns): device.c adds it to what dynamic resolution sees unless
// LARECOMP_DYNRES_COUNT_PRESENT=0. Also per frame: the span from the GPU starting the frame's first game submission
// to the end of its window submission; span - game - window = the GPU idle / doing work no timestamp covers
// (uploads ahead of a submission's main command buffer, waiting for the window image).
static uint64_t gpu_total_ns, gpu_last_end;  // ns counted; (ticks) the latest submission end seen
static uint64_t gpu_win_ns, gpu_span_ns, gpu_frames, span_from;  // window submissions: ns, frame spans' ns, count; (ticks)
static bool gpu_timer_on;

static void gpu_timer_add(const uint64_t *t, bool skip, bool win) {
    double per = g_vk.props.limits.timestampPeriod;
    uint64_t t0 = t[0], t1 = t[1], tw = win ? t[2] : 0;
    if (g_vk.ts_bits < 64) { uint64_t m = (1ull << g_vk.ts_bits) - 1; t0 &= m, t1 &= m, tw &= m; }
    if (t1 < t0 || (t1 - t0) * per > 1e9) { span_from = 0; return; }  // (wrapped, or nonsense)
    if (gpu_last_end > t0 && (gpu_last_end - t0) * per > 1e9) gpu_last_end = 0;  // (the counter wrapped)
    if (span_from > t1 || (span_from && (t1 - span_from) * per > 1e9)) span_from = 0;
    uint64_t prev_end = gpu_last_end;
    uint64_t from = t0 > gpu_last_end ? t0 : gpu_last_end;
    if (t1 > gpu_last_end) gpu_last_end = t1;
    if (win) {  // from after the image was acquired (and the work before it ended), to the end
        if (tw >= t0 && tw <= t1) {
            uint64_t wf = tw > prev_end ? tw : prev_end;
            if (t1 > wf) {
                uint64_t ns = (uint64_t)((double)(t1 - wf) * per);
                __atomic_add_fetch(&gpu_win_ns, ns, __ATOMIC_RELAXED);
                if (prof) prof_win += ns;
            }
        }
        if (span_from && t1 > span_from) {
            uint64_t ns = (uint64_t)((double)(t1 - span_from) * per);
            __atomic_add_fetch(&gpu_span_ns, ns, __ATOMIC_RELAXED);
            __atomic_add_fetch(&gpu_frames, 1, __ATOMIC_RELAXED);
            if (prof) prof_span += ns, prof_wframes++;
        }
        span_from = 0;
        return;
    }
    if (!span_from && !skip) span_from = from;  // the frame's first game submission (from where the GPU got to it)
    if (skip || t1 <= from) return;
    uint64_t ns = (uint64_t)((double)(t1 - from) * per);
    __atomic_add_fetch(&gpu_total_ns, ns, __ATOMIC_RELAXED);
    if (prof) prof_gpu += ns;
}

// GPU time of all counted submissions so far (ns); -1: no GPU timer on this device
int64_t vk_gpu_total_ns(void) { return gpu_timer_on ? (int64_t)__atomic_load_n(&gpu_total_ns, __ATOMIC_RELAXED) : -1; }
// (cumulative) out: game submissions' GPU ns, window submissions' GPU ns, frame spans' ns, frames with a span.
// false: no GPU timer.
bool vk_gpu_split_ns(uint64_t out[4]) {
    if (!gpu_timer_on) return false;
    out[0] = __atomic_load_n(&gpu_total_ns, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&gpu_win_ns, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&gpu_span_ns, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&gpu_frames, __ATOMIC_RELAXED);
    return true;
}
// Frame pacing (pace.c): GPU time so far, the game's submissions and the window image's; -1: no GPU timer.
int64_t pace_gpu_ns(void) {
    uint64_t t[4];
    return vk_gpu_split_ns(t) ? (int64_t)(t[0] + t[1]) : -1;
}
uint64_t vk_cum_wait_ns(void) { return __atomic_load_n(&cum_wait, __ATOMIC_RELAXED); }  // (all vk_wait_seq waits so far)

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        uint64_t tw = prof ? SDL_GetTicksNS() : 0;
        vk_wait_seq(s->seq);
        if (prof) prof_slot_wait += SDL_GetTicksNS() - tw;
        cq_resolve_done(s->seq);
        if (s->ts) {  // GPU time of that submission
            uint64_t t[3];
            uint32_t nq = s->ts_win ? 3 : 2;
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 3, nq, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                gpu_timer_add(t, s->ts_skip, s->ts_win);
            s->ts = s->ts_skip = s->ts_win = false;
        }
        rec_reset_pools(cur_sub);  // (its sets went with the submission; the recorder resets in order)
        pthread_mutex_lock(&seq_lock);
        s->main_begun = s->upload_begun = false;
        s->seq = submit_seq + 1;
        pthread_mutex_unlock(&seq_lock);
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    rec_BeginCommandBuffer(*cb);
    pthread_mutex_lock(&seq_lock);
    *begun = true;
    pthread_mutex_unlock(&seq_lock);
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
static void ia_refresh(VkCommandBuffer cb);  // (the GPU-filled indirect parameters' private records, below)
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) rec_CmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof_qp) {
            rec_CmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 3, 3);
            rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 3);
            s->ts = true;
        }
        ia_refresh(s->main);  // (the CPU's parameter writes before this submission; under the overlap only)
    }
    return s->main;
}

// (device.c vk_frame_begin) the window image's submission: its work starts here, after the barrier that waits for the
// image (ALL_COMMANDS: after it, so not while the GPU waits for the image)
void vk_gpu_timer_window_start(void) {
    Sub *s = sub();
    if (!s->ts || s->ts_win) return;
    rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 3 + 2);
    s->ts_win = true;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
    }
    return s->upload;
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);
static void xm_copy_back(VkCommandBuffer cb);
static void gmir_upload(void);              // (the guest window's copy in video memory, below)
static void gmir_copy_back(VkCommandBuffer cb);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
// LARECOMP_GPU_WRITES=1: the guest memory each GPU operation may write (a compute dispatch's storage buffers, a
// storing dispatch's copy back, transform feedback buffers, buffer copies, counters), the last GW_N of them, so a block
// found overwritten (ind_args_bad / ib_overrun: indirect parameters holding other data, #70 #81 #82 #86) is logged with
// the operations that wrote over it in the frames before ("[gpuw]", 6 at most). On by default on AMD: #340 #345 #347
// (and the RX 550s' #210 #336 #339) - without the overlap there, blocks the GPU reads in place hold floats for counts
// minutes in (seconds on an RX 550), the GPU is on them 7-10 s and the game stops on its fence; none of it shows on
// NVIDIA with AMD's paths forced, so the next such log names the writer. A ring of 16k entries, a few hundred notes a
// frame. =0: off.
#define GW_N 16384  // (a power of two)
static struct { uint64_t lo, hi, frame, prog; const char *what; } gw_ring[GW_N];
static unsigned gw_n;
static int gw_on = -1;
static void gw_note(const char *what, uint64_t lo, uint64_t size, uint64_t prog) {
    if (gw_on < 0) {
        gw_on = ENV("LARECOMP_GPU_WRITES") ? atoi(ENV("LARECOMP_GPU_WRITES")) != 0 : g_vk.props.vendorID == 0x1002;
        if (gw_on) LOG("[vk] GPU write report on: an overwritten indirect block names its writers ([gpuw]; LARECOMP_GPU_WRITES=0: off)\n");
    }
    if (!gw_on || !lo || !size) return;
    extern uint64_t renderer_exec_frame(void);
    unsigned i = gw_n++ & (GW_N - 1);
    gw_ring[i].lo = lo; gw_ring[i].hi = lo + size; gw_ring[i].frame = renderer_exec_frame(); gw_ring[i].prog = prog; gw_ring[i].what = what;
}
static void gw_explain(uint64_t pa) {
    static int n;
    if (gw_on < 0) gw_note("", 0, 0, 0);  // (decides gw_on)
    if (gw_on <= 0 || n >= 6) return;
    n++;
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame(), plo = pa & ~0xFFFull;
    LOG("[gpuw] frame %llu: block %llx overwritten; GPU writes over its page %llx in the last 8 frames:\n", (unsigned long long)f,
        (unsigned long long)pa, (unsigned long long)plo);
    unsigned lo = gw_n > GW_N ? gw_n - GW_N : 0, shown = 0;
    for (unsigned k = lo; k < gw_n && shown < 40; k++) {
        const typeof(gw_ring[0]) *e = &gw_ring[k & (GW_N - 1)];
        if (e->hi <= plo || e->lo >= plo + 0x1000 || e->frame + 8 < f) continue;
        shown++;
        LOG("[gpuw]   frame %llu %s %llx+%llx (program %llx)%s\n", (unsigned long long)e->frame, e->what, (unsigned long long)e->lo,
            (unsigned long long)(e->hi - e->lo), (unsigned long long)e->prog, e->lo <= pa && pa < e->hi ? " <- covers the block" : "");
    }
    if (!shown) LOG("[gpuw]   none: the CPU wrote it\n");
    const uint32_t *w = (const uint32_t *)(uintptr_t)(pa & ~0x3Full);
    LOG("[gpuw]   memory %llx:", (unsigned long long)(uintptr_t)w);
    for (int i = 0; i < 48; i++) LOG(" %u", w[i]);
    LOG("\n");
}

static char gp_label[512][200];
static uint32_t gp_draws[512];
static uint64_t gp_cs[512];  // (a dispatch's row: its shader's content hash - the compute sweep)
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
#define DL_N 4096  // (a power of two)
static char dl_ring[DL_N][128];
static uint64_t dl_args[DL_N];
static uint32_t dl_snap[DL_N][5];  // (those parameters when the draw was recorded)  // a GPU indirect draw's parameters (guest = host address): read back in the dump
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = ENV("LARECOMP_VK_DEVLOST_TRACE") ? atoi(ENV("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    dl_args[dl_n & (DL_N - 1)] = 0;
    vsnprintf(dl_ring[dl_n++ & (DL_N - 1)], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    uint64_t done = 0;  // (the recorder's path comes here without ir_dump)
    if (vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &done) != VK_SUCCESS || done > submit_seq) done = 0;
    lost_report(done);
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) {
        const uint32_t *q = (const uint32_t *)(uintptr_t)dl_args[i & (DL_N - 1)];
        if (q) LOG("[vk]   %s (args now: %u %u %u %d %u)\n", dl_ring[i & (DL_N - 1)], q[0], q[1], q[2], (int)q[3], q[4]);
        else LOG("[vk]   %s\n", dl_ring[i & (DL_N - 1)]);
    }
    // VK_NV_device_diagnostic_checkpoints: the last draw / dispatch each pipeline stage reached
    extern uint32_t vk_checkpoints(uint64_t *mark, uint32_t *stage, uint32_t max);
    uint64_t mark[16];
    uint32_t stage[16], n = vk_checkpoints(mark, stage, 16);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t m = mark[i];
        LOG("[vk] checkpoint stage %#x: #%llu %s\n", stage[i], (unsigned long long)m,
            m && m <= dl_n && dl_n - m < DL_N ? dl_ring[(m - 1) & (DL_N - 1)] : "(out of the trace)");
    }
    // the operations from the oldest checkpoint on (in flight when the GPU stopped), with indirect parameters
    uint64_t lo = ~0ull;
    for (uint32_t i = 0; i < n; i++) if (mark[i] && mark[i] < lo) lo = mark[i];
    if (lo != ~0ull && dl_n - lo < DL_N)
        for (uint64_t m = lo; m <= dl_n && m < lo + 48; m++) {
            const uint32_t *q = (const uint32_t *)(uintptr_t)dl_args[(m - 1) & (DL_N - 1)];
            const uint32_t *w = dl_snap[(m - 1) & (DL_N - 1)];
            if (q) LOG("[vk]   #%llu %s (args %llx now: %u %u %u %d %u, recorded: %u %u %u %d %u)\n", (unsigned long long)m,
                       dl_ring[(m - 1) & (DL_N - 1)], (unsigned long long)(uintptr_t)q, q[0], q[1], q[2], (int)q[3], q[4],
                       w[0], w[1], w[2], (int)w[3], w[4]);
            else LOG("[vk]   #%llu %s\n", (unsigned long long)m, dl_ring[(m - 1) & (DL_N - 1)]);
        }
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= 511) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 512};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) rec_CmdResetQueryPool(cb, gp_qp, 0, 512);
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_cs[gp_n] = 0;
    gp_n++;
}
void vk_gpuprof_mark(VkCommandBuffer cb, const char *what) { gp_mark(cb, "%s", what); }  // (device.c)
// (a row inside a command buffer its caller records itself, not the recorder's: fsr3.cpp's passes)
void vk_gpuprof_mark_direct(VkCommandBuffer cb, const char *what) {
    if (!g_gpuprof_frame || !gp_qp || !gp_n || gp_n >= 511) return;
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    snprintf(gp_label[gp_n], sizeof gp_label[0], "%s", what);
    gp_draws[gp_n] = 0, gp_cs[gp_n] = 0, gp_n++;
}
bool vk_fsr_fp16(void) { return g_vk.fp16; }
// (the compute sweep, below with the compute programs: #315)
static int csw_state, csw_variant, csw_samples;  // (csw_samples: the variant's profiled frames so far)
static bool gp_sweep;
static bool csw_tick(void);
static void csw_start(const double *ms, const uint64_t *cs, int n);
static void csw_measured(const double *ms, const uint64_t *cs, int n);
// A slow frame the GPU held up (slowframe.c asks): the frame after it is profiled as LARECOMP_GPUPROF_AT does, and only
// its heaviest rows go to the log - which pass / dispatch / shader costs the time, on GPUs we can't test here (#299:
// RX 6700 XT on Linux at 17 fps, #315: RX 580, one view at 18 fps even at 25% resolution). At most 3 a session, a minute
// apart; one frame waits for its timestamps (a hitch of one frame). LARECOMP_GPUPROF_AUTO=0: off.
static int gp_auto_want, gp_auto_n;
static bool gp_auto;
static uint64_t gp_auto_last;
void vk_gpuprof_request(void) {
    static int off = -1;
    if (off < 0) off = ENV("LARECOMP_GPUPROF_AUTO") && !atoi(ENV("LARECOMP_GPUPROF_AUTO"));
    uint64_t now = plat_now_ns();
    if (off || gp_auto_n >= 3 || (gp_auto_last && now - gp_auto_last < 60000000000ull)) return;
    gp_auto_last = now, gp_auto_n++;
    __atomic_store_n(&gp_auto_want, 1, __ATOMIC_RELEASE);
}
bool vk_gpuprof_take_request(void) {  // (device.c, at a frame's start)
    if (csw_tick()) { gp_auto = true; return true; }
    if (!__atomic_exchange_n(&gp_auto_want, 0, __ATOMIC_ACQ_REL)) return false;
    gp_auto = true;
    return true;
}
static int gp_cmp_ms(const void *a, const void *b) {
    double x = ((const double *)a)[0], y = ((const double *)b)[0];
    return x < y ? 1 : x > y ? -1 : 0;
}
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) { gp_auto = false; return; }
    renderer_flush();
    uint64_t t[512];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        if (!gp_auto && ENV("LARECOMP_CS_SWEEP")) {  // (a frame of LARECOMP_GPUPROF_AT starts the compute sweep too)
            static double rms[512];
            for (int i = 0; i + 1 < gp_n; i++) rms[i] = (t[i + 1] - t[i]) * per;
            csw_start(rms, gp_cs, gp_n - 1);
        }
        if (gp_auto) {  // (the heaviest rows, heaviest first)
            static double rows[512][2], rms[512];
            static uint64_t rcs[512];
            int n = 0;
            for (int i = 0; i + 1 < gp_n; i++) rows[n][0] = rms[n] = (t[i + 1] - t[i]) * per, rcs[n] = gp_cs[i], rows[n][1] = i, n++;
            if (gp_sweep) {  // (the compute sweep's frame: its numbers only)
                LOG("[cs-sweep] variant %d, frame %d: GPU %.2f ms\n", csw_variant, csw_samples + 1, total);
                csw_measured(rms, rcs, n);
                gp_sweep = gp_auto = false;
                gp_n = 0;
                return;
            }
            csw_start(rms, rcs, n);
            qsort(rows, (size_t)n, sizeof rows[0], gp_cmp_ms);
            LOG("[gpuprof] slow frame: GPU %.2f ms in %d rows; the heaviest (LARECOMP_GPUPROF_AUTO=0: off)\n", total, n);
            for (int k = 0; k < n && k < 12; k++) {
                int i = (int)rows[k][1];
                LOG("[gpuprof] %6.3f ms %5.1f%%  %s", rows[k][0], 100 * rows[k][0] / (total > 0 ? total : 1), gp_label[i]);
                if (gp_draws[i]) LOG(", %u draws", gp_draws[i]);
                LOG("\n");
            }
            gp_auto = false;
            gp_n = 0;
            return;
        }
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    gp_auto = false;
    gp_n = 0;
}

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    vk_tex_unpack_finish();  // (the upload copies recorded so far read what it writes)
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    if (s->main_begun) xm_copy_back(s->main);  // (transform feedback output, to the heap)
    if (s->main_begun) gmir_copy_back(s->main);  // (the copy in video memory: the GPU's writes, to guest memory)
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    gmir_upload();  // (... and the CPU's, into it: first in the submission, before vc_flush's copies read it)
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        rec_EndCommandBuffer(s->upload);
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    s->ts_skip = wait != VK_NULL_HANDLE;
    if (s->ts_win && !s->ts_skip) s->ts_win = false;  // (not the window image's after all: counted as game work)
    if (s->ts) rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 3 + 1);
    if (g_gpuprof_frame) gp_mark(s->main, "(between submissions: the GPU waits for the next one)");
    rec_EndCommandBuffer(s->main);
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    dl_note("submit %llu", (unsigned long long)submit_seq + 1);
    subr_now.seq = submit_seq + 1, subr_now.ms = SDL_GetTicksNS() / 1000000;
    subr[subr_n % SUBR_N] = subr_now;
    subr_n++;
    subr_now.draws = subr_now.passes = subr_now.dispatches = 0;
    {   // (test) LARECOMP_TEST_LOST_REPORT=<submission>: what a device lost logs, without one
        static long at = -2;
        if (at == -2) at = ENV("LARECOMP_TEST_LOST_REPORT") ? atol(ENV("LARECOMP_TEST_LOST_REPORT")) : -1;
        if (at > 0 && (long)subr_now.seq == at) { uint64_t d = 0; vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &d); lost_report(d); }
    }
    rec_QueueSubmit2(&si, submit_seq + 1);  // (the recorder: in order with the commands; its vkQueueSubmit2 time is in RecStats)
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    cur_sub = (cur_sub + 1) % SUBS;
    pthread_mutex_unlock(&seq_lock);
    passes_in_sub = 0;
    stat_flushes++;
    cum_submits++;
    submit_draws = cum_draws;
    ring_retire();
    vk_collect_dead();
    if (signal) gc_frame();  // (a present: once a frame)
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

// (overlap_defer) The game's frame was just presented (device.c, at the end of its present item): the latest
// submission is a frame's end. Once per game frame, at the item's end: the fence the game places right after
// presenting resolves to the present item's last submission.
void vk_overlap_frame_end(void) {
    pthread_mutex_lock(&seq_lock);
    present_seq[1] = present_seq[0], present_seq[0] = submit_seq;
    pthread_mutex_unlock(&seq_lock);
}

static void overlap_clear(void) {  // (a full wait was made: everything queued so far is done)
    pthread_mutex_lock(&seq_lock);
    deferred_seq[0] = deferred_seq[1] = 0;
    pthread_mutex_unlock(&seq_lock);
}

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
    overlap_clear();
}

// The latest submission the driver has (rqueue.h): with the recorder, behind renderer_issued_seq until it catches up.
uint64_t renderer_submit_seq(void) { return rec_submitted(); }

// The latest submission this backend queued (rqueue.c: an item's work ends with it; renderer_wait_seq waits for the
// recorder to hand it to the driver, then for the GPU)
uint64_t renderer_issued_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    return s;
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
    overlap_clear();
}

// (overlap) The game's SyncWait on submission seq: done is the latest complete submission, pres the latest two presents'
// submissions (newest first: the frames' ends), *hist the latest two fences waited on (newest first). Returns the
// submission to wait for now (0: none); updates *hist. A fence of the newest presented frame or later waits for the
// frame before its own - the newest present older than it - never for a fence of its own frame; and for the fence two
// waits back, which bounds the queue where nothing presents (loading). A fence of an earlier frame, or the same
// fence again: a real wait on it. A complete submission is never waited for. (tools/test_vulkan_overlap.py)
static uint64_t overlap_defer(uint64_t seq, uint64_t done, const uint64_t pres[2], uint64_t hist[2]) {
    uint64_t w;
    if (seq <= pres[1] || seq == hist[0]) w = seq;
    else {
        w = seq <= pres[0] ? pres[1] : pres[0];  // (seq up to the newest present: the game waits after presenting)
        if (hist[1] > w && hist[1] < seq) w = hist[1];
    }
    if (seq > hist[0]) hist[1] = hist[0], hist[0] = seq;
    return w > done ? w : 0;
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    Sub *s = &subs[cur_sub];
    // A reused slot still has its old begun flags until sub() prepares it. An empty queue fence must refer to
    // the last submission, not a future value that submit's empty-work fast path will never signal.
    bool pending = s->seq == submit_seq + 1 && (s->main_begun || s->upload_begun);
    uint64_t q = submit_seq + (pending ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

// (overlap) The submission of the latest storing dispatch's copy back (gfast_finish). The game's next frame doesn't start
// before it ran. The game resets a counter of the culling compute's list in the buffer that copy back writes (bdb60e5,
// #82), and gfast_merge.comp can only tell a CPU write by its value: a reset to the value the dispatch started from
// (0 over 0) looks untouched, the dispatch's count goes back in, and the list can grow over the indirect parameters in
// the same buffer: a frame of bad draws, then the GPU stops (#106 #70 #81 #86). Not reproduced here, so that last step is
// unproven; the race itself is real and goes with GPU load: a copy back was pending at 2130 of 5700 fence waits at 35
// fps, 6 of 9000 at 60 (LARECOMP_LOG_STORE_WAIT=1), and those reports run mostly under 60. The Switch has no such
// window: its fence isn't taken late. No cost measured at 38 fps. LARECOMP_GPU_STORE_WAIT=0: off.
static _Atomic uint64_t store_seq;

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    if (seq > s) seq = s;  // not queued yet (other thread): everything queued so far (vk_wait_seq: the recorder, then the GPU)
    if (overlap_on()) {  // (see deferred_seq) wait for the frame before this fence's, defer the rest
        uint64_t done = vk_completed_seq();  // (the timeline's value: a submission the recorder hasn't made yet isn't done)
        pthread_mutex_lock(&seq_lock);
        uint64_t w = overlap_defer(seq, done, present_seq, deferred_seq);
        pthread_mutex_unlock(&seq_lock);
        static int store_wait = -1;
        if (store_wait < 0) store_wait = !ENV("LARECOMP_GPU_STORE_WAIT") || atoi(ENV("LARECOMP_GPU_STORE_WAIT")) != 0;
        uint64_t sw = store_wait ? atomic_load(&store_seq) : 0;
        if (sw > seq) sw = seq;  // (a dispatch of a frame after the one waited for)
        {   // (debug) LARECOMP_LOG_STORE_WAIT=1: how often a frame would have started ahead of a copy back
            static long calls, ahead, longer;
            static int lg = -1;
            if (lg < 0) lg = ENV("LARECOMP_LOG_STORE_WAIT") ? 1 : 0;
            if (lg) {
                calls++;
                ahead += sw > done;
                longer += sw > done && sw > w;
                if (calls % 300 == 0) LOG("[storewait] %ld fence waits: copy back still pending at %ld, the wait made longer at %ld\n", calls, ahead, longer);
            }
        }
        if (sw > done && sw > w) w = sw;
        if (!w) {
            __atomic_fetch_add(&stat_deferred, 1, __ATOMIC_RELAXED);  // (the game thread; stats read on the render thread)
            wait_why = NULL;
            cq_resolve_done(done);  // (the game reads its timing counters now: what is complete so far)
            return;
        }
        seq = w;
    }
    vk_wait_seq(seq);
}

// A descriptor set for the pending submission (record.c: the slot's pools, allocated in batches per layout). With
// the recorder on it is a stand-in, to be written and bound through rec_* only, and only for this submission.
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    sub();
    return rec_alloc_set(cur_sub, layout);
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed. Without resizable BAR the device-local host-visible memory is a
// small window (256 MB on a GTX 1060): once it's full, later chunks go to system memory (issue #45: it stopped the
// game with "out of device memory").
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    static bool sysmem;  // (the device-local window ran out: system memory from then on)
    // Without resizable BAR the device-local host-visible window is ~256 MB, shared with other programs and the driver:
    // two 64 MB chunks took 128 of its 132 MB in use while its budget fell to 81 MB (RTX 3080 Ti), and a GTX 1060 ran
    // out (issue #45). A chunk goes there only while the window's use stays under half its budget; past that, system
    // memory (~1 ms more GPU time a frame on a 3080 Ti at 1x). The first chunks, which most frames use, stay fast.
    // With resizable BAR the "window" is all of the video memory, textures included: there only its last 512 MB are kept
    // free (half the budget sent an 8 GB card's chunks to system memory with 3 GB and more unused).
    // LARECOMP_VK_RING_BAR=1: no budget check.
    bool spill = false;
    if (!sysmem && !getenv("LARECOMP_VK_RING_BAR")) {
        uint32_t type;
        if (vmaFindMemoryTypeIndexForBufferInfo(g_vk.vma, &bi, &ai, &type) == VK_SUCCESS) {
            const VkPhysicalDeviceMemoryProperties *mp;
            vmaGetMemoryProperties(g_vk.vma, &mp);
            uint32_t heap = mp->memoryTypes[type].heapIndex;
            VmaBudget bud[VK_MAX_MEMORY_HEAPS];
            vmaGetHeapBudgets(g_vk.vma, bud);
            spill = (mp->memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                    bud[heap].usage + size > (bud[heap].budget > (1024ull << 20) ? bud[heap].budget - (512ull << 20) : bud[heap].budget / 2);
            static bool logged;
            if (spill && !logged) {
                logged = true;
                LOG("[vk] transient ring: device-local window %llu of %llu MB budget in use: new chunks in system memory\n",
                    (unsigned long long)(bud[heap].usage >> 20), (unsigned long long)(bud[heap].budget >> 20));
            }
        }
    }
    if (sysmem || spill || getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VkResult r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    bool moved = false;
    // (a driver may report the full window as out of host memory too; if memory is really gone, the retry fails as well)
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) && ai.usage != VMA_MEMORY_USAGE_AUTO_PREFER_HOST) {
        LOG("[vk] transient ring: device-local memory full after %d chunks, system memory from now on\n", nchunks);
        vk_log_memory("ring chunk failed");
        sysmem = moved = true;
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    }
    if (r != VK_SUCCESS) {  // (system memory too: vk_transient waits for a chunk to come free instead - issue #45)
        LOG("[vk] transient ring: no memory for chunk %d (%llu MB, error %d)\n", nchunks, (unsigned long long)(size >> 20), r);
        vk_log_memory("ring chunk failed");
        return -1;
    }
    c->ptr = info.pMappedData;
    c->size = size;
    static bool spilled;  // (the first chunk in system memory: logged too)
    if (!nchunks || moved || (spill && !spilled)) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        if (spill) spilled = true;
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

// (planar reflections) while their draws wait to be drawn again, the chunks used since the first (seq >= ring_pin)
// aren't recycled, though the submissions that used them finished; ring_unpin: they now wait for the next submission.
// ring_lost: no memory for another chunk (vk_transient) took the pin away, so that frame has no reflection
static uint64_t ring_pin;
static bool ring_lost;
static void ring_unpin(void) {
    if (!ring_pin) return;
    for (int i = 0; i < nchunks; i++) if (chunks[i].seq >= ring_pin) chunks[i].seq = vk_pending_seq();
    ring_pin = 0;
}
// (per-object motion vectors, objmv_capture / objmv_replay) the same, a pin of their own: their draws are drawn again
// later than the planar reflections' (at the temporal anti-aliasing's motion pass)
static uint64_t mv_pin, mv_pin_frame;  // (the first one kept; the frame its draws are of)
static bool mv_lost;
static void mv_unpin(void) {
    if (!mv_pin) return;
    for (int i = 0; i < nchunks; i++) if (chunks[i].seq >= mv_pin) chunks[i].seq = vk_pending_seq();
    mv_pin = 0;
}

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    // (a few frames later those draws are never drawn again. Usually the next capture sees to that, but there is none once the
    // motion vectors were turned off: then no chunk from the pin on was ever used again, and new ones filled the memory)
    extern uint64_t renderer_exec_frame(void);
    if (mv_pin && renderer_exec_frame() > mv_pin_frame + 3) mv_unpin();
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && !(ring_pin && chunks[i].seq >= ring_pin) && !(mv_pin && chunks[i].seq >= mv_pin) && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    if (pick < 0) {  // no memory for another chunk (a GTX 1060 with 6 GB: issue #45): wait for the work already submitted,
        // which frees the chunks only it used, and take one of those (the recording in progress keeps its own)
        if (ring_pin) ring_pin = 0, ring_lost = true;
        if (mv_pin) mv_pin = 0, mv_lost = true;
        vk_wait_seq(submit_seq);
        done = vk_completed_seq();
        for (int i = 0; i < nchunks; i++)
            if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
        if (pick < 0) FATAL("the graphics card ran out of memory for uploads (%llu MB needed, %d chunks in use)\n",
                            (unsigned long long)(size >> 20), nchunks);
        static int nlog;
        if (nlog++ < 5) LOG("[vk] transient ring: reused chunk %d after waiting for the GPU\n", pick);
    }
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_SLOTS };  // (the driver constants: cbuf_info)
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; uint64_t scanned; } gcopy[GCOPY_TAB];  // (scanned: heap size then, 0 not)
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; }
// scan: (lazy heap chunks, a uniform buffer of a shader with global memory) the range is also scanned for heap
// pointers (gc_scan_pointers), once per shared copy: its contents can't change while the copy is shared (again if the
// heap grew since: pointers past its end were passed over).
static bool gc_scan_needed(void);
static uint64_t prof_scan_calls, prof_scan_bytes, prof_scan_skipped;  // (VK_PROF, lazy chunks) pointer scans
static VkSpan guest_copy_ex(uint64_t addr, uint64_t size, bool scan) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    bool hit = gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size;
    uint64_t heap = 0;
    if (scan) {
        heap = gmem_heap_size();
        if ((!hit || gcopy[slot].scanned != heap) && gc_scan_needed()) gc_scan_pointers((const uint32_t *)(uintptr_t)addr, size);
        else prof_scan_skipped++;
    }
    if (hit) {
        if (scan) gcopy[slot].scanned = heap;
        return gcopy[slot].span;
    }
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s; gcopy[slot].scanned = heap;
    return s;
}
static VkSpan guest_copy(uint64_t addr, uint64_t size) { return guest_copy_ex(addr, size, false); }

static bool ib_guard_on(void) {  // (LARECOMP_IB_GUARD=0: draws with parameters no draw can have go through)
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_IB_GUARD") || atoi(ENV("LARECOMP_IB_GUARD")) != 0;
    return on;
}

// ================================================================== worker threads (shader / pipeline builds)
#include "build_threads.h"
#include "shader_slots.h"

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;  // &comp, or NULL with no stage bound
    NvnProgram comp;      // the bound stages: BindProgram(program, stages) replaces just those
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint8_t depth_clamp;  // nvnCommandBufferSetDepthClamp
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

// (the slow-frame log, slowframe.h; the game thread) running totals this file keeps anyway
void renderer_slow_counters(uint64_t *submits, uint64_t *gpu_wait_ns, uint64_t *imports) {
    *submits = __atomic_load_n(&cum_submits, __ATOMIC_RELAXED);
    *gpu_wait_ns = __atomic_load_n(&cum_wait, __ATOMIC_RELAXED);
    *imports = (uint64_t)__atomic_load_n(&gc_imported, __ATOMIC_RELAXED);
}

// LARECOMP_LOG_SKIPS=1: the skipped draws and dispatches of each stats interval by reason, and the top offenders
// (shader code addresses and content hashes, as in "[shader] slow build" / shader_variants.txt, and how long they
// have been skipped without a break). "building" for tens of seconds is a build that never finishes.
enum { SK_NO_PROGRAM, SK_NO_STAGES, SK_PROG_BUILDING, SK_PROG_FAILED, SK_PIPE_BUILDING, SK_PIPE_FAILED, SK_CS_BUILDING,
       SK_CS_FAILED, SK_TOPOLOGY, SK_DEBUG_SKIP, SK_HIDDEN, SK_N };
static const char *const skip_names[SK_N] = {
    "no program", "program missing a stage", "program building", "program failed", "pipeline building", "pipeline failed",
    "compute building", "compute failed", "topology", "debug skip list", "hidden on purpose"};
static int log_skips = -1;  // (-1: not read yet: the first skip reads it)
static uint64_t skip_n[SK_N];
#define SKIP_TOP 32
static struct { int why; uint64_t a, b, ha, hb, n, first_ns; } skip_top[SKIP_TOP];
static int skip_ntop;
static void skip_note(int why, bool compute) {
    if (log_skips < 0) log_skips = getenv("LARECOMP_LOG_SKIPS") && atoi(getenv("LARECOMP_LOG_SKIPS")) != 0;
    if (!log_skips) return;
    skip_n[why]++;
    const NvnProgram *p = st.program;
    uint64_t a = p ? p->stages[compute ? 5 : 0].code_addr : 0, b = p && !compute ? p->stages[1].code_addr : 0;
    int j = 0;
    while (j < skip_ntop && !(skip_top[j].why == why && skip_top[j].a == a && skip_top[j].b == b)) j++;
    if (j == skip_ntop) {
        if (skip_ntop < SKIP_TOP) skip_ntop++;
        else {  // (full: the entry skipped least this interval goes)
            j = 0;
            for (int i = 1; i < SKIP_TOP; i++) if (skip_top[i].n < skip_top[j].n) j = i;
        }
        skip_top[j].why = why; skip_top[j].a = a; skip_top[j].b = b; skip_top[j].n = 0;
        skip_top[j].ha = p ? shader_stage_hash(&p->stages[compute ? 5 : 0]) : 0;
        skip_top[j].hb = p && !compute ? shader_stage_hash(&p->stages[1]) : 0;
        skip_top[j].first_ns = SDL_GetTicksNS();
    }
    skip_top[j].n++;
}
#define SKIP(why) do { stat_skipped++; if (log_skips) skip_note(why, false); } while (0)
#define SKIP_CS(why) do { stat_skipped++; if (log_skips) skip_note(why, true); } while (0)
static void skip_log(void) {
    // An interval with nothing drawn and draws skipped (#185: an RX 550 on a 2022 driver, "0 draws, 3133 skipped" from the
    // first frames on - a black screen with sound and menus working - and nothing in the log to say why): the reasons
    // are logged by themselves for the next 3 intervals, up to 3 times a session
    static int auto_left, auto_times;
    if (log_skips <= 0 && !auto_left && auto_times < 3 && stat_draws == 0 && stat_skipped >= 100) {
        auto_times++, auto_left = 3, log_skips = 1;
        LOG("[skips] nothing drawn in the last interval, %llu draws skipped: the reasons follow for 3 intervals\n",
            (unsigned long long)stat_skipped);
        return;
    }
    if (log_skips <= 0) return;
    uint64_t total = 0;
    for (int i = 0; i < SK_N; i++) total += skip_n[i];
    if (total) {
        LOG("[skips] %llu:", (unsigned long long)total);
        for (int i = 0; i < SK_N; i++) if (skip_n[i]) LOG(" %s %llu", skip_names[i], (unsigned long long)skip_n[i]);
        uint64_t now = SDL_GetTicksNS();
        bool shown[SKIP_TOP] = {0};
        for (int t = 0; t < 4; t++) {  // the top offenders of this interval
            int best = -1;
            for (int i = 0; i < skip_ntop; i++)
                if (skip_top[i].n && !shown[i] && (best < 0 || skip_top[i].n > skip_top[best].n)) best = i;
            if (best < 0) break;
            shown[best] = true;
            bool cs = skip_top[best].why == SK_CS_BUILDING || skip_top[best].why == SK_CS_FAILED;
            LOG("%s %s: %s %llx (%016llx)", t ? "," : " | top", skip_names[skip_top[best].why], cs ? "cs" : "vs",
                (unsigned long long)skip_top[best].a, (unsigned long long)skip_top[best].ha);
            if (!cs) LOG(" fs %llx (%016llx)", (unsigned long long)skip_top[best].b, (unsigned long long)skip_top[best].hb);
            LOG(" x%llu, for %llu s", (unsigned long long)skip_top[best].n,
                (unsigned long long)((now - skip_top[best].first_ns) / 1000000000ull));
        }
        LOG("\n");
    }
    memset(skip_n, 0, sizeof skip_n);
    if (auto_left && !--auto_left) log_skips = 0;
    int k = 0;  // (an offender not skipped this interval is dropped: its "for N s" starts again if it comes back)
    for (int i = 0; i < skip_ntop; i++)
        if (skip_top[i].n) { skip_top[k] = skip_top[i]; skip_top[k++].n = 0; }
    skip_ntop = k;
}

// Builds in flight (programs, graphics / compute pipelines): one still running after 10 s is logged once, with its
// shaders' code addresses. "[shader] slow build" only comes when a build finishes, so one that never does (its draws
// or dispatches skipped for good, compile 0 in the stats) left no trace.
#define BUILDS_MAX 64
static pthread_mutex_t builds_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { const char *what; uint64_t c0, c1, t0; bool logged; } builds[BUILDS_MAX];
static int build_begin(const char *what, uint64_t c0, uint64_t c1) {
    pthread_mutex_lock(&builds_lock);
    int s = 0;
    while (s < BUILDS_MAX && builds[s].what) s++;
    if (s < BUILDS_MAX) { builds[s].what = what; builds[s].c0 = c0; builds[s].c1 = c1; builds[s].t0 = SDL_GetTicksNS(); builds[s].logged = false; }
    pthread_mutex_unlock(&builds_lock);
    return s < BUILDS_MAX ? s : -1;
}
static void build_end(int s) {
    if (s < 0) return;
    pthread_mutex_lock(&builds_lock);
    builds[s].what = NULL;
    pthread_mutex_unlock(&builds_lock);
}
// (with a [hang] dump or a lost device) what the driver is building right now: a stuck compile shows in no other line
void vk_builds_log(void) {
    uint64_t now = SDL_GetTicksNS();
    pthread_mutex_lock(&builds_lock);
    for (int s = 0; s < BUILDS_MAX; s++)
        if (builds[s].what) LOG("[shader] building for %llu ms: %s %llx %llx\n", (unsigned long long)((now - builds[s].t0) / 1000000),
                                builds[s].what, (unsigned long long)builds[s].c0, (unsigned long long)builds[s].c1);
    pthread_mutex_unlock(&builds_lock);
}
static void builds_check(void) {
    uint64_t now = SDL_GetTicksNS();
    pthread_mutex_lock(&builds_lock);
    for (int s = 0; s < BUILDS_MAX; s++) {
        if (!builds[s].what || builds[s].logged || now - builds[s].t0 < 10000000000ull) continue;
        builds[s].logged = true;
        LOG("[shader] still building after %llu s: %s %llx %llx\n", (unsigned long long)((now - builds[s].t0) / 1000000000ull),
            builds[s].what, (unsigned long long)builds[s].c0, (unsigned long long)builds[s].c1);
    }
    pthread_mutex_unlock(&builds_lock);
}

const char *renderer_stats(void) {
    skip_log();
    builds_check();
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d, fbcopy %llu, upload %.1fMB, "
             "vertices %.0fMB cached %.0fMB host, xfb sessions %llu (%llu copies), scene waits %.0fms, deferred %llu, snap %lluKB/%llu",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0,
             (double)stat_vtx_cached / 1048576.0, (double)stat_vtx_host / 1048576.0, (unsigned long long)stat_xfb_sessions, (unsigned long long)stat_xfb_copies,
             (double)stat_scene_wait_ns / 1e6, (unsigned long long)__atomic_exchange_n(&stat_deferred, 0, __ATOMIC_RELAXED),
             (unsigned long long)(stat_snap_bytes >> 10), (unsigned long long)stat_snap_copies);  // (overlap: SyncWaits returned early; storage copies made)
    stat_scene_wait_ns = 0;
    stat_feedback_copies = stat_upload_bytes = stat_snap_bytes = stat_snap_copies = 0;
    stat_vtx_cached = stat_vtx_host = stat_xfb_sessions = stat_xfb_copies = 0;
    if (ENV("LARECOMP_SKIP_WHY")) {
        LOG("[vk] skipped by line:");
        for (int i = 0; i < 4096; i++) if (skip_why[i]) LOG(" %d:%u", i, skip_why[i]);
        LOG("\n");
    }
    memset(skip_why, 0, sizeof skip_why);
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        RecStats rs;  // (the recorder's counters for this interval: record.c)
        rec_stats_take(&rs);
        prof_submit = rs.submit_ns;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        if (gc_shift) {
            snprintf(stats_text + n, sizeof stats_text - n, " | heap chunks %d imported (%llu MB), %llu misses", gc_imported,
                     (unsigned long long)gc_imported_bytes >> 20, (unsigned long long)stat_gc_misses);
            n = strlen(stats_text);
            if (gc_lazy) {
                snprintf(stats_text + n, sizeof stats_text - n, ", pointer scans %llu (%.2f MB), %llu skipped",
                         (unsigned long long)prof_scan_calls, prof_scan_bytes / 1048576.0, (unsigned long long)prof_scan_skipped);
                n = strlen(stats_text);
            }
            prof_scan_calls = prof_scan_bytes = prof_scan_skipped = 0;
        }
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_is_slow() ? "30" : "60", (unsigned long long)pace_frames_over());
        stat_counters_gpu = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips, prof_tex_watch_written, prof_tex_watch_unknown, prof_tex_watch_gpu;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu written %llu unknown %llu (GPU pages %llu)",
                     (unsigned long long)prof_tex_watch_skips, (unsigned long long)prof_tex_watch_written,
                     (unsigned long long)prof_tex_watch_unknown, (unsigned long long)prof_tex_watch_gpu);
            prof_tex_watch_skips = prof_tex_watch_written = prof_tex_watch_unknown = prof_tex_watch_gpu = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | const blocks %s: %llu reused %llu copied", cbuf_lean() ? "lean" : "full",
                     (unsigned long long)prof_cb_reused, (unsigned long long)prof_cb_copied);
            prof_cb_reused = prof_cb_copied = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | hook pass %llu draws, %llu with known textures",
                     (unsigned long long)prof_hook_draws, (unsigned long long)prof_hook_known);
            prof_hook_draws = prof_hook_known = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | key memo %s: program %llu pipeline %llu of %llu", key_memo_on() ? "on" : "off",
                     (unsigned long long)prof_prog_memo, (unsigned long long)prof_pipe_memo, (unsigned long long)prof_key_draws);
            prof_prog_memo = prof_pipe_memo = prof_key_draws = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | sets (reuse %s, batch %s, recycle %s): %llu reused %llu written, %llu allocated"
                     " (%llu new from the pools in %llu calls), pool resets %llu %.2f ms%s",
                     set_reuse_on() ? "on" : "off", rec_set_batch() ? "on" : "off", rec_set_recycle() ? "on" : "off",
                     (unsigned long long)prof_sets_reused, (unsigned long long)prof_sets_new, (unsigned long long)rs.set_allocs,
                     (unsigned long long)rs.sets_fresh, (unsigned long long)rs.set_calls, (unsigned long long)rs.pool_resets,
                     rs.pool_reset_ns / 1e6, rec_on() ? " (on the recorder)" : "");
            prof_sets_reused = prof_sets_new = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | slot wait %.1f ms", prof_slot_wait / 1e6);
            prof_slot_wait = 0;
            n = strlen(stats_text);
            // the recorder thread (record.c): packets queued, the translating thread's time queuing them, the recorder's
            // time making the calls, and the waits on it (drain: ImGui / idle waits; seq: GPU waits that had to wait for a
            // submission to be handed to the driver first; present: the next frame's acquire waiting for the last present;
            // full: the ring full)
            snprintf(stats_text + n, sizeof stats_text - n, " | recorder %s: %llu packets (%.1f MB) enqueue %.1f ms, busy %.1f ms (%llu wakes), waits:"
                     " drain %llux %.1f ms, seq %llux %.1f ms, present %llux %.1f ms, full %llux %.1f ms, pipes %llux %.1f ms, dropped %llu",
                     rec_on() ? "on" : "off", (unsigned long long)rs.packets, rs.bytes / 1048576.0, rs.enqueue_ns / 1e6, rs.busy_ns / 1e6,
                     (unsigned long long)rs.wakeups, (unsigned long long)rs.drains, rs.drain_ns / 1e6, (unsigned long long)rs.seq_waits,
                     rs.seq_wait_ns / 1e6, (unsigned long long)rs.present_waits, rs.present_wait_ns / 1e6, (unsigned long long)rs.full_waits,
                     rs.full_ns / 1e6, (unsigned long long)rs.pipe_waits, rs.pipe_wait_ns / 1e6, (unsigned long long)rs.draws_dropped);
        }
        {   // GPU time per frame by part (see gpu_timer_add), CPU waits per frame by place (device.c g_vk_frame_waits)
            static uint64_t lw[4];
            uint64_t dw[4];
            for (int i = 0; i < 4; i++) {  // ([2], [3]: the recorder's)
                uint64_t v = __atomic_load_n(&g_vk_frame_waits[i], __ATOMIC_RELAXED);
                dw[i] = v - lw[i], lw[i] = v;
            }
            double nf = prof_wframes ? (double)prof_wframes : 1, np = dw[3] ? (double)dw[3] : 1;
            double gap = ((double)prof_span - (double)prof_gpu - (double)prof_win) / nf / 1e6;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | gpu/frame game %.1f window %.1f span %.1f gap %.1f ms (%llu frames)"
                     " | cpu wait/frame slot %.1f acquire %.1f present %.1f ms",
                     prof_gpu / nf / 1e6, prof_win / nf / 1e6, prof_span / nf / 1e6, prof_wframes ? gap : 0.0,
                     (unsigned long long)prof_wframes, dw[0] / np / 1e6, dw[1] / np / 1e6, dw[2] / np / 1e6);
            prof_win = prof_span = prof_wframes = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

static VkPipeline pipe_resolve(void *obj, bool wait);
void vk_exec_init(void) {
    maxwell_disk_cache = true;  // (translate.c: the game's translations kept in cache/maxwell)
    // The straight-line shader form (translate.c glsl_flatten, v0.1.10) off on RADV only: it crashed in that driver with
    // the whole-window import (#51). It was off on every AMD GPU for the "read invalid 0xbeefdeadc000" of #54 / #39, but
    // that came from robust access 2 (the fault stayed with this form off), and AMD's Windows driver draws characters
    // wrong without it: a dotted pattern over clothes and hair, turned off by this switch alone (5600G, #74).
    // LARECOMP_SHADER_FLAT=1: on, =0: off everywhere
    // (F1 > Compatibility: On / Off over the per-GPU default)
    // On Linux AMD (RADV) it is on again where the guest memory goes in through the small import window - the default
    // there since #195 (gmem_window_init) - and #51's crash came with the whole-window import only: without this form
    // RADV drew clothes and hair dotted as AMD's Windows driver did (#204, after v0.1.19 made discrete AMD on RADV draw
    // at all). LARECOMP_VK_GMEM_WINDOW=0 (the whole import) keeps it off there.
    int fcs = g_settings.gpu_compat[GPU_STRAIGHT];
#ifdef _WIN32
    bool flat_auto = true;
#else
    const char *gw = getenv("LARECOMP_VK_GMEM_WINDOW");
    bool flat_auto = g_vk.props.vendorID != 0x1002 || !(gw && strtoull(gw, NULL, 10) == 0);
#endif
    maxwell_flat_default = fcs != GPU_AUTO ? fcs == GPU_ON : flat_auto;
    gpu_compat_note(GPU_STRAIGHT, maxwell_flat_default);
    VkPhysicalDeviceSubgroupProperties sg = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 pr2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sg};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &pr2);
    maxwell_quad_ops = (sg.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) && (sg.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT);
    maxwell_quad_deriv_default = g_vk.props.vendorID == 0x1002;  // (translate.c quad_deriv: helpers in quad swaps)
    {  // (translate.c gather_bias: AMD's and Intel's Windows drivers gather a midpoint coordinate from the other 2x2)
        extern int maxwell_gather_bias_default;
#ifdef _WIN32
        if (g_vk.props.vendorID == 0x1002 || g_vk.props.vendorID == 0x8086)
            maxwell_gather_bias_default = (int)g_vk.props.limits.subTexelPrecisionBits;
#endif
        const char *gb = getenv("LARECOMP_GATHER_BIAS");
        int bits = gb ? atoi(gb) : maxwell_gather_bias_default;
        LOG("[vk] gather bias: %s (%d sub-texel bits; LARECOMP_GATHER_BIAS)\n", bits > 0 ? "on" : "off", bits > 0 ? bits : (int)g_vk.props.limits.subTexelPrecisionBits);
    }
    extern bool maxwell_quad_control_ok, maxwell_quad_control_default;
    maxwell_quad_control_ok = g_vk.quad_control;  // (translate.c quad_control_on: full quads where the game derives itself)
    // (Intel too: #327, an Arc B580 on DirectX 12 had AMD's grainy irises - its driver has quad control, the lockstep was off)
    maxwell_quad_control_default = g_vk.quad_control && (g_vk.props.vendorID == 0x1002 || g_vk.props.vendorID == 0x8086);
    {
        const char *qc = getenv("LARECOMP_SHADER_QUAD_CONTROL");
        bool qc_on = g_vk.quad_control && (qc ? atoi(qc) != 0 : maxwell_quad_control_default);  // (as translate.c decides)
        // The iris lockstep (translate.c quad_lockstep) needs helper invocations that step with the quad: NVIDIA's do (seen
        // here), and quad control's full quads promise it. Elsewhere it ran to its loop guard on every eye: 9 fps on AMD
        // GCN (#203), and on Intel's frozen Ice Lake driver (Vulkan 1.3.215, no quad control) the slow iGPU took long
        // enough to hang the GPU - device lost after 25 s to 4 min, at any resolution (#208)
        extern bool maxwell_lockstep_default;
        maxwell_lockstep_default = g_vk.props.vendorID == 0x10de || qc_on;
        LOG("[vk] fragment shaders' own derivatives: %s (LARECOMP_SHADER_QUAD_CONTROL, LARECOMP_SHADER_QUAD_DERIV); the driver's "
            "quad control and maximal reconvergence: %s; quads in step through the iris loop: %s (LARECOMP_SHADER_QUAD_LOCKSTEP)\n",
            qc_on ? "quad swaps in full quads, quads kept together (quad control)"
            : getenv("LARECOMP_SHADER_QUAD_DERIV") ? getenv("LARECOMP_SHADER_QUAD_DERIV")
            : maxwell_quad_deriv_default ? "the hardware's (AMD: helpers in quad swaps)" : "quad swaps",
            g_vk.quad_control ? "yes" : "no",
            getenv("LARECOMP_SHADER_QUAD_LOCKSTEP") ? getenv("LARECOMP_SHADER_QUAD_LOCKSTEP")
            : !maxwell_lockstep_default ? "no (no quad control: helpers can't be relied on, #203 #208)" : "yes");
    }
    LOG("[vk] subgroups: %u lanes, quad operations in fragment shaders: %s\n", sg.subgroupSize, maxwell_quad_ops ? "yes" : "no");
    if (!getenv("LARECOMP_SHADER_FLAT") && !maxwell_flat_default)
        LOG("[vk] straight-line shader form off (%s; LARECOMP_SHADER_FLAT=1: on)\n",
            fcs == GPU_OFF ? "F1 > Compatibility" : "this AMD GPU, F1 > Compatibility to turn it on");
    prof = getenv("LARECOMP_VK_PROF") != NULL;
    if (prof) prof_up_ns = 0;
    // the GPU timer (LARECOMP_VK_GPU_TIMER=0: off - dynamic resolution then goes by the frame times)
    const char *gt = getenv("LARECOMP_VK_GPU_TIMER");
    if (g_vk.ts_bits && g_vk.props.limits.timestampComputeAndGraphics && g_vk.props.limits.timestampPeriod > 0 && !(gt && !atoi(gt))) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 3};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    gpu_timer_on = prof_qp != VK_NULL_HANDLE;
    LOG("[vk] GPU timer %s (dynamic resolution goes by %s)\n", gpu_timer_on ? "on" : "off", gpu_timer_on ? "GPU time" : "frame times");
    st_defaults();
    // The heap's chunk / lazy decision now, on this thread, before the render thread and the build workers exist:
    // they read gc_shift / gc_lazy directly (a buffer copy can come before any shader was translated)
    gmem_chunk_shift();
    // The command buffers of every slot, from the pool, before the recorder thread exists: from then on the pool and
    // the buffers are the recorder's (begun, recorded, ended and submitted in packet order)
    for (int i = 0; i < SUBS; i++) {
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cbs));
        subs[i].main = cbs[0];
        subs[i].upload = cbs[1];
    }
    rec_set_pipe_resolver(pipe_resolve);
    rec_init(prof != 0);
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
void renderer_texture_fraction(NvnTexture *t, float *fx, float *fy);  // (textures.c: the part the contents occupy)
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
void renderer_mark_target(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static float tex_fr[2][64][2];  // per bound texture slot: the part of the texture the contents occupy (Dynamic)
static uint32_t tex_im[64][2];  // ... and a fragment slot's where that isn't all of it: the size of the image bound (rscale_limit.h)
static bool tex_part;           // ... this draw has such a slot
static uint32_t tex_wh[2][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h, pass_layers = 1;
// The probe (debug frames: F9): a spot of the screen, in thousandths of its width / height (ZA DevTools' "probe here";
// LARECOMP_PROBE=<x>,<y> at start). After each draw of the frame, the 64x64 pixels there of every full-size colour
// target are read back; a draw that changes them is logged ("[probe] ... draw N ...", the image saved as
// build/probe_<frame>_NN.png): which draws paint that spot - the one that shouldn't is the culprit.
int g_probe_x = -1, g_probe_y = -1;
static bool probe_busy;  // (the probe ends a pass to read: that end isn't one of the frame's own pass dumps)
// The full capture (ZA DevTools' "Full capture", or LARECOMP_FULLCAP=1 with F9): the debug frame records, per draw, into
// build/fullcap_<frame>.bin - everything a later look needs, so nothing has to be chosen before: the raw bytes of a
// 48x27 grid of its colour target 0 and depth target after it (any format: the tool diffs them - "which draws touched
// this spot"), and its constant buffers, storage buffers and vertex streams as they were. Format (little endian):
//   "ZAFC2\0\0\0" u64 frame, then per draw: u32 'DRAW' u32 bytes-after-this u32 draw u32 pass u64 vs u64 fs u32 indexed
//   u32 mode u64 count u32 inst u32 gpu_params u32 color_vkformat u32 depth_vkformat u32 grid_w u32 grid_h,
//   color grid (grid_w*grid_h*16 bytes, a texel at the start of each 16), depth grid (same), u32 nblobs, then per blob
//   u32 kind (1 vertex cbuf, 2 fragment cbuf, 3 vertex storage, 4 fragment storage, 5 vertex stream, 6 vertex textures,
//   7 fragment textures, 8 index data, 9 vertex shader GLSL, 10 fragment shader GLSL, 11 vertex shader binary (the
//   game's Maxwell code), 12 fragment shader binary) u32 slot u64 addr u64 size u32 len + len bytes (the first len of
//   size: cbufs 64 KB, storage / streams / indices 1 MB). Each block is written once per capture: a later draw with the
//   same address, size and bytes writes len 0xFFFFFFFF (the bytes: the earlier block at that address), and a shader
//   once per program. Textures: one FcTex per texture the stage's shader samples (which pool entry it read, and
//   what that entry held: a vertex shader sampling the wrong texture throws its mesh about).
int g_fullcap;  // (runtime/ui/devtools.mm: the next debug frame is a full capture)
enum { FC_GW = 48, FC_GH = 27 };
static int debug_pass_no;
// (draw_indirect) the draw being made reads its parameters on the GPU: offset in the guest memory window's buffer
static bool g_ind_gpu;
static VkDeviceSize g_ind_off;
static uint32_t g_ind_stride;
static VkBuffer g_ind_buf;  // (VK_NULL_HANDLE: the window's buffer; else ia_claim's private record there)
static uint64_t g_ind_pa;   // (the guest block's address, for the device-lost trace)
// Transform feedback state (Begin/EndTransformFeedback, the bound buffers) and rasterizer discard
static bool xfb_on, raster_discard;
// SetRenderEnable / SetRenderEnableConditional: while off, the game's draws and clears do nothing (the game turns
// rendering off around work it doesn't want drawn yet; drawn anyway, it was garbage). LARECOMP_RENDER_ENABLE=0 ignores it.
static bool render_off;
// (debug) LARECOMP_POOL_WATCH=<hex addr>:<hex len>: watch a range of guest memory (the stretched-geometry hunt: an index
// pool found holding instance matrices). Its hash is checked at every submission and every presented frame; a change
// is logged with the bytes and whether the CPU wrote its pages (Windows write watch, peeked: the vertex cache keeps
// its own resets); runtime operations writing into it (copies, uniform updates, transform feedback, compute storage)
// are logged as they run. "[poolwatch]" in the log.
static uint64_t pw_lo, pw_len, pw_hash;
static int pw_on = -1;
static bool pw_init(void) {
    if (pw_on < 0) {
        pw_on = 0;
        const char *e = ENV("LARECOMP_POOL_WATCH");
        unsigned long long a, l;
        if (e && sscanf(e, "%llx:%llx", &a, &l) == 2 && l) pw_lo = a, pw_len = l, pw_on = 1;
    }
    return pw_on;
}
static void pw_op(const char *what, uint64_t addr, uint64_t len) {
    if (!pw_init() || !addr || addr >= pw_lo + pw_len || addr + (len ? len : 1) <= pw_lo) return;
    static int n;
    if (n++ < 400) LOG("[poolwatch] frame %llu: %s writes %llx+%llx\n", (unsigned long long)renderer_present_count(), what,
                       (unsigned long long)addr, (unsigned long long)len);
}
// An indexed draw whose index buffer lies in the watched range: when it was recorded and when it runs (the same
// record address both times), to tell a list replayed after its memory changed hands from a fresh one.
void pw_draw_note(const void *rec, uint32_t op, uint64_t ibuf, const char *what) {
    if (!pw_init() || !ibuf || ibuf >= pw_lo + pw_len || ibuf < pw_lo) return;
    static int n;
    if (n++ < 600) LOG("[poolwatch] frame %llu: %s draw op %u record %p index buffer %llx\n", (unsigned long long)renderer_present_count(),
                       what, op, rec, (unsigned long long)ibuf);
}
static uint64_t rec_tag(const CmdRec *r) { uint64_t t; memcpy(&t, r->f, 8); return t; }
// (debug) A draw run frames after it was recorded (cmdbuf.c record() tags f[0..1]): a command list kept and replayed -
// its buffers may have changed hands since. LARECOMP_DRAW_AGE=<frames>: log those older than that ("[drawage]").
static void draw_age(CmdRec *r) {
    static int lim = -1;
    if (lim < 0) lim = ENV("LARECOMP_DRAW_AGE") ? atoi(ENV("LARECOMP_DRAW_AGE")) : 0;
    uint64_t tag = rec_tag(r);
    if (!lim || !(tag >> 63)) return;
    uint64_t now = renderer_present_count(), at = tag & ~(1ull << 63);
    if (now < at || now - at <= (uint64_t)lim || at < 200) return;  // (lists made at boot: fixed full-screen passes)
    static int n;
    static const void *seen[512];
    static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i] == r) return;
    if (nseen < 512) seen[nseen++] = r;
    if (n++ < 300)
        LOG("[drawage] frame %llu: draw op %u recorded at frame %llu (%llu frames ago), record %p | x %llx %llx %llx %llx %llx\n",
            (unsigned long long)now, r->op, (unsigned long long)at, (unsigned long long)(now - at), (void *)r,
            (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], (unsigned long long)r->x[3],
            (unsigned long long)r->x[4]);
}
// (debug) LARECOMP_IB_CHECK=1: the index data an indexed draw will read, hashed when the game records the draw (kept in
// the record's float slots, unused by draws) and again when it runs; a difference means the indices changed hands
// in between ("[ibcheck]", with the largest index then and now). Indirect draws: count / first from the parameters
// as the CPU sees them at both times.
static int ib_on = -1;
static bool ib_range(CmdRec *r, uint64_t *addr, uint64_t *bytes, uint32_t *isz) {
    uint32_t type = (uint32_t)r->x[1];
    *isz = type == 0 ? 1 : type == 1 ? 2 : 4;
    uint64_t count, first, ib;
    if (r->op == CMD_DRAW_ELEMENTS) { ib = r->x[3]; count = r->x[2]; first = 0; }
    else {
        const uint32_t *p = (const uint32_t *)(uintptr_t)r->x[3];
        if (!p || r->x[3] < GUEST_LO) return false;
        ib = r->x[2]; count = p[0]; first = p[2];
    }
    if (!ib || ib < GUEST_LO || !count || count > (1u << 22)) return false;
    *addr = ib + first * *isz;
    *bytes = count * *isz;
    return true;
}
static uint32_t ib_hash_max(uint64_t addr, uint64_t bytes, uint32_t isz, uint32_t *mx) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
    uint32_t h = 2166136261u, m = 0;
    for (uint64_t i = 0; i + isz <= bytes; i += isz) {
        uint32_t v = isz == 1 ? p[i] : isz == 2 ? *(const uint16_t *)(p + i) : *(const uint32_t *)(p + i);
        h = (h ^ v) * 16777619u;
        if (v != (isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu) && v > m) m = v;
    }
    *mx = m;
    return h;
}
void ib_note(CmdRec *r, bool at_record) {
    if (ib_on < 0) ib_on = ENV("LARECOMP_IB_CHECK") ? atoi(ENV("LARECOMP_IB_CHECK")) : 0;
    if (!ib_on) return;
    uint64_t addr, bytes;
    uint32_t isz, mx;
    if (!ib_range(r, &addr, &bytes, &isz)) return;
    uint32_t h = ib_hash_max(addr, bytes, isz, &mx);
    uint32_t tag = 0x1BC0FFEEu;
    if (at_record) {  // (replaces draw_age's frame tag in f[0..1]: the frame goes to f[3])
        uint32_t at = (uint32_t)renderer_present_count();
        memcpy(&r->f[0], &tag, 4), memcpy(&r->f[1], &h, 4), memcpy(&r->f[2], &mx, 4), memcpy(&r->f[3], &at, 4);
        return;
    }
    uint32_t t0, h0, mx0, at;
    memcpy(&t0, &r->f[0], 4), memcpy(&h0, &r->f[1], 4), memcpy(&mx0, &r->f[2], 4), memcpy(&at, &r->f[3], 4);
    if (t0 != tag || h0 == h) return;
    if (at < 200) return;  // (lists made at boot run every frame over dynamic indices)
    static int n;
    if (n++ < 300)
        LOG("[ibcheck] frame %llu: record %p draw op %u (recorded frame %u) index data at %llx+%llu CHANGED since recorded: max index %u -> %u\n",
            (unsigned long long)renderer_present_count(), (void *)r, r->op, at, (unsigned long long)addr,
            (unsigned long long)bytes, mx0, mx);
}
void pw_check(const char *when) {
    if (!pw_init()) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)pw_lo;
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i + 8 <= pw_len; i += 8) { uint64_t w; memcpy(&w, p + i, 8); h = (h ^ w) * 0x100000001B3ull; h ^= h >> 29; }
    if (h == pw_hash) return;
    pw_hash = h;
    static int n;
    if (n++ >= 300) return;
    int cpu = plat_written_pages_peek(pw_lo, pw_len);
    uint32_t mx = 0;
    for (uint64_t i = 0; i + 2 <= pw_len && i < 0x400; i += 2) { uint16_t v; memcpy(&v, p + i, 2); if (v > mx) mx = v; }
    float f[8];
    memcpy(f, p + (pw_len > 0x240 ? 0x220 : 0), sizeof f);
    const uint16_t *u = (const uint16_t *)(p + (pw_len > 0x240 ? 0x200 : 0));
    LOG("[poolwatch] frame %llu %s: CHANGED (CPU-written pages since the last reset: %d) max u16 in the first 1K %u | @0x200 u16 %u %u %u %u %u %u %u %u | @0x220 f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f\n",
        (unsigned long long)renderer_present_count(), when, cpu, mx, u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
        f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
}
// Vertex state history (stretched-geometry hunt): the last vertex layout / buffer binds, logged when a draw's vertex
// shader reads attributes the bound layout doesn't have ("[vtxstate]", LARECOMP_VTXSTATE_LOG=0 turns it off).
typedef struct { uint32_t op, n; uint64_t a, b; uint32_t w[4]; int depth; } VsHist;
static VsHist vs_hist[32];
static unsigned vs_hist_n;
static void vs_hist_add(CmdRec *r, int depth) {
    VsHist *h = &vs_hist[vs_hist_n++ & 31];
    memset(h, 0, sizeof *h);
    h->op = r->op; h->n = (uint32_t)r->x[0]; h->a = r->x[1]; h->depth = depth;
    if (r->op == CMD_BIND_VERTEX_BUFFERS) h->b = *(const uint64_t *)r->extra, h->n = (uint32_t)r->x[1], h->a = r->x[0];
    else if (r->op == CMD_BIND_PROGRAM) h->b = r->x[0] ? ((NvnProgram *)(uintptr_t)r->x[0])->stages[0].code_addr : 0;
    else memcpy(h->w, r->extra, (r->x[0] < 4 ? r->x[0] : 4) * (r->op == CMD_BIND_VERTEX_ATTRIB ? 4 : 8) > 16 ? 16 : (r->x[0] < 4 ? r->x[0] : 4) * (r->op == CMD_BIND_VERTEX_ATTRIB ? 4 : 8));
}
static void vs_hist_check(uint32_t attr_mask, uint64_t vs) {
    static int on = -1, nlog;
    if (on < 0) on = !ENV("LARECOMP_VTXSTATE_LOG") || atoi(ENV("LARECOMP_VTXSTATE_LOG")) != 0;
    if (!on || nlog >= 200) return;
    uint32_t have = st.nattrib >= 32 ? ~0u : (1u << st.nattrib) - 1;  // (attributes past the bound count; format 0 within it is the game's own choice)
    if (!(attr_mask & ~have)) return;
    static uint64_t seen[64];
    uint64_t key = vs ^ ((uint64_t)(st.nstream ? st.stream[0][0] : 0) << 40) ^ ((uint64_t)st.nattrib << 56);
    for (int i = 0; i < 64; i++) { if (seen[i] == key) return; if (!seen[i]) { seen[i] = key; break; } }
    nlog++;
    LOG("[vtxstate] vs %llx reads attribs %#x, bound %d attribs (%#x) a0 %#x stream0 stride %u, vb0 %llx+%llu; recent binds:\n",
        (unsigned long long)vs, attr_mask, st.nattrib, have, st.nattrib ? st.attrib[0] : 0, st.nstream ? st.stream[0][0] : 0,
        (unsigned long long)st.vbuf[0].addr, (unsigned long long)st.vbuf[0].size);
    for (unsigned k = vs_hist_n > 32 ? vs_hist_n - 32 : 0; k < vs_hist_n; k++) {
        VsHist *h = &vs_hist[k & 31];
        LOG("[vtxstate]   %s n %u %llx %llx | %08x %08x %08x %08x (list depth %d)\n",
            h->op == CMD_BIND_VERTEX_ATTRIB ? "attrib" : h->op == CMD_BIND_VERTEX_STREAM ? "stream" : h->op == CMD_BIND_VERTEX_BUFFERS ? "vbufs " : h->op == CMD_CALL ? "call  " : "prog  ",
            h->n, (unsigned long long)h->a, (unsigned long long)h->b, h->w[0], h->w[1], h->w[2], h->w[3], h->depth);
    }
}
static uint64_t render_skipped;
static bool render_enable_on(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_RENDER_ENABLE") || atoi(ENV("LARECOMP_RENDER_ENABLE")) != 0;
    return on;
}
static bool render_skip(CmdRec *r) {
    if (!render_off) return false;
    if (render_skipped++ < 16) LOG("[render-enable] skipped op %u (render off)\n", r->op);
    return true;
}
static uint64_t xfb_addr[4], xfb_size[4];
static uint32_t raw_layer;  // (debug frame: the layer of a layered pass that renderer_save_texture_tex saves)

// A draw's vertex layout. Without dynamic vertex input it is copied into the PipeKey (each layout its own pipeline);
// with it (g_vk.vids) the key leaves it out and draw_ sets it (vkCmdSetVertexInputEXT) when it changes.
typedef struct {
    uint32_t attr_mask, used_streams;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t stride[17], divisor[17];  // divisor 0: per vertex; else per instance
} VtxLayout;

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are always bound (sharing identical sets within a submission was tried: a third matched, but
// comparing them cost more than allocating and writing them on NVIDIA; with dynamic uniform buffers most sets repeat
// their program's previous one, which stage_set keeps: "set reuse").
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_VI = 1 << 17 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    const void *pipe;   // the Pipe bound (a building one has no handle yet: WAIT_PIPES)
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
    VtxLayout vi;  // (dynamic vertex input)
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = ENV("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    rec_CmdEndRendering(vk_cmd());
    in_pass = false;
    if (g_debug_frame && !probe_busy && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = ENV("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        renderer_save_texture_tex(st.rt.color[0]->backend, path);
        // (the pass ends here: the [draw] lines above are its draws - read back by tools that browse a capture)
        LOG("[pass] %s %ux%u fmt %#x targets %d layers %u\n", path, st.rt.color[0]->width, st.rt.color[0]->height,
            st.rt.color[0]->format, st.rt.ncolor, pass_layers);
        for (int ci = 1; ci < st.rt.ncolor; ci++) {  // (multiple render targets: the others as _c<i>)
            if (!st.rt.color[ci] || !st.rt.color[ci]->backend) continue;
            char cpath[300];
            snprintf(cpath, sizeof cpath, "%.*s_c%d.png", (int)strlen(path) - 4, path, ci);
            renderer_save_texture_tex(st.rt.color[ci]->backend, cpath);
        }
        TexBackend *tb = st.rt.color[0]->backend;
        if (tb->width == 1 && tb->height == 1 && tb->format == VK_FORMAT_R32G32B32A32_SFLOAT) {  // (exposure: the raw value)
            VkSpan out = vk_readback(16);
            VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {1, 1, 1}};
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            rec_CmdCopyImageToBuffer(cb, tb->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
            renderer_flush();
            const float *f = out.ptr;
            LOG("[vk] %s 1x1 = %g %g %g %g\n", path, f[0], f[1], f[2], f[3]);
        }
        uint32_t lys[3] = {1, pass_layers / 2, pass_layers - 1};  // layered: also layers 1, middle, last
        for (int k = 0; k < 3 && pass_layers > 1; k++) {
            uint32_t ly = lys[k];
            if (k && ly <= lys[k - 1]) continue;
            char lpath[300];
            snprintf(lpath, sizeof lpath, "%.*s_l%u.png", (int)strlen(path) - 4, path, ly);
            raw_layer = ly;
            renderer_save_texture_tex(st.rt.color[0]->backend, lpath);
            raw_layer = 0;
        }
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
// The part of a level extent `e` a scalable image's contents occupy (Dynamic resolution: drawn at scale `sc` into an
// image allocated at scale `al`, the top-left part); the whole extent otherwise.
static int content_extent(int e, bool scalable, float sc, float al) {
    if (!scalable || sc == al || al <= 0) return e;
    int c = (int)lroundf(e * sc / al);
    return c < 1 ? 1 : c > e ? e : c;
}
// A copy of only that part takes these texels around it too, for a filter or a gather with an offset at its border: a
// shader's own coordinates stay inside it (translate.c uvp())
enum { COPY_EDGE = 32 };
// FSR 2 upscaling draws the shown image whole (textures.c renderer_present_full): so is what a pass draws with it
static void pass_whole(NvnTexture *t) {
    bool renderer_present_full(void);
    if (!renderer_present_full()) return;
    TexBackend *b0 = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->backend : NULL, *b = t->backend;
    if (!b0 || !b0->shown || b == b0 || !b || !b->scalable) return;
    b->sx = b->ax, b->sy = b->ay;
    static bool logged;  // (a HUD depth-tested against the scene's depth would find it in the corner: not seen in Z-A)
    if (!logged && renderer_format_is_depth(t->format)) logged = true, LOG("[fsr2] a depth target is drawn with the shown image\n");
}

// ================================================================== one clear for all layers of a shadow map
// Pokémon Z-A keeps its sun shadow cascades in one depth image of three layers and clears each one, whole and to the same
// value, right before it draws it. AMD's driver on Linux has a quick depth clear that also leaves the image compressed,
// but only for all layers of an image at once. So the first of a frame's clears clears them all, and the next ones find
// nothing left to do: a Steam Deck clears both cascades faster this way. Nothing reads anything else than before:
//   - a layer known to hold nothing but that value (TexBackend.blank: made or cleared with it, not drawn since) keeps it;
//   - any other layer has to be one the game itself clears, all of it and to that value, before anything can read it or draw
//     into it: cleared_ahead looks at the commands up to there (they are all in the same submission);
//   - else each layer is cleared on its own, as LARECOMP_SHADOW_CLEAR=0 does everywhere.
// a call's lists, the next one to run, the mark after the call, and whether a command that isn't cmd_in_pass comes before that
typedef struct { const uint64_t *h; uint64_t i, n, next; bool loud; } ListAt;
static ListAt list_at[10];  // where the lists being run go on (exec_list; [0]: the batch, [n]: the call that runs a list n deep)
static uint64_t clear_rec, clear_rt;  // the game's clear being run (0: none), the pass's CMD_SET_RENDER_TARGETS if it is in the
static int clear_deep;                // same list, and how deep that is
static uint32_t pass_deep;  // the layers of the pass's depth image, if they are followed: a bit each

static bool layer_clear_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SHADOW_CLEAR");
        on = (!e || !*e || atoi(e) != 0) && !getenv("LARECOMP_NO_FEEDBACK");  // (with it a draw reads its own targets: cleared_ahead)
    }
    return on;
}

// The pass's depth image if its layers are followed (TexBackend.blank); *in: the layers the pass has, a bit each (as
// vk_render_view: a level that isn't there is the only one). Not with 6 layers: a draw could read them as a cube, which
// texture_info doesn't replace. NULL is for good: it goes by the image alone
static TexBackend *layered_depth(const RtState *rt, uint32_t *in) {
    TexBackend *b = rt->depth ? rt->depth->backend : NULL;
    if (!b || b->layers < 2 || b->layers > 5 || b->levels != 1 || b->samples != 1 || b->scalable ||
        b->aspect != VK_IMAGE_ASPECT_DEPTH_BIT || b->base_type != VK_IMAGE_VIEW_TYPE_2D_ARRAY) return NULL;
    bool some = rt->has_dview && (rt->dview.setmask & 2);
    uint32_t first = some ? rt->dview.min_layer : 0;
    if (first >= b->layers) first = b->layers - 1;
    uint32_t n = some && rt->dview.num_layers ? rt->dview.num_layers : b->layers - first;
    if (first + n > b->layers) n = b->layers - first;
    *in = ((1u << n) - 1) << first;
    return b;
}

static void rt_of(const CmdRec *r, RtState *rt) {  // (CMD_SET_RENDER_TARGETS; the padding zeroed too: compared with memcmp)
    const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                   NvnTextureView dview; uint8_t has_dview; } *rec = (const void *)r->extra;
    memset(rt, 0, sizeof *rt);
    rt->ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
    for (int i = 0; i < rt->ncolor; i++) {
        rt->color[i] = (NvnTexture *)(uintptr_t)rec->tex[i];
        rt->cview[i] = rec->views[i];
        rt->has_cview[i] = rec->has_view[i];
    }
    rt->depth = (NvnTexture *)(uintptr_t)rec->depth;
    rt->dview = rec->dview;
    rt->has_dview = rec->has_dview;
}
static bool same_bits(float a, float b) { return !memcmp(&a, &b, sizeof a); }  // (0 and -0 are two values)
static bool same_but_layer(const RtState *a, const RtState *b) {
    RtState c;
    memcpy(&c, a, sizeof c);
    for (int i = 0; i < 8; i++) c.cview[i].min_layer = b->cview[i].min_layer;
    c.dview.min_layer = b->dview.min_layer;
    return !memcmp(&c, b, sizeof c);
}

static VkRect2D scissor_on(const int32_t s[4]);
// Does the pass that p is in clear all of its depth before its first draw? *val: to what (0 or 1: the same in every format,
// whichever command clears). sc: the scissor at p, if known. The targets are the ones of the pass being begun
static bool clears_depth(uint64_t p, const int32_t *sc, float *val) {
    static const int32_t none[4];
    if (!sc) sc = none;
    for (const CmdRec *r;; p = r->op == CMD_JUMP ? r->x[0] : p + r->size) {
        r = (const CmdRec *)(uintptr_t)p;
        switch (r->op) {
        case CMD_SET_SCISSORS: if (!r->x[0] && r->x[1]) sc = (const int32_t *)(const void *)r->extra; break;
        case CMD_CLEAR_DEPTH_STENCIL:
            if (!r->x[0]) break;
            *val = r->f[0];
            const VkRect2D rect = scissor_on(sc);  // (what clear() will do: colour target 0 and its scale count too)
            return rect.extent.width == pass_w && rect.extent.height == pass_h && (same_bits(*val, 0) || same_bits(*val, 1));
        case CMD_END: case CMD_CALL: case CMD_SET_RENDER_TARGETS:
        case CMD_DRAW_ARRAYS: case CMD_DRAW_ELEMENTS: case CMD_DRAW_ARRAYS_INDIRECT: case CMD_DRAW_ELEMENTS_INDIRECT:
        case CMD_MULTI_DRAW_ARRAYS_INDIRECT_COUNT: case CMD_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT: return false;
        case CMD_JUMP: break;
        default: if (!cmd_in_pass(r->op)) return false;
        }
    }
}

// The next CMD_SET_RENDER_TARGETS from the mark at *next on (nvn.h LIST_MARKS), into called lists and back as exec_list
// goes. NULL: something else than draws and clears comes first, or the batch ends
static const CmdRec *next_targets(ListAt *at, int *deep, uint64_t *next) {
    for (;;) {
        ListAt *l = &at[*deep];
        const CmdRec *r = (const CmdRec *)(uintptr_t)*next;
        if (r) {
            *next = r->x[6];
            if (r->op == CMD_SET_RENDER_TARGETS) return r->x[5] ? NULL : r;
            if (r->op != CMD_CALL || *deep == 8) return NULL;
            at[++*deep] = (ListAt){(const uint64_t *)(const void *)r->extra, 0, r->x[0], *next, r->x[5] != 0};
            *next = 0;
        } else if (l->i < l->n) {
            r = (const CmdRec *)(uintptr_t)l->h[l->i++];
            if (r->op != CMD_BARRIER || r->x[6] != LIST_MARKS((uint64_t)(uintptr_t)r) || r->x[4]) return NULL;
            *next = r->x[5];
        } else {
            if (!*deep || l->loud) return NULL;
            *next = l->next, --*deep;
        }
    }
}

// From the clear being run on: does the game clear these layers of the pass's depth image, whole and all to one value
// (*val), before anything else can touch them? Until then only passes into the same images follow, one layer each and
// cleared before they draw. A draw in them can't read these layers: what it samples of its own targets is a copy of the
// first layer (which so has to be cleared by now) or nothing (resolve_feedback, texture_info)
static bool cleared_ahead(uint32_t left, float *val) {
    const CmdRec *r = (const CmdRec *)(uintptr_t)clear_rt;
    if (!r || r->x[5] || !clears_depth(clear_rec, st.scissor[0], val)) return false;
    ListAt at[10];
    memcpy(at, list_at, sizeof at);
    int deep = clear_deep;
    uint64_t next = r->x[6];
    RtState rt = st.rt;
    for (;;) {
        uint32_t in = 0;
        float v;
        layered_depth(&rt, &in);
        if (in & (in - 1)) return false;
        if (!(left &= ~in)) return true;
        if (left & 1) return false;
        if (!(r = next_targets(at, &deep, &next))) return false;
        rt_of(r, &rt);
        if (!same_but_layer(&rt, &st.rt) || !clears_depth((uint64_t)(uintptr_t)r + r->size, NULL, &v) || !same_bits(v, *val)) return false;
    }
}

// begin_pass, before the pass begins (w x h): clears all layers of its depth image at once if it can
static void clear_all_layers(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    uint32_t in = 0;
    TexBackend *b = layered_depth(&st.rt, &in);
    pass_deep = in;
    if (!b || !clear_rec || !layer_clear_on() || b->width != w || b->height != h || !(in & ~b->blank)) return;  // (blank: cleared with an earlier one)
    if (st.rt.has_dview && (st.rt.dview.setmask & 1) && st.rt.dview.base_level) return;  // (there a draw reads the image itself: resolve_feedback)
    int targets = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        const TexBackend *c = st.rt.color[i] ? st.rt.color[i]->backend : NULL;
        targets += st.rt.color[i] != NULL;
        if (c && (c->scalable || c->hd)) return;  // (its scale may be another one by the next pass, and the clears' size with it)
    }
    vp_sx = pass_sx, vp_sy = pass_sy, vp_ox = vp_oy = 0;  // (as clear does, for scissor_on)
    uint32_t all = (1u << b->layers) - 1;
    float val;
    if (targets > 4 || !cleared_ahead(all & ~b->blank, &val)) return;  // (4: as many as resolve_feedback looks at)
    if ((b->blank & all) && !same_bits(b->blank_val, val)) return;
    VkClearDepthStencilValue v = {val, 0};
    VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, b->layers};
    rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rg);
    vk_full_barrier(cb);
    b->blank = (uint8_t)all, b->blank_val = val;
    static int nlog;
    if (nlog++ < 4) LOG("[vk] shadow map %ux%u: its %u layers cleared at once\n", b->width, b->height, b->layers);
}

// The pass's depth is about to be cleared to val, whole or not. true: that would change nothing
static bool depth_layers_cleared(float val, bool whole) {
    uint32_t in;
    TexBackend *b = layered_depth(&st.rt, &in);
    if (!b) return false;
    if (!(in & ~b->blank) && same_bits(b->blank_val, val)) return layer_clear_on();
    b->blank &= (uint8_t)~in;
    if (!whole || b->width != pass_w || b->height != pass_h || (uint32_t)__builtin_popcount(in) != pass_layers) return false;
    if (!same_bits(b->blank_val, val)) b->blank = 0, b->blank_val = val;
    b->blank |= (uint8_t)in;
    return false;
}
static void depth_layers_drawn(void) {  // (a draw into the pass)
    TexBackend *b = st.rt.depth ? st.rt.depth->backend : NULL;
    if (b) b->blank &= (uint8_t)~pass_deep;
}

static bool heap_whole_userptr(void);
static void gtao_apply_pending(void);
static void sun_blur_pending(void);
static void water_apply_pending(void);
static void gtao_forget(NvnTexture *t);  // (vk_exec_texture_destroyed: the AO and water passes' saved targets)
static void planar_replay_pending(void);
static void planar_light_pending(void);
// A pass that only reads its depth image, stencil too: its draws may sample that image, no copy needed (resolve_feedback).
// depth_in_place: the draw that comes does. Whatever writes depth or stencil calls depth_written first, for a pass of its own
static bool pass_reads, depth_in_place;
static void depth_written(void) {
    depth_in_place = false;
    if (in_pass && pass_reads) st.rt_dirty = true;
}

static void begin_pass(void) {
    const bool reads = depth_in_place;
    depth_in_place = false;
    if (in_pass && !st.rt_dirty) return;
    vk_end_pass();
    sun_blur_pending();  // (the sun shadow mask just drawn: soft shadows' noise taken out)
    planar_replay_pending();  // (the G-buffer pass just ended: its draws again, mirrored - before a submission can come)
    planar_light_pending();   // (the lighting pass just ended: its draw again, on them)
    gtao_apply_pending();  // (the lighting pass just ended: its image times the ambient occlusion)
    water_apply_pending();  // (the water drawn: its reflections)
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
    else {
        // Submit the frame in chunks (as Metal, renderer.m begin_pass): the game puts a whole frame in one command
        // list and waits for its fence early in the next frame, so with one submission per list the GPU sat idle
        // while the list was translated, and the game's wait covered translation + GPU time - with the render thread
        // the translation left the game thread but came back as that wait. LARECOMP_CHUNK_PASSES=<n>: a submission
        // every n render passes (0 = one per list). Default 8 with the render thread (RTX 3080 Ti + i9, Field_11C:
        // gpu wait 0.6 -> 0.25 ms, game thread busy 3.4-3.5 ms vs 4.9 without the render thread); without it,
        // off (chunks cost that thread 0.1-0.3 ms there). Also off by default while the whole heap is one userptr
        // import (heap_whole_userptr): amdgpu checks all of its pages again on every submission, ~5 ms each for the
        // 3.2 GB heap, so ten chunks a frame cost ~50 ms (issue #92: RX 6800 XT, 12 fps at the title screen, where
        // 0c26936 - one submission per list - got 29-41).
        static int chunk = -1;
        static bool chunk_env;
        if (chunk < 0) {
            extern bool rq_on(void);
            const char *e = getenv("LARECOMP_CHUNK_PASSES");
            chunk_env = e != NULL;
            chunk = e ? atoi(e) : rq_on() ? 8 : 0;
        }
        int c = chunk;
        if (c > 0 && !chunk_env && heap_whole_userptr()) {  // (decided at boot: asked here, not cached before it)
            static bool logged;
            if (!logged) { logged = true; LOG("[vk] submission chunks off: the guest heap is one userptr import (AMD)\n"); }
            c = 0;
        }
        if (c > 0 && ++passes_in_sub >= c) renderer_submit();
    }
    st.rt_dirty = false;
    pass_reads = reads;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);  // passes, copies and dispatches see each other's results
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        // (color: the game's size for the target; drawn: what is rendered - the render scale applied, as the pass's area)
        const TexBackend *tb = t0 ? t0->backend : NULL;
        float dsx = tb && tb->scalable ? tb->sx : 1, dsy = tb && tb->scalable ? tb->sy : 1;
        gp_mark(cb, "pass: %d color %ux%u (drawn %.0fx%.0f) fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0,
                t0 ? t0->height : 0, t0 ? t0->width * dsx : 0, t0 ? t0->height * dsy : 0, t0 ? t0->format : 0,
                st.rt.depth ? "yes" : "no");
        if (!t0 && st.rt.depth && gp_n) {  // (depth only: shadow maps and the depth prepass, told apart by their size)
            const TexBackend *db = st.rt.depth->backend;
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, " %ux%u (image %ux%u) layer %d", st.rt.depth->width, st.rt.depth->height,
                     db ? db->width : 0, db ? db->height : 0, st.rt.has_dview && (st.rt.dview.setmask & 2) ? (int)st.rt.dview.min_layer : 0);
        }
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    uint32_t layers = UINT32_MAX;  // layered rendering: the fewest layers of any attachment
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        pass_whole(t);
        uint32_t nly;
        VkImageView v = vk_render_view(t, &st.rt.cview[i], st.rt.has_cview[i], &nly);
        TexBackend *b = t->backend;
        if (!v) continue;
        if (nly < layers) layers = nly;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        pass_color[i] = vk_view_format(b, pass_color[i]);  // (g_vk.lean_usage: the format the view really has)
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    // Bound color slots without a texture / view stay as VK_NULL_HANDLE attachments (legal), but Intel's Windows
    // driver for UHD 630 (Vulkan 1.3.215) crashes in vkCmdBeginRendering reading near a null pointer on the title
    // screen's first clear (issues #8, #46). Empty slots at the end are left out (pipelines and clears follow
    // pass_ncolor); one in the middle, or a pass with no attachment at all, is logged once for the next report.
    while (pass_ncolor && !ca[pass_ncolor - 1].imageView) pass_ncolor--;
    static bool logged_hole;
    for (uint32_t i = 0; i < pass_ncolor && !logged_hole; i++)
        if (!ca[i].imageView) {
            logged_hole = true;
            LOG("[vk] pass with an empty color slot %u of %u (texture %s)\n", i, pass_ncolor, st.rt.color[i] ? "without a view" : "none");
        }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_target(st.rt.depth);
        pass_whole(st.rt.depth);
        uint32_t nly;
        VkImageView v = vk_render_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, &nly);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            if (nly < layers) layers = nly;
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = reads ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            // (Dozen: a depth-only target in a combined depth + stencil image - the game's Z24 made D24S8 - is a
            // Direct3D depth-stencil view of both planes, and Dozen moved only the depth plane to DEPTH_WRITE: the
            // command list was refused. As the stencil attachment too, both planes go there; the pipelines test no
            // stencil, so nothing drawn changes)
            else if (g_vk.dozen && has_d && vkc_image_is_ds(b->image)) { sa = a; has_s = true; pass_stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) {
        pass_sx = pass_sy = 1; minw = minh = 16;
        static bool logged_none;
        if (!logged_none) logged_none = true, LOG("[vk] pass with no attachments (%d color slots bound)\n", st.rt.ncolor);
    }
    // A pass with depth / stencil but no color attachment gets a throwaway one on Intel (LARECOMP_VK_PLACEHOLDER_COLOR=0 /
    // 1 overrides): the UHD 630's Windows driver (Vulkan 1.3.215) crashes in the vkCmdBeginRendering after such a pass,
    // reading near a null pointer (issues #8, #46). Pipelines and clears follow pass_ncolor / pass_color as usual.
    static int placeholder = -1;
    if (placeholder < 0) {
        const char *e = getenv("LARECOMP_VK_PLACEHOLDER_COLOR");
        placeholder = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x8086;
    }
    bool placed = false;
    // The same driver on an Iris Xe (Vulkan 1.3.212) crashed there on an empty slot before a bound one ("empty color
    // slot 0 of 2", #88): on Intel such a hole gets a throwaway attachment too (R8, which the pipelines then take for
    // that slot: whatever the shader writes there is dropped), and so does a pass with no attachment at all
    if (placeholder && (layers == UINT32_MAX || layers == 1)) {  // (the placeholder has one layer: not in a layered pass)
        for (uint32_t i = 0; i < pass_ncolor; i++) {
            if (ca[i].imageView) continue;
            VkImageView v = vk_dummy_color_view(minw, minh, pass_samples);
            if (!v) break;
            ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
            pass_color[i] = VK_FORMAT_R8_UNORM;
            placed = true;
        }
    }
    if (placeholder && !pass_ncolor) {
        VkImageView v = vk_dummy_color_view(minw, minh, pass_samples);
        if (v) {
            ca[0] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
            pass_color[0] = VK_FORMAT_R8_UNORM;
            pass_ncolor = 1;
            placed = true;
        }
    }
    pass_w = minw; pass_h = minh;
    pass_layers = layers == UINT32_MAX ? 1 : layers;
    // (Dozen: a pass over several layers is one layer. Its shaders can't pick the layer (no shaderOutputLayer:
    // translate.c drops the write), and Dozen's barriers for a 3D target's slices - Z-A draws a 64x64x6 one - name
    // subresources Direct3D 12 doesn't have (a 3D texture's are its levels only): the command list was refused)
    if (g_vk.dozen && !maxwell_output_layer && getenv("LARECOMP_VK_DOZEN_ONE_LAYER")) pass_layers = 1;  // (test: the old cut)
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = pass_layers,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = pass_ncolor ? ca : NULL,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    // LARECOMP_VK_LOG_PASSES=<n> (default 300 with =1): each of the first n passes before it begins - an Intel crash
    // inside vkCmdBeginRendering (issues #8, #46) ends the log on the pass the driver choked on
    static long log_passes = -1;
    if (log_passes < 0) {
        log_passes = getenv("LARECOMP_VK_LOG_PASSES") ? atol(getenv("LARECOMP_VK_LOG_PASSES")) : 0;
        if (log_passes == 1) log_passes = 300;
    }
    if (log_passes > 0) {
        log_passes--;
        LOG("[vk] pass %ux%u: %u color", minw, minh, pass_ncolor);
        for (uint32_t i = 0; i < pass_ncolor; i++) {
            TexBackend *b = !placed && st.rt.color[i] ? st.rt.color[i]->backend : NULL;
            LOG(" [%u: fmt %d view %s %s", i, pass_color[i], ca[i].imageView ? "yes" : "none", placed ? "placeholder"
                : ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "load");
            // (the image under it: its own format, size, levels / layers, samples; the view's first level and layer)
            if (b) LOG(", image fmt %d %ux%u lv %u ly %u s %u, view lv %u ly %u", b->format, b->width, b->height, b->levels,
                       b->layers, b->samples, st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0,
                       st.rt.has_cview[i] && (st.rt.cview[i].setmask & 2) ? st.rt.cview[i].min_layer : 0);
            LOG("]");
        }
        if (has_d || has_s)
            LOG(", depth %s fmt %d, stencil %s fmt %d (same view %s, layout %d, load op %d / %d)", has_d ? "yes" : "no",
                pass_depth, has_s ? "yes" : "no", pass_stencil, has_d && has_s && da.imageView == sa.imageView ? "yes" : "no",
                has_d ? da.imageLayout : sa.imageLayout, has_d ? da.loadOp : -1, has_s ? sa.loadOp : -1);
        else LOG(", no depth / stencil");
        LOG(", samples %u\n", pass_samples);
    }
    clear_all_layers(cb, minw, minh);
    rec_CmdBeginRendering(cb, &ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
    subr_now.passes++, subr_now.w = pass_w, subr_now.h = pass_h, subr_now.ncolor = pass_ncolor;
    subr_now.color0 = (uint32_t)pass_color[0], subr_now.depth = (uint32_t)pass_depth;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_on(const int32_t s[4]) {  // (the game's scissor s in the pass, with its scale)
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = s[0], y = s[1], sw = s[2], sh = s[3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}
static VkRect2D scissor_rect(void) { return scissor_on(st.scissor[0]); }

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    rec_CmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    rec_CmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])
// The dynamic states the pipelines take: without extended dynamic state 1 / 2 (vk.h VkCompat), their states (DYN[7..14],
// DYN[15..16]) go into the pipelines instead.
// (made once, but by whichever builds come first - Pokémon Z-A's startup shader preparation starts dozens on the
// workers at once: each fills its own copy and stores the same values, then the count. The shared count it counted up
// before ran past the array when two threads filled it together - garbage dynamic states, an NVIDIA driver crash in
// vkCreateGraphicsPipelines about 1 start in 6)
static const VkDynamicState *dyn_states(uint32_t *n) {
    static VkDynamicState d[NDYN];
    static _Atomic uint32_t nd;
    uint32_t c = atomic_load(&nd);
    if (!c) {
        VkDynamicState t[NDYN];
        for (uint32_t i = 0; i < NDYN; i++)
            if (!(g_vkc.no_eds1 && i >= 7 && i <= 14) && !(g_vkc.no_eds2 && i >= 15)) t[c++] = DYN[i];
        memcpy(d, t, sizeof t);
        atomic_store(&nd, c);
    }
    *n = c;
    return d;
}

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    rec_CmdSetDepthBias(cb, 0, 0, 0);
    rec_CmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    rec_CmdSetBlendConstants(cb, bc);
    rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    rec_CmdSetCullMode(cb, VK_CULL_MODE_NONE);
    rec_CmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    rec_CmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rec_CmdSetDepthTestEnable(cb, VK_FALSE);
    rec_CmdSetDepthWriteEnable(cb, VK_FALSE);
    rec_CmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    rec_CmdSetStencilTestEnable(cb, VK_FALSE);
    rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    rec_CmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

// This AMD driver draws nothing from a pipeline with fixed vertex input while dynamic vertex input is enabled.
// These triangles are generated from gl_VertexIndex and have no attributes, so the dynamic state is an empty layout.
// Without it the movie and the upscaler present uninitialised memory (red noise) while the audio plays.
static void fullscreen_vertex_dyn(VkDynamicState *dyn, uint32_t *n, uint32_t cap) {
    if (g_vk.vids && *n < cap) dyn[(*n)++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
}
static void fullscreen_vertex_bind(VkCommandBuffer cb) {
    if (!g_vk.vids) return;
    VkVertexInputBindingDescription2EXT b = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
    VkVertexInputAttributeDescription2EXT a = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
    rec_CmdSetVertexInputEXT(cb, 0, &b, 0, &a);
    ss_forget();  // the next game draw must set its own layout again
}

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    if (g_vkc.no_eds1) {  // (what clear() sets as dynamic state otherwise)
        ds.depthTestEnable = ds.depthWriteEnable = depth, ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        ds.stencilTestEnable = stencil;
        ds.front = ds.back = (VkStencilOpState){VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                                                VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0};
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    }
    uint32_t ndyn;
    const VkDynamicState *dyns = dyn_states(&ndyn);  // (Vulkan 1.2 without extended dynamic state: fewer)
    VkDynamicState dyn[NDYN + 1];
    memcpy(dyn, dyns, ndyn * sizeof *dyn);
    fullscreen_vertex_dyn(dyn, &ndyn, NDYN + 1);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    if (depth || stencil) depth_written();
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (index < 0 && depth && depth_layers_cleared(dval, rect.extent.width == pass_w && rect.extent.height == pass_h)) return;
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, pass_layers};
        if (n) rec_CmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { rec_CmdSetDepthTestEnable(cb, VK_TRUE); rec_CmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        rec_CmdSetStencilTestEnable(cb, VK_TRUE);
        rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    rec_CmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
typedef struct Prog {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    uint8_t *copy[2];           // (until it is translated; a draw's program) the code as it was when the program got its key
    bool own;                   // (render thread) in own_progs: draws with the same code at other addresses share it
    struct Prog *prep_same;     // (shader preparation, under prep_lock) the program its records' pipelines are for: this one isn't built
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkShaderModule fs_late;  // (lazy chunks) fs without early fragment tests, for alpha to coverage pipelines; or NULL
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    VkDescriptorSetLayout set_layout[3];  // [2] (compute: [1]): the heap chunk set (gmem_chunk_layout)
    VkPipelineLayout layout;
    bool vs_uses_vid;
    // fs_reads(), for the fragment stage's t<n> (bit n): read by texel at most at the pixel drawn / not sampled or gathered
    bool fs_looked;
    uint64_t fs_own_texel, fs_no_sample;
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    uint64_t prep_vh, prep_fh;  // (prepared programs: their code hashes, for LARECOMP_PREP_CHECK)
    uint64_t bin_fs, bin_hash;  // (render thread) draw_'s hash of the fragment shader's first bytes, and the address it was taken at
    uint64_t hash[2];           // the stages' code hashes (a compiler crash names them: device.c vk_compile_crash_note)
    ShaderFp fp[2];             // (stale-program detector, shader_prep.h; compute: [0]; touched by the replay only)
    struct PipeMemo *pmemo;     // (render thread) draw_'s pipeline key memo for this program
    bool reuse;                 // set reuse (stage_set): some uniform buffers are dynamic, sets are kept while their contents repeat
    struct SetCache *scache[2]; // (render thread) stage_set's last set per set index
    struct PrepPipe *prep_wait; // (shader preparation, under prep_lock) its records' pipelines, queued once it is built
    void *twin;                 // (render thread) the same program with a few lines of ours in its fragment shader (twin_of), a Prog
    bool twin_none;             // it has none: not a shader we know how to change
    uint8_t twin_kind;          // (a twin) which: TWIN_LIGHT's textures past fi's own are lit_view's
    int contact_mask;           // (the lighting) its fragment texture that is the game's half-size sun shadow mask; -1: not found
    bool refl_part;             // (the lighting) its twin knows its reflections (refl_patch)
    void *mv_prev;              // (render thread) the program whose vertex set holds last frame's buffers (objmv_prev), a Prog; mostly this one
} Prog;
static void fullcap_draw(Prog *pr, CmdRec *r, bool indexed, uint32_t inst, int ndraw, bool gpu_params);  // (full capture)
static void fullcap_before(void);  // (full capture: the targets just before a draw)
static void fullcap_dispatch(bool after, uint32_t gx, uint32_t gy, uint32_t gz);  // (full capture: a dispatch)

// ---- descriptor set reuse (graphics programs; port of vk-draw-cpu-2 d50bbce)
// Every draw allocated and wrote two descriptor sets (~20 descriptors) although most repeat the previous draw's of
// the same program: the textures and samplers are the same, and the uniform buffers are copies in the same transient
// ring buffer at new offsets. With the uniform buffers that move per draw declared dynamic (their offsets go to
// vkCmdBindDescriptorSets), the set's contents (buffers, ranges, views, samplers) repeat, so stage_set keeps the last
// set of each program and set index and binds it again while what it would write is identical. A kept set belongs to
// the pending submission (its pools are reset with the slot) and to the current view generation; buffers bound in
// sets are destroyed deferred (after the submissions using them), or at a reboot (ds_gen).
// LARECOMP_VK_NO_SET_REUSE=1: no dynamic buffers, a new set per draw, as before.
static int set_reuse = -1;
static uint32_t ds_gen;  // bumped when a buffer bound in sets may be destroyed at once (reboot)
static bool set_reuse_on(void) {
    if (set_reuse < 0) set_reuse = getenv("LARECOMP_VK_NO_SET_REUSE") == NULL;
    return set_reuse;
}
static bool is_ubo(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; }
// Up to the device's limit for the whole pipeline layout (8 or more; NVIDIA 15, AMD 16), the uniform buffers whose
// copies move most: the game's constant buffers (bindings 2-16), the scale table (18), the driver constants (0), the
// tint (19), then the compiler constants (1: one copy per submission). (Build workers: before the program is ready.)
static void mark_dynamic(Prog *p) {
    if (!set_reuse_on()) return;
    uint32_t lim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, n = 0;
    if (lim > 32) lim = 32;
    static const int8_t tier_of[20] = {2, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 1, 3};
    for (int tier = 0; tier <= 4; tier++)
        for (int i = 0; i < p->nbinds && n < lim; i++) {
            VkBindingInfo *b = &p->binds[i];
            if (b->set > 1 || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->binding >= 20 || tier_of[b->binding] != tier) continue;
            b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            n++;
        }
    p->reuse = true;
    static _Atomic int logged, logged_left;  // (the limit once; programs left with static buffers: the first 4)
    int left = 0;
    for (int i = 0; i < p->nbinds; i++) left += p->binds[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && p->binds[i].set <= 1;
    if (!atomic_exchange(&logged, 1) || (left && atomic_fetch_add(&logged_left, 1) < 4))
        LOG("[vk] set reuse: %u dynamic uniform buffers allowed; a program with %u dynamic, %d left static\n", lim, n, left);
}

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    bool gm = gc_shift && ((p->vi && p->vi->uses_gmem) || (p->fi && p->fi->uses_gmem));
    if (gm) p->set_layout[nsets++] = gmem_chunk_layout();
    // (lazy chunks, vertex / fragment: the storage buffers' chunks as push constants, shader.h GMEM_DIRECT_MAX)
    VkPushConstantRange gd = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 * GMEM_DIRECT_MAX};
    bool direct = gm && gc_lazy && s1 == VK_SHADER_STAGE_FRAGMENT_BIT;
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout, .pushConstantRangeCount = direct ? 1 : 0,
                                     .pPushConstantRanges = direct ? &gd : NULL};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!ENV("LARECOMP_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

void slow_note_build(const char *what, uint64_t ns);  // (slowframe.h: the slow-frame log's counts; every build,
void slow_note_cache_hit(void);                       // and the pipelines the driver's cache had)
ShaderInfo *slow_translate(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key);
#define maxwell_translate slow_translate  // (the translations below: counted and timed for the slow-frame log)
#define SLOW_FEEDBACK(info) VkPipelineCreationFeedback fb_ = {0}; VkPipelineCreationFeedbackCreateInfo fbi_ = \
    {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = (info).pNext, .pPipelineCreationFeedback = &fb_}; \
    if (g_vk.pipe_feedback) (info).pNext = &fbi_
#define SLOW_FEEDBACK_HIT() do { if (fb_.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) slow_note_cache_hit(); } while (0)

// A build the driver takes over a second for is logged with its shaders: draws and dispatches are skipped until it
// is done, which looked like a rendering bug (the chain chomps' compute with the heap in chunks: never ready).
static void slow_build(uint64_t t0, const char *what, uint64_t code0, uint64_t code1) {
    slow_note_build(what, SDL_GetTicksNS() - t0);
    uint64_t ms = (SDL_GetTicksNS() - t0) / 1000000;
    if (ms < 1000) return;
    static int n;
    if (n++ < 40) LOG("[shader] slow build: %s %llx %llx took %llu ms\n", what, (unsigned long long)code0, (unsigned long long)code1, (unsigned long long)ms);
}

// A fragment shader the translator gave early fragment tests (lazy chunks, translate.c glsl_early_tests): removes the
// OpExecutionMode EarlyFragmentTests (in place; true if there was one). Alpha to coverage drops samples after the
// shader, and with early tests their depth / stencil would already be written: those pipelines take this module.
static bool spirv_strip_early_tests(uint32_t *w, size_t *nwords) {
    for (size_t i = 5; i < *nwords;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xFFFF;
        if (!n || i + n > *nwords) return false;
        if (op == 54) return false;  // OpFunction: past the execution modes
        if (op == 16 && n == 3 && w[i + 2] == 9) {  // OpExecutionMode %main EarlyFragmentTests
            memmove(w + i, w + i + n, (*nwords - i - n) * sizeof *w);
            *nwords -= n;
            return true;
        }
        i += n;
    }
    return false;
}

static void compile_program(void *arg) {
    Prog *p = arg;
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("modules vs/fs", p->code[0] ? p->code[0] : p->prep_vh, p->code[1] ? p->code[1] : p->prep_fh);
    size_t nv = 0, nf = 0;
    uint32_t *sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
    uint32_t *sf = sv ? vk_glsl_to_spirv(p->fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
    if (!sv || !sf) { free(sv); free(sf); atomic_store(&p->state, 2); build_end(bs); return; }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    if (spirv_strip_early_tests(sf, &nf)) p->fs_late = vk_module(sf, nf);
    free(sv);
    free(sf);
    mark_dynamic(p);
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    atomic_fetch_add(&stat_compiles, 1);
    if (!p->vs || !p->fs) LOG("[shader] vs/fs %llx %llx: shader module creation failed\n", (unsigned long long)p->code[0], (unsigned long long)p->code[1]);
    atomic_fetch_add(&builds_done, 1);
    atomic_store(&p->state, p->vs && p->fs ? 1 : 2);
    build_end(bs);
    slow_build(t0, "modules vs/fs", p->code[0], p->code[1]);
}

// The guest memory window that shader global memory, the vertex cache and the texture upload checks cover: the heap
// (SetHeapSize), or for a game on the SDK's virtual address memory, which has no heap (Pokémon Legends Z-A), its
// largest physical memory region (svcMapPhysicalMemory, at most HEAP_MAX). Picked once, at first use: shaders bake
// the base in. Under the overlap a physical window also takes the storage copies' ring right after the region
// (kernel_phys_ring; snap_on): the copies must be guest addresses inside what shaders address, and with no heap
// there was no ring - Z-A's overlap ran without storage copies ("snap 0KB/0"), the CPU's rewrite of what its culling
// compute reads landing while the GPU read it: garbage indirect draws, a ring timeout at a big scene change on the Deck.
typedef struct { uint64_t base, max, ring; bool phys; } GWin;  // (ring: the copies' offset in the window, 0: none)
static GWin gwin_ = {HEAP_BASE, HEAP_MAX, 0, false};
#define GWIN_RING (65ull << 20)  // (= SNAP_RING, below)
static atomic_bool gwin_done;
static void gwin_pick(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!atomic_load(&gwin_done)) {
        uint64_t a = 0, sz = kernel_phys_largest(&a);
        const char *force = ENV("LARECOMP_GWIN");  // (debug) <base hex>:<size hex>
        if (force) {
            unsigned long long fb = 0, fs = 0;
            sscanf(force, "%llx:%llx", &fb, &fs);
            gwin_ = (GWin){fb, fs, 0, true};
            plat_commit(fb, fs);  // (the host import needs every page committed)
            LOG("[vk] guest memory window forced: %llx +%llx\n", fb, fs);
            atomic_store(&gwin_done, true);
        } else if (kernel_heap_size()) atomic_store(&gwin_done, true);
        else if (sz >= (64ull << 20)) {
            gwin_ = (GWin){a, sz < HEAP_MAX ? sz : HEAP_MAX, 0, true};
            uint64_t roff = (gwin_.max + 0xFFFF) & ~0xFFFFull;  // (minImportedHostPointerAlignment: 64 KB at most)
            // (reserved unless the overlap or the copies are turned off: overlap_on would look at the page tables,
            // which ask the window - this. Unused, it costs only addresses the game never maps)
            const char *e = getenv("LARECOMP_OVERLAP_SNAP"), *ov = getenv("LARECOMP_GPU_OVERLAP");
            if (sz <= HEAP_MAX && (!e || atoi(e) != 0) && (!ov || atoi(ov) != 0) && roff + GWIN_RING <= HEAP_MAX &&
                kernel_phys_ring(a + roff, GWIN_RING))
                gwin_.ring = roff, gwin_.max = roff + GWIN_RING;
            LOG("[vk] guest memory window: physical memory %llx +%llx (no heap)%s\n", (unsigned long long)a,
                (unsigned long long)sz, gwin_.ring ? ", the storage copies' ring right after it" : "");
            atomic_store(&gwin_done, true);
        }
    }
    pthread_mutex_unlock(&lock);
}
static inline const GWin *gwin(void) {
    if (__builtin_expect(!atomic_load_explicit(&gwin_done, memory_order_acquire), 0)) gwin_pick();
    return &gwin_;
}
#define gwin_base (gwin()->base)
#define gwin_max (gwin()->max)
// bytes of the window the game has set up: the heap size, or the whole physical region
static uint64_t gwin_want(void) { return gwin()->phys ? gwin_.max : kernel_heap_size(); }

static void gmem_window_get(uint64_t *lo, uint64_t *len);  // (the guest-heap import window, below)
// The translator's window for this thread's next translations (translate.c: per thread)
static void translate_globals_set(void) {
    maxwell_tint = g_game_is_la;  // (Z-A translates nothing before its boot has set it: renderer_prepare_begin)
    uint64_t wl, wn;
    gmem_window_get(&wl, &wn);
    maxwell_gmem_base = gwin_base + wl, maxwell_gmem_size = wn;
    maxwell_gmem_chunk_shift = gmem_chunk_shift();
    // (translate.c maxwell_gmem_bda) compute shaders by the import's device address: the windows of one import with an
    // address (AMD: g_vk.gmem_addr), starting where the shaders' offsets do. LARECOMP_VK_CS_BDA=0: the windows; =1 on
    // any GPU with windows.
    extern bool maxwell_gmem_bda;
    extern uint64_t g_gmem_va, g_gmem_guest;
    static int on = -1;
    if (on < 0) { const char *e = ENV("LARECOMP_VK_CS_BDA"); on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x1002; }
    extern bool maxwell_gmem_lazy;
    maxwell_gmem_bda = on && !maxwell_gmem_lazy && maxwell_gmem_chunk_shift && g_gmem_va && g_gmem_guest == maxwell_gmem_base;
}
// Translates both stages (false: failed, logged)
static bool translate_program_now(Prog *p) {
    translate_globals_set();
    const uint8_t *src[2];
    for (int i = 0; i < 2; i++) src[i] = p->copy[i] ? p->copy[i] : (const uint8_t *)(uintptr_t)p->code[i];
    p->vi = maxwell_translate(src[0], p->cmax[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = src[1] ? maxwell_translate(src[1], p->cmax[1], STAGE_FRAGMENT, &p->fkey)
                           : maxwell_empty_fragment();
    }
    if (ENV("LARECOMP_DUMP_GLSL")) {  // (debug) build/glsl/<code address>.{vert,frag}[.asm]: source and disassembly
        mkdir("build/glsl", 0755);
        for (int sg = 0; sg < 2; sg++) {
            ShaderInfo *si = sg ? p->fi : p->vi;
            if (!p->code[sg]) continue;
            char path[96];
            snprintf(path, sizeof path, "build/glsl/%llx.%s", (unsigned long long)p->code[sg], sg ? "frag" : "vert");
            FILE *f = fopen(path, "wb");
            if (f) { if (si && si->msl) fputs(si->msl, f); fclose(f); }
            strcat(path, ".asm");
            if ((f = fopen(path, "wb"))) {
                maxwell_disassemble((const uint8_t *)(uintptr_t)p->code[sg], p->cmax[sg], sg ? STAGE_FRAGMENT : STAGE_VERTEX, f);
                fclose(f);
            }
        }
    }
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        atomic_store(&p->state, 2);
        return false;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        atomic_store(&p->state, 2);
        return false;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    slots_note(p->hash[0], p->vi), slots_note(p->hash[1], p->fi);
    return true;
}

static void translate_program(void *arg) {
    Prog *p = arg;
    pthread_mutex_lock(&translate_lock);  // (the render thread translates as well - run_queued_now)
    bool ok = translate_program_now(p);
    pthread_mutex_unlock(&translate_lock);
    for (int i = 0; i < 2; i++) free(p->copy[i]), p->copy[i] = NULL;
    if (!ok) return;
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    run_job(compile_program, p, &p->state);
}

// The code at a shader's address, in brief: its length (to the end of its constants) and four of its words. Programs
// are looked up by code address, and nothing checked that the code there was still the one they were built from - a
// game can load other shaders where old ones were (upstream LAS Recomp's stale-program detector, c93564d, logs it).
// The fingerprint is part of the lookup: other code, its own program (the same code again finds its translation in
// cache/maxwell); "[shader] code changed" says when it happens.
static uint64_t code_fp(const NvnShaderStage *s) {
    uint32_t len = s->const_offset ? s->const_offset + s->const_size : 0;
    if (!s->code_addr || len < 4) return 0;
    const uint32_t *c = (const uint32_t *)(uintptr_t)s->code_addr;
    uint32_t n = len / 4, w[5] = {len, c[n > 0x20 ? 0x20 : 0], c[n / 3], c[2 * (n / 3)], c[n - 1]};
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 5; i++) { h ^= w[i]; h *= 0x100000001B3ull; }
    return h;
}
// A new program's code: logged when the address held other code before (render thread)
static void note_code(const NvnShaderStage *s, uint64_t fp, const char *stage) {
    static struct { uint64_t addr, fp; } seen[8192];
    if (!s->code_addr) return;
    uint32_t i = (uint32_t)(s->code_addr >> 4) & 8191;
    for (int probe = 0; seen[i].addr && seen[i].addr != s->code_addr; i = (i + 1) & 8191)
        if (++probe == 64) return;  // (full here: not noted)
    static int n;
    if (seen[i].addr && seen[i].fp != fp && n++ < 40)
        LOG("[shader] code changed at %llx (%s): a new program\n", (unsigned long long)s->code_addr, stage);
    seen[i].addr = s->code_addr, seen[i].fp = fp;
}

// ================================================================== prepared objects (shader_prep.h)
// Built before the game from the shipped variant list; found by content (code hashes + keys) at first use, as code
// addresses differ from run to run. Kept for the whole process (reboots included), or let go once built on a PC with
// little RAM (prep_release). prep_lock guards the tables.
static pthread_mutex_t prep_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint64_t key; void *obj; } PrepEnt;
static PrepEnt *prep_progs, *prep_pipes, *prep_cs;  // program / pipeline / compute content key -> Prog / Pipe / CsProg
static size_t prep_progs_cap, prep_pipes_cap, prep_cs_cap, prep_progs_n, prep_pipes_n, prep_cs_n;
static _Atomic int prep_pending;

static void *prep_get(PrepEnt *t, size_t cap, uint64_t key) {
    if (!cap) return NULL;
    if (!key) key = 1;
    for (size_t j = key & (cap - 1); t[j].key; j = (j + 1) & (cap - 1))
        if (t[j].key == key) return t[j].obj;
    return NULL;
}
static void prep_put(PrepEnt **t, size_t *cap, size_t *n, uint64_t key, void *obj) {
    if (!key) key = 1;
    if (*n * 2 >= *cap) {
        size_t nc = *cap ? *cap * 2 : 1024;
        PrepEnt *nt = calloc(nc, sizeof *nt);
        for (size_t i = 0; i < *cap; i++)
            if ((*t)[i].key) {
                size_t j = (*t)[i].key & (nc - 1);
                while (nt[j].key) j = (j + 1) & (nc - 1);
                nt[j] = (*t)[i];
            }
        free(*t);
        *t = nt, *cap = nc;
    }
    size_t j = key & (*cap - 1);
    while ((*t)[j].key && (*t)[j].key != key) j = (j + 1) & (*cap - 1);
    if (!(*t)[j].key) (*n)++;
    (*t)[j] = (PrepEnt){key, obj};
}
#define PREP_GET(tab, key) ({ pthread_mutex_lock(&prep_lock); void *o_ = prep_get(tab, tab##_cap, key); pthread_mutex_unlock(&prep_lock); o_; })
#define PREP_PUT(tab, key, obj) do { pthread_mutex_lock(&prep_lock); prep_put(&tab, &tab##_cap, &tab##_n, key, obj); pthread_mutex_unlock(&prep_lock); } while (0)

static uint64_t prog_content_key(uint64_t vh, uint64_t fh, const ShaderKey *vkey, const ShaderKey *fkey) {
    uint64_t h = 0xcbf29ce484222325ull;
    const uint64_t c[2] = {vh, fh};
    const uint8_t *b = (const uint8_t *)c;
    for (size_t i = 0; i < sizeof c; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    b = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    // (the fragment stage's sampler kinds too: without them a draw sampling a stencil or integer texture found the prepared
    // program, always built with float samplers - invalid in Vulkan, and what the battle effects' GPU faults came from: the
    // prepared ones have none of these bits, so it now builds its own at first use, #63 #92 #93)
    const uint32_t sl[2] = {fkey->stencil_slots, fkey->sint_slots};
    b = (const uint8_t *)sl;
    for (size_t i = 0; i < sizeof sl; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static PrepEnt *own_progs;  // (render thread) the programs the draws made, by content; emptied at a reboot (vk_exec_reset)
static size_t own_progs_cap, own_progs_n;
static Prog *own_new[256];  // (render thread) of these, the ones made before their shaders' slots were known
static int own_new_n;
static void own_settle(void) {  // the ones translated since: under the key a later draw looks for
    for (int i = 0; i < own_new_n;) {
        Prog *p = own_new[i];
        if (atomic_load(&p->state) == 0) { i++; continue; }
        ShaderKey v = p->vkey, f = p->fkey;
        key_slots_mask(&v, p->hash[0]), key_slots_mask(&f, p->hash[1]);
        const uint64_t ck = prog_content_key(p->hash[0], p->hash[1], &v, &f);
        if (!prep_get(own_progs, own_progs_cap, ck)) prep_put(&own_progs, &own_progs_cap, &own_progs_n, ck, p);
        own_new[i] = own_new[--own_new_n];
    }
}
// p was made for the same code at another address, and it failed: np tries for itself, as each address did before
static bool own_failed(const Prog *p, const NvnProgram *np) {
    return p->own && atomic_load(&p->state) == 2 && (p->code[0] != np->stages[0].code_addr || p->code[1] != np->stages[1].code_addr);
}

// The caches of programs and pipelines by key (get_program_, draw_): open addressing, doubled at half full. They were
// fixed at 4096 / 8192 entries and never emptied: a long session filled them (Pokémon Z-A, ~29 minutes in, a new
// area's shaders) and the next new key probed forever - the render thread spun, the game froze. (Render thread only.)
typedef struct { uint64_t key; void *val; } KvEnt;
typedef struct { KvEnt *t; uint32_t cap, n; } KvTab;
static KvEnt *kv_find(KvTab *k, uint64_t key) {  // key's entry, or the empty one it would take (key != 0)
    if (!k->cap) {  // (LARECOMP_VK_KV_START=<power of 2> (test): a small start, the growth exercised in any run)
        static uint32_t start;
        if (!start) start = ENV("LARECOMP_VK_KV_START") ? (uint32_t)atoi(ENV("LARECOMP_VK_KV_START")) : 4096;
        if (start < 16 || (start & (start - 1))) start = 4096;  // (the probe masks with cap - 1)
        k->cap = start, k->t = calloc(k->cap, sizeof *k->t);
    }
    uint32_t i = (uint32_t)(key ^ (key >> 31)) & (k->cap - 1);
    while (k->t[i].key && k->t[i].key != key) i = (i + 1) & (k->cap - 1);
    return &k->t[i];
}
static void kv_set(KvTab *k, KvEnt *e, uint64_t key, void *val) {  // e: kv_find's for key, no kv_find of k since
    if (!e->key) {
        if ((k->n + 1) * 2 > k->cap) {
            KvEnt *old = k->t;
            uint32_t oc = k->cap;
            k->cap *= 2, k->t = calloc(k->cap, sizeof *k->t);
            for (uint32_t i = 0; i < oc; i++) if (old[i].key) *kv_find(k, old[i].key) = old[i];
            free(old);
            e = kv_find(k, key);
        }
        k->n++;
    }
    e->key = key, e->val = val;
}
static void kv_clear(KvTab *k) { if (k->t) memset(k->t, 0, k->cap * sizeof *k->t); k->n = 0; }
static KvTab prog_kv;

static void prog_fp_check(Prog *p, NvnProgram *np) {  // (the lookups below are by code address: shader_prep.h)
    shader_fp_check(&p->fp[0], &np->stages[0], "vs");
    shader_fp_check(&p->fp[1], &np->stages[1], "fs");
}

// Key memo: draws mostly repeat the program and pipeline state of a recent draw. draw_ compares the inputs of the
// program lookup with the previous lookup's, and those of the pipeline lookup with the last ones of that program
// (plain compares of everything the keys are made from), and reuses the answer instead of hashing the program key
// byte by byte and filling + hashing the ~700-byte PipeKey. The answers are the objects the tables give. key_gen:
// bumped by vk_exec_reset (tables cleared). LARECOMP_VK_NO_KEY_MEMO=1: off.
static int key_memo = -1;
static uint32_t key_gen = 1;
static bool key_memo_on(void) {
    if (key_memo < 0) key_memo = getenv("LARECOMP_VK_NO_KEY_MEMO") == NULL;
    return key_memo;
}

static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey);
static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    // (everything get_program_'s key holds of the fragment key: its render target kinds and its integer texture slots -
    // the slots were left out, so a draw that changed only them reused the previous draw's variant and sampled a
    // stencil / integer texture through a float sampler, or the other way round)
    static struct { uint64_t code[2], fp[2]; ShaderKey vkey; uint8_t rt[8]; uint32_t stencil, sint, gen; Prog *prog; } m;
    bool on = key_memo_on();
    // (the code fingerprints too: other code at the same address is another program - code_fp)
    uint64_t fp0 = code_fp(&np->stages[0]), fp1 = code_fp(&np->stages[1]);
    if (on && m.prog && m.gen == key_gen && (np->stage_mask & 3) == 3 && m.code[0] == np->stages[0].code_addr &&
        m.code[1] == np->stages[1].code_addr && m.fp[0] == fp0 && m.fp[1] == fp1 && !memcmp(&m.vkey, vkey, sizeof *vkey) &&
        !memcmp(m.rt, fkey->rt_kind, 8) && m.stencil == fkey->stencil_slots && m.sint == fkey->sint_slots) {
        prof_prog_memo++;
        return m.prog;
    }
    Prog *p = get_program_(np, vkey, fkey);
    if (on && p) {
        m.code[0] = np->stages[0].code_addr; m.code[1] = np->stages[1].code_addr; m.fp[0] = fp0; m.fp[1] = fp1;
        m.vkey = *vkey; memcpy(m.rt, fkey->rt_kind, 8); m.stencil = fkey->stencil_slots; m.sint = fkey->sint_slots;
        m.gen = key_gen; m.prog = p;
    }
    return p;
}

static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    if (!(np->stage_mask & 1)) return NULL;  // (no fragment stage: depth only - maxwell_empty_fragment)
    uint64_t h = 0xcbf29ce484222325ull, fp[2];
    for (int i = 0; i < 2; i++) {
        uint64_t a = np->stages[i].code_addr;
        fp[i] = code_fp(&np->stages[i]);
        for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; }
        for (int k = 0; k < 8; k++) { h ^= (fp[i] >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; }
    }
    const uint8_t *vb = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= vb[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    for (int k = 0; k < 4; k++) { h ^= (fkey->stencil_slots >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; }
    for (int k = 0; k < 4; k++) { h ^= (fkey->sint_slots >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; }
    if (!h) h = 1;
    KvEnt *slot = kv_find(&prog_kv, h);
    if (slot->key && !own_failed(slot->val, np)) {
        prog_fp_check(slot->val, np);
        return slot->val;
    }
    ShaderKey vk1 = *vkey, fk1 = *fkey;
    uint64_t own = 0;
    const uint64_t vh = shader_stage_hash(&np->stages[0]), fh = shader_stage_hash(&np->stages[1]);
    {   // prepared before the game (the same code and keys)
        key_slots_mask(&vk1, vh), key_slots_mask(&fk1, fh);
        vkey = &vk1, fkey = &fk1;
        uint64_t ck = prog_content_key(vh, fh, vkey, fkey);
        Prog *pp = vh && fh && prep_progs_n ? PREP_GET(prep_progs, ck) : NULL;
        if (!pp && vh && fh && prep_progs_n && (fkey->stencil_slots || fkey->sint_slots)) {
            ShaderKey f0 = *fkey;
            f0.stencil_slots = f0.sint_slots = 0;
            static int nlog;
            if (PREP_GET(prep_progs, prog_content_key(vh, fh, vkey, &f0)) && nlog++ < 20)
                LOG("[shader] prepared program %016llx %016llx not used: this draw samples stencil / integer textures (%#x, %#x)\n",
                    (unsigned long long)vh, (unsigned long long)fh, fkey->stencil_slots, fkey->sint_slots);
        }
        if (pp) {
            kv_set(&prog_kv, slot, h, pp);
            prog_fp_check(pp, np);
            return pp;
        }
        if (vh && fh) {  // or made by a draw that differs only in what the shaders don't sample
            own = ck;
            own_settle();
            if ((pp = prep_get(own_progs, own_progs_cap, own)) && !own_failed(pp, np)) {
                kv_set(&prog_kv, slot, h, pp);
                prog_fp_check(pp, np);
                return pp;
            }
        }
        shader_first_visit("program", vh, fh, ck);
    }
    Prog *p = calloc(1, sizeof *p);
    // The translator reads the code later, and by then the game may have loaded other code there. It gets a copy from now:
    // the program is then what its hash says, and only such a one is shared.
    for (int i = 0; i < 2; i++) {
        const NvnShaderStage *s = &np->stages[i];
        if (!s->code_addr || !s->const_offset) continue;
        const size_t n = (size_t)s->const_offset + s->const_size;
        p->copy[i] = calloc(1, n + 0x100);  // (zeros behind it, as the preparation's)
        memcpy(p->copy[i], (const void *)(uintptr_t)s->code_addr, n);
        p->hash[i] = shader_code_hash(p->copy[i], n);
    }
    if (p->hash[0] != vh || p->hash[1] != fh) own = 0;  // (changed just now)
    prog_fp_check(p, np);  // (takes the fingerprint)
    kv_set(&prog_kv, slot, h, p);
    note_code(&np->stages[0], fp[0], "vs");
    note_code(&np->stages[1], fp[1], "fs");
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    p->own = own != 0;
    if (own) prep_put(&own_progs, &own_progs_cap, &own_progs_n, own, p);
    if (own && own_new_n < 256 && (vkey->stencil_slots | vkey->sint_slots | fkey->stencil_slots | fkey->sint_slots)) own_new[own_new_n++] = p;
    run_translate(translate_program, p, &p->state);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 0x51: return VK_FORMAT_R8_UINT;
    default: {
        static uint8_t told[256];
        if (!told[f & 0xFF]++) LOG("[vk] vertex format %#x unknown: read as RGBA32F\n", f);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}
// Can the draw change the depth image, its stencil included? (st.ds 5-7: front and back, three operations of 4 bits each)
static bool draw_writes_depth(void) {
    if (st.ds[0] && st.ds[1]) return true;
    if (!st.ds[3] || !((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)) return false;
    const uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
    for (int k = 0; k < 6; k++) if (stencil_op((ops >> (k * 4)) & 0xF) != VK_STENCIL_OP_KEEP) return true;
    return false;
}
// Can a draw sample the depth image it is drawn against where it is, without a copy? Vulkan allows it as long as nothing in the
// pass writes the image, the pass' end neither (storeOp NONE, Vulkan 1.3). Pokémon Z-A has two or three such places a
// frame, its decals among them. Without their copies: 0.27 ms a frame less on a Steam Deck OLED at 1280x800 (a busy street: 54.8 ->
// 55.2 fps).
// LARECOMP_VK_DEPTH_IN_PLACE=0: copied, as for draws that write it.
// (Dozen: Direct3D 12 wants another view and another state for that)
static bool depth_can_stay(void) {
    static int on = -1;
    if (on < 0) on = g_vkc.api >= VK_API_VERSION_1_3 && !g_vk.dozen && !(ENV("LARECOMP_VK_DEPTH_IN_PLACE") && !atoi(ENV("LARECOMP_VK_DEPTH_IN_PLACE")));
    const TexBackend *b = st.rt.depth->backend;  // (one layer: of several, one may be cleared before the pass that draws it)
    return on && b && b->layers == 1 && !draw_writes_depth();
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// The fixed-function state a draw sets as extended dynamic state (fixed_state): without the extension, part of the
// pipeline key instead (vk.h VkCompat.no_eds1).
typedef struct {
    uint8_t dt, dw, dop, sten, cull, ff, topo, equal_tol;
    uint8_t sop[2][4];  // front / back: fail, pass, depth fail, compare op
} FixedState;

// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill, depth_clamp;
    uint8_t restart;  // (no extended dynamic state 2 only: primitive restart, a strip topology)
    uint32_t write_mask[8];
    FixedState fx;    // (no extended dynamic state only: what draw_ sets as dynamic state otherwise)
} PipeKey;

typedef struct { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; _Atomic int used; void *twin; } Pipe;  // state: 0 building, 1 ready, 2 failed (contact: contact_pipe)
// Pipelines by the time of their first draw / dispatch, for device.c vk_bad_code_suspects: an invalid instruction on the
// GPU (#180, RTX 5060 Ti, 610.88 and 621.14: Houndoom's Snarl in battle, every time) names no shader, but the driver's
// bad code runs from its first use, so the culprit is among the pipelines first used just before the fault
#define FIRST_USES 128
static struct { uint64_t vs, fs, ms; } first_uses[FIRST_USES];
static _Atomic unsigned nfirst_uses;
static void first_use(_Atomic int *used, uint64_t vs, uint64_t fs) {
    if (atomic_exchange(used, 1)) return;
    unsigned i = atomic_fetch_add(&nfirst_uses, 1) % FIRST_USES;
    first_uses[i].vs = vs, first_uses[i].fs = fs, first_uses[i].ms = SDL_GetTicks();
}
// The pipelines first used within `window` ms before the newest first use, newest first (at most max; their two hashes, as
// cache/gpu_bad_shaders). From the newest, not from now: once the GPU stops, nothing new is drawn, and the device loss is
// only seen seconds later (#180: the move's pipelines at 142-146 s, the fault at 147.6 s, its report at ~150 s). None if
// the newest is older than `age` ms (a fault with nothing new before it)
int vk_first_use_recent(uint64_t window, uint64_t age, uint64_t (*out)[2], int max) {
    unsigned n = atomic_load(&nfirst_uses), k = n < FIRST_USES ? n : FIRST_USES;
    if (!k) return 0;
    uint64_t newest = first_uses[(n - 1) % FIRST_USES].ms;
    if (SDL_GetTicks() - newest > age) return 0;
    int m = 0;
    for (unsigned j = 0; j < k && m < max; j++) {
        unsigned i = (n - 1 - j) % FIRST_USES;
        if (newest - first_uses[i].ms > window) break;
        bool dup = false;
        for (int q = 0; q < m; q++) dup |= out[q][0] == first_uses[i].vs && out[q][1] == first_uses[i].fs;
        if (!dup) out[m][0] = first_uses[i].vs, out[m][1] = first_uses[i].fs, m++;
    }
    return m;
}
// (planar reflections, below the water reflections) a captured draw's call: kind 0 draw, 1 indexed, 2 GPU-indirect
typedef struct { int kind; bool indexed; VkBuffer buf; VkDeviceSize off; uint32_t a, b, c, e; int32_t d; } PlDrawCall;
static bool planar_on(void);
static void planar_capture(Prog *pr, Pipe *pp, uint32_t streams, const VkDescriptorSet sets[2], uint32_t ndyn, const uint32_t *dyn,
                           uint32_t nv_dyn, bool gmem, const PlDrawCall *dc);
static void objmv_capture(Prog *pr, Pipe *pp, uint32_t streams, const VkDescriptorSet sets[2], uint32_t ndyn, const uint32_t *dyn,
                           uint32_t nv_dyn, bool gmem, const PlDrawCall *dc);
static int objmv_plants(void);
static bool objmv_replay(TexBackend *mvb, VkImageView zv, uint32_t w, uint32_t h, TexBackend *own, const float *to_prev);
static VkPipeline fg_plants_pipe(VkDescriptorSetLayout *dsl, VkPipelineLayout *layout);
static void fg_plants(TexBackend *mvb, TexBackend *own, VkImageView zv, VkImageView sv, const float *u, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh);
static void objmv_check(TexBackend *sb, TexBackend *mvb, uint32_t w, uint32_t h, bool cam);
static void planar_light(Prog *pr, Pipe *pp, const VkDescriptorImageInfo *fii, VkDescriptorSet vset, const uint32_t *dyn,
                         uint32_t nv_dyn, const float rs0[4], const float *tint, uint32_t streams, const PlDrawCall *dc);
// (record.c, at the bind) the pipeline of a Pipe: NULL while it builds (wait: sleeps until it is done) or failed
static VkPipeline pipe_resolve(void *obj, bool wait) {
    Pipe *pp = obj;
    int st_;
    while ((st_ = atomic_load(&pp->state)) == 0) {
        if (!wait) return VK_NULL_HANDLE;
        struct timespec ts = {0, 200000};
        nanosleep(&ts, NULL);
    }
    return st_ == 1 ? pp->pipe : VK_NULL_HANDLE;
}
// (key memo, see get_program) everything pipe_key_fill reads besides the program: the pass's formats and the PipeIn.
// One per program (draws often alternate between a few programs): the last pipeline that program drew with.
struct PipeMemo {
    uint32_t gen, ncolor, samples, channel_mask;
    int nattrib, nstream;
    VkFormat color[8], depth, stencil;
    uint32_t attrib[16], stream[16][2], rt_fmt[8];
    uint8_t blend[8][8], blend_on, a2c, cls, poly_fill, depth_clamp, restart;  // (the last two: draw_'s own key parts)
    Pipe *pp;
    VtxLayout vl;  // the layout pipe_key_fill made from these inputs (dynamic vertex input leaves it out of pp's key)
};
static KvTab pipe_kv;  // (pipelines by key hash: kv_find above)

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// What a pipeline is built from, besides its program and the pass's attachment formats: the draw's state (draw_) or a
// variant record (renderer_prepare)
typedef struct {
    const uint32_t *attrib; int nattrib;
    const uint32_t (*stream)[2]; int nstream;
    const uint32_t *rt_fmt;         // color target texture formats (0: none)
    uint32_t channel_mask;
    uint8_t blend_on;               // color state blend enables
    const uint8_t (*blend)[8];
    uint8_t a2c, topo_class, poly_fill;
} PipeIn;

// vl (optional): the vertex layout, also when the key leaves it out (dynamic vertex input)
static void pipe_key_fill(PipeKey *k, Prog *pr, const PipeIn *in, const VkFormat color[8], uint32_t ncolor, VkFormat depth,
                          VkFormat stencil, uint32_t samples, VtxLayout *vl) {
    memset(k, 0, sizeof *k);
    k->prog = pr;
    k->ncolor = ncolor;
    // (only the pass's own slots: begin_pass leaves the slots past them as the last pass with more targets set them -
    // a depth-only pass's key carried the previous pass's color formats, so prepared pipelines never matched it)
    for (uint32_t i = 0; i < ncolor && i < 8; i++) k->color[i] = color[i];
    k->depth = depth;
    k->stencil = stencil;
    k->samples = samples;
    VtxLayout l_, *l = vl ? vl : &l_;
    memset(l, 0, sizeof *l);
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        l->attr_mask |= 1u << i;
        uint32_t a = i < in->nattrib ? in->attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= in->nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            l->attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            l->attr_bind[i] = ZERO_BINDING;
            l->used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        l->attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        l->attr_off[i] = off;
        l->attr_bind[i] = stream;
        l->used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(l->used_streams & (1u << s))) continue;
        l->stride[s] = s < in->nstream ? in->stream[s][0] : 0;
        l->divisor[s] = s < in->nstream && l->stride[s] ? in->stream[s][1] : 0;
        if (l->divisor[s] > 1 && !g_vk.divisor) l->divisor[s] = 1;
    }
    k->attr_mask = l->attr_mask;  // (the program's: the same with either path)
    if (!g_vk.vids) {             // the layout is part of the pipeline
        memcpy(k->attr_fmt, l->attr_fmt, sizeof k->attr_fmt);
        memcpy(k->attr_off, l->attr_off, sizeof k->attr_off);
        memcpy(k->attr_bind, l->attr_bind, sizeof k->attr_bind);
        memcpy(k->stride, l->stride, sizeof k->stride);
        memcpy(k->divisor, l->divisor, sizeof k->divisor);
        k->used_streams = l->used_streams;
    }
    for (uint32_t i = 0; i < k->ncolor && i < 8; i++) {
        if (!in->rt_fmt[i] || k->color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
        k->write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (in->channel_mask >> (i * 4)) & 0xF : 0;
        if (((in->blend_on >> i) & 1) && !rt_kind(in->rt_fmt[i])) {
            k->blend_on |= (uint8_t)(1u << i);
            memcpy(k->blend[i], in->blend[i], 8);
        }
    }
    k->a2c = in->a2c;
    k->topo_class = in->topo_class;
    k->poly_fill = in->poly_fill;
}

// A pipeline's create info from its key (the structures point into each other and into the key: filled in place)
typedef struct {
    VkPipelineShaderStageCreateInfo stages[3];
    uint32_t nstages;
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi;
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vs;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba[8];
    VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn[NDYN + 1];  // (+ the vertex layout with dynamic vertex input: draw_ sets it)
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo ri;
    VkGraphicsPipelineCreateInfo pi;
} PipeCI;

// Without shaderOutputLayer (Dozen, Direct3D 12 underneath) a vertex shader can't pick its render target layer: it
// sends the layer out as `flat int vlayer_` (translate.c, ShaderInfo.layer_loc) and this geometry shader passes the
// triangle on with gl_Layer set from it - Z-A draws its colour grading LUT (a 3D target) and other layered targets
// in one draw; without it they had their first layer only and the world came out black. One module per output set.
static VkShaderModule layer_gs(const ShaderInfo *vi) {
    static struct { uint32_t mask; uint8_t loc; VkShaderModule m; } tab[32];
    static int n;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n; i++)
        if (tab[i].mask == vi->out_mask && tab[i].loc == vi->layer_loc) { VkShaderModule m = tab[i].m; pthread_mutex_unlock(&lock); return m; }
    static char src[16384];
    int o = snprintf(src, sizeof src, "#version 450\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 3) out;\n");
    for (int i = 0; i < 32; i++)
        if (vi->out_mask >> i & 1)
            o += snprintf(src + o, sizeof src - o, "layout(location = %d) in vec4 i%d[];\nlayout(location = %d) out vec4 o%d;\n", i, i, i, i);
    o += snprintf(src + o, sizeof src - o, "layout(location = %d) flat in int ilayer[];\nvoid main() {\n  for (int k = 0; k < 3; k++) {\n"
                  "    gl_Position = gl_in[k].gl_Position;\n", vi->layer_loc - 1);
    for (int i = 0; i < 32; i++)
        if (vi->out_mask >> i & 1) o += snprintf(src + o, sizeof src - o, "    o%d = i%d[k];\n", i, i);
    snprintf(src + o, sizeof src - o, "    gl_Layer = ilayer[0];\n    EmitVertex();\n  }\n  EndPrimitive();\n}\n");
    VkShaderModule m = vk_compile_glsl(src, STAGE_GEOMETRY, "layer_gs");
    if (n < 32) tab[n].mask = vi->out_mask, tab[n].loc = vi->layer_loc, tab[n].m = m, n++;
    static int nlog;
    if (nlog++ < 4) LOG("[vk] layered draws: a geometry shader sets the layer (no shaderOutputLayer; outputs %08x)%s\n", vi->out_mask,
                        m ? "" : " - failed to compile");
    pthread_mutex_unlock(&lock);
    return m;
}

static void pipe_ci_fill(PipeCI *c, const PipeKey *k) {
    memset(c, 0, sizeof *c);
    c->stages[0] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"};
    c->stages[1] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->a2c && k->prog->fs_late ? k->prog->fs_late : k->prog->fs, .pName = "main"};
    c->nstages = 2;
    if (k->prog->vi && k->prog->vi->layer_loc && k->topo_class == 2) {  // (layer_gs: triangles; points / lines stay in layer 0)
        VkShaderModule gs = layer_gs(k->prog->vi);
        if (gs) c->stages[c->nstages++] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                                         .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = gs, .pName = "main"};
    }
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) c->va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        c->vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) c->vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    c->dvi = (VkPipelineVertexInputDivisorStateCreateInfoEXT){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = c->vd};
    c->vi = (VkPipelineVertexInputStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &c->dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = c->vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = c->va};
    c->ia = (VkPipelineInputAssemblyStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    if (k->restart)  // (a list topology can't take primitive restart: the strip of its class, the draw sets the same)
        c->ia.topology = k->topo_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
        c->ia.primitiveRestartEnable = VK_TRUE;
    c->vs = (VkPipelineViewportStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    c->rs = (VkPipelineRasterizationStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1,
                                                 .depthClampEnable = k->depth_clamp ? VK_TRUE : VK_FALSE,
                                                 .depthBiasEnable = g_vkc.no_eds2};
    c->ms = (VkPipelineMultisampleStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    c->ds = (VkPipelineDepthStencilStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (g_vkc.no_eds1) {
        const FixedState *f = &k->fx;
        if (!k->restart) c->ia.topology = (VkPrimitiveTopology)f->topo;  // (restart: its strip, above)
        c->ds.depthTestEnable = f->dt, c->ds.depthWriteEnable = f->dw, c->ds.depthCompareOp = (VkCompareOp)f->dop;
        c->ds.stencilTestEnable = f->sten;
        for (int s = 0; s < 2; s++) {
            VkStencilOpState *o = s ? &c->ds.back : &c->ds.front;
            o->failOp = (VkStencilOp)f->sop[s][0], o->passOp = (VkStencilOp)f->sop[s][1];
            o->depthFailOp = (VkStencilOp)f->sop[s][2], o->compareOp = (VkCompareOp)f->sop[s][3];
        }
        c->rs.cullMode = f->cull, c->rs.frontFace = (VkFrontFace)f->ff;
    }
    for (uint32_t i = 0; i < k->ncolor; i++) {
        c->cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            c->cba[i].blendEnable = VK_TRUE;
            c->cba[i].srcColorBlendFactor = blend_factor(b[1]);
            c->cba[i].dstColorBlendFactor = blend_factor(b[2]);
            c->cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            c->cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            c->cba[i].colorBlendOp = blend_op(b[5]);
            c->cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    c->cb = (VkPipelineColorBlendStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = k->ncolor, .pAttachments = c->cba};
    uint32_t ndyn;
    const VkDynamicState *dyns = dyn_states(&ndyn);  // (Vulkan 1.2 without extended dynamic state: fewer)
    memcpy(c->dyn, dyns, ndyn * sizeof *dyns);
    if (g_vk.vids) c->dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    c->dy = (VkPipelineDynamicStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = ndyn, .pDynamicStates = c->dyn};
    c->ri = (VkPipelineRenderingCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                            .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                            .stencilAttachmentFormat = k->stencil};
    c->pi = (VkGraphicsPipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &c->ri, .stageCount = c->nstages,
                                           .pStages = c->stages, .pVertexInputState = g_vk.vids ? NULL : &c->vi,
                                           .pInputAssemblyState = &c->ia, .pViewportState = &c->vs, .pRasterizationState = &c->rs,
                                           .pMultisampleState = &c->ms, .pDepthStencilState = &c->ds, .pColorBlendState = &c->cb,
                                           .pDynamicState = &c->dy, .layout = k->prog->layout};
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    extern bool vk_shader_bad(uint64_t vs, uint64_t fs);  // (device.c: this driver's compiler crashes on these: never asked again)
    if (vk_shader_bad(k->prog->hash[0], k->prog->hash[1])) {
        atomic_fetch_add(&builds_done, 1);
        atomic_store(&pp->state, 2);
        return;
    }
    PipeCI c;
    pipe_ci_fill(&c, k);
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("pipeline vs/fs", k->prog->code[0] ? k->prog->code[0] : k->prog->prep_vh,
                         k->prog->code[1] ? k->prog->code[1] : k->prog->prep_fh);
    SLOW_FEEDBACK(c.pi);
    extern bool g_vk_no_opt;  // (device.c vk_bad_code_note: this driver's optimizer gave the GPU invalid instructions)
    extern __thread uint64_t t_build_vs, t_build_fs;
    if (g_vk_no_opt) c.pi.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    t_build_vs = k->prog->hash[0], t_build_fs = k->prog->hash[1];
    t_build_state = &pp->state, t_build_slot = bs;
    {   // (test) LARECOMP_TEST_COMPILE_CRASH=<n>: the n-th pipeline fails as a compiler crash would
        static _Atomic long left = -1;
        long e = -1;
        if (atomic_compare_exchange_strong(&left, &e, ENV("LARECOMP_TEST_COMPILE_CRASH") ? atol(ENV("LARECOMP_TEST_COMPILE_CRASH")) : 0)) {}
        if (atomic_load(&left) > 0 && atomic_fetch_sub(&left, 1) == 1) *(volatile int *)(uintptr_t)8 = 1;
        static _Atomic int urgent_once;  // LARECOMP_TEST_COMPILE_CRASH_URGENT=1: the first build a draw waits on (#251)
        if (t_worker == MAX_WORKERS && ENV("LARECOMP_TEST_COMPILE_CRASH_URGENT") && !atomic_exchange(&urgent_once, 1))
            *(volatile int *)(uintptr_t)8 = 1;
    }
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &c.pi, NULL, &pp->pipe);
    t_build_vs = t_build_fs = 0;
    t_build_state = NULL;
    SLOW_FEEDBACK_HIT();
    build_end(bs);
    {   // (how much of the session's pipeline time is the driver's: every 200, with the driver's cache hits)
        static _Atomic uint64_t ns, count, hits;
        uint64_t c_ = atomic_fetch_add(&count, 1) + 1, n_ = atomic_fetch_add(&ns, SDL_GetTicksNS() - t0) + (SDL_GetTicksNS() - t0);
        if (fb_.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) atomic_fetch_add(&hits, 1);
        if (!(c_ % 200)) LOG("[vk] pipelines built: %llu in %llu ms, %llu from a cache\n", (unsigned long long)c_,
                             (unsigned long long)(n_ / 1000000), (unsigned long long)atomic_load(&hits));
    }
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    atomic_fetch_add(&stat_compiles, 1);
    atomic_fetch_add(&builds_done, 1);
    atomic_store(&pp->state, r == VK_SUCCESS ? 1 : 2);
    // (a prepared program has no code address yet: its hashes, as build_begin - "0 0" in #112 said nothing)
    slow_build(t0, "pipeline vs/fs", k->prog->code[0] ? k->prog->code[0] : k->prog->prep_vh, k->prog->code[1] ? k->prog->code[1] : k->prog->prep_fh);
}

// The driver's compiler crashed under this thread's build_pipeline (device.c vk_compile_crash_recover): what the rest of the job
// and the worker's loop would have done, and another worker in its place. The caller then never returns to the driver.
bool vk_compile_abandon(void) {
    if (t_worker < 0 || !t_build_state) return false;
    build_end(t_build_slot);
    atomic_fetch_add(&builds_done, 1);
    atomic_store(t_build_state, 2);
    if (t_prep_job) prep_pending--;
    return build_thread_leave();
}

// Dynamic vertex input (g_vk.vids): the draw's layout, as build_pipeline would bake it in
static void set_vertex_input(VkCommandBuffer cb, const VtxLayout *l) {
    VkVertexInputAttributeDescription2EXT va[32];
    VkVertexInputBindingDescription2EXT vb[17];
    uint32_t na = 0, nb = 0;
    for (int i = 0; i < 32; i++)
        if (l->attr_mask & (1u << i))
            va[na++] = (VkVertexInputAttributeDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                .location = (uint32_t)i, .binding = l->attr_bind[i], .format = l->attr_fmt[i], .offset = l->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(l->used_streams & (1u << s))) continue;
        bool inst = l->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .binding = s, .stride = l->stride[s], .inputRate = inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
            .divisor = inst ? l->divisor[s] : 1};
    }
    rec_CmdSetVertexInputEXT(cb, nb, vb, na, va);
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
// The copy's stencil, for a slot in NVN's stencil mode. Pokémon Z-A's decals (the soft shadow blobs under things) read the
// depth image they are drawn against twice, as depth and as stencil: the kind of surface, which some of them leave out.
// Both reads got the copy's depth, and the kind was the last bits of a depth value (AMD; Vulkan leaves open what an integer
// read of depth gives): other pixels left out at every step of the camera, a fine hatching on the ground and on what
// stands on it.
static VkImageView feedback_sten[4];
static int nfeedback;
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8], snap_sten[8];  // (the copy is as the texture is now; its stencil is)
static const char *snap_why[8];
static const char *snap_reason = "?";
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = snap_sten[i] = false; snap_why[i] = snap_reason; }
}

// (reg: the area copied so far, SNAP_REGION; part: how far the last copy may reach at most, snapshot_part)
typedef struct { NvnTexture *key; TexBackend copy; uint32_t reg_w, reg_h, part_w, part_h; } Snap;
static Snap snaps[16];
static int nsnaps;

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
        s->reg_w = s->reg_h = 0;
    }
    return d;
}

// A texelFetch in translate.c's text (at: its "(t<n>, "): is it of the pixel being drawn? Only the plain form counts, as in
// Pokémon Z-A's decals: gl_FragCoord in the game's pixels, truncated, with nothing before it but plain statements, the
// blocks of a read or a comparison, and a discard.
static bool fetches_own_pixel(const char *src, const char *at) {
    const char *from = strstr(src, "\n  do {\n");
    int r[2], q, end;
    if (!from || from > at || sscanf(at, "(t%*d, ivec2(rscf(uvec2(r%d, r%d), rscale[", &r[0], &r[1]) != 2) return false;
    from += 7;
    for (const char *p = from; p < at; p++) {
        if (!strncmp(p, "if (", 4)) {
            end = 0;
            sscanf(p, "if (p%*d) { discard; }%n", &end);
            if (!end) return false;
            p += end - 1;
        } else if ((*p == '{' && strncmp(p, "{ vec4 t = ", 11) && strncmp(p, "{ bool cmp = ", 13)) || !strncmp(p, "while (", 7)) return false;
    }
    for (int k = 0; k < 2; k++) {
        const char *upto = at;
        for (int step = 0; step < 2; step++) {  // (the register's last value before upto, which is what it holds there)
            char set[24], want[80];
            int n = snprintf(set, sizeof set, " r%d = ", r[k]);
            const char *def = NULL;
            for (const char *p = from; (p = strstr(p, set)) && p < upto; p++) def = p;
            if (!def) return false;
            if (step == 0) {
                end = 0;
                sscanf(def + n, "uint(int(clamp(trunc(as_f(r%d)), -2147483648.0f, 2147483520.0f)));%n", &q, &end);
                if (!end) return false;
                r[k] = q, upto = def;
            } else {
                snprintf(want, sizeof want, "as_u((gl_FragCoord[%d] - rscale[0][%d]) / rscale[0][%d]);\n", k, k + 2, k);
                if (strncmp(def + n, want, strlen(want))) return false;
            }
        }
    }
    return true;
}
static void fs_reads(Prog *pr) {
    pr->fs_looked = true;
    const char *src = pr->fi->msl;
    if (!src) return;  // (nothing known: every bit 0)
    uint64_t fetched = 0, other = 0, sampled = 0;
    for (const char *s = src; (s = strstr(s, "(t")); s++) {  // (every read is a call with t<n> first)
        char *e;
        unsigned long n = strtoul(s + 2, &e, 10);
        if (e == s + 2 || *e != ',' || n > 63) continue;
        const uint64_t bit = 1ull << n;
        if (s - src >= 10 && !strncmp(s - 10, "texelFetch", 10)) {
            if (fetched & bit || !fetches_own_pixel(src, s)) other |= bit;
            fetched |= bit;
        } else if (s - src < 11 || strncmp(s - 11, "textureSize", 11)) sampled |= bit;
    }
    pr->fs_own_texel = ~other, pr->fs_no_sample = ~sampled;
}

// Do all of a draw's reads of its own attachment t stay in the part of it that the scene fills, but for the texel beside it
// that a filter takes in? For a fragment shader:
// - a sample or gather does: translate.c limits its 2D coordinates to that part, offsets included (uvs(): glsl_sample,
//   gather_uv). If its sampler doesn't wrap a coordinate below 0 round to the far side, and isn't anisotropic (its
//   footprint can be wider than a texel): vk_sampler_local.
// - texelFetch does only at the pixel drawn: its coordinates are scaled (rscf()), not limited.
// A vertex shader's lookups aren't moved into the part at all.
static bool reads_in_part(Prog *pr, const NvnTexture *t) {
    extern bool vk_sampler_local(const NvnSamplerDesc *d);
    for (int i = 0; i < pr->vi->ntex; i++) if (shader_texture_object(0, &pr->vi->tex[i]) == t) return false;
    if (!pr->fs_looked) fs_reads(pr);
    for (int i = 0; i < pr->fi->ntex; i++) {
        ShaderTexture *x = &pr->fi->tex[i];
        if (shader_texture_object(1, x) != t) continue;
        if (!(pr->fs_own_texel >> i & 1)) return false;
        if (pr->fs_no_sample >> i & 1) continue;
        uint32_t tsc = (uint32_t)(st.tex[1][((int)x->handle_offset - 0x20) / 8] >> 20) & 0xFFF;
        if (!st.spool || tsc >= (uint32_t)st.spool->count || !vk_sampler_local(&((NvnSamplerDesc *)st.spool->entries)[tsc])) return false;
    }
    return true;
}

// How much of attachment t its snapshot needs. With DLSS, FSR or Dynamic resolution the scene fills only the top-left
// part of its images: that part and COPY_EDGE texels, as copy_texture_gpu, if the draw reads nothing else. The whole image
// too for a pass into the shown image where that is drawn whole (pass_whole), and for depth with Direct3D 12, which copies
// it only whole. The attachment's scale may still be the last frame's (begin_pass sets it, after this): the larger counts.
static void snapshot_part(Prog *pr, const NvnTexture *t, const TexBackend *b, uint32_t *w, uint32_t *h) {
    extern bool renderer_present_full(void);
    extern void renderer_get_scale(float *sx, float *sy);
    const TexBackend *b0 = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->backend : NULL;
    *w = b->width, *h = b->height;
    if (!b->scalable || (g_vk.dozen && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT))) return;
    if (renderer_present_full() && (b->shown || (b0 && b0->shown))) return;
    float x, y;
    renderer_get_scale(&x, &y);
    uint32_t cw = (uint32_t)content_extent((int)b->width, true, fmaxf(x, b->sx), b->ax) + COPY_EDGE;
    uint32_t ch = (uint32_t)content_extent((int)b->height, true, fmaxf(y, b->sy), b->ay) + COPY_EDGE;
    if ((cw >= *w && ch >= *h) || !reads_in_part(pr, t)) return;
    if (cw < *w) *w = cw;
    if (ch < *h) *h = ch;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = ENV("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = ENV("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    rec_CmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}

// HDR (vk_hdr_encode): the game's picture before its HUD. Pokémon Z-A tone-maps its frame into an image of its own,
// copies that opaque - edge anti-aliased on the way, so not the same pixels - into the image it presents, and draws the
// HUD over it with blending. After an opaque draw into an image that has been presented, that image is copied
// (hdr_snapshot, two: the game alternates two such images): what differs from the copy when it is shown is the HUD.
static struct { NvnTexture *shown; TexBackend img; uint64_t frame; } hdr_snaps[2];
static TexBackend *hdr_game;  // (vk_present_draw: this frame's game image, its place in the window, uv crop and flip)
static float hdr_place[9];
static void hdr_snapshot(NvnTexture *t);
static TexBackend *hdr_snap_of(TexBackend *shown) {
    for (int i = 0; i < 2; i++)
        if (hdr_snaps[i].shown && hdr_snaps[i].shown->backend == shown && hdr_snaps[i].img.image) return &hdr_snaps[i].img;
    return vk_fg_scene_of(shown);  // (a made frame)
}
// (framegen.c) that picture, if it was taken in this frame
TexBackend *vk_scene_before_hud(const TexBackend *shown, uint64_t frame) {
    for (int i = 0; i < 2; i++)
        if (hdr_snaps[i].shown && hdr_snaps[i].shown->backend == shown && hdr_snaps[i].img.image && hdr_snaps[i].frame == frame) return &hdr_snaps[i].img;
    return NULL;
}
static NvnTexture *mv_depth;  // (mv_note_draw below)
static uint64_t mv_frame[2];
static float mv_vp[2][16];
static float mv_fx = 1, mv_fy = 1;  // (the part of its targets the scene is drawn in: mv_note_draw)
// (a part f of n texels)
static uint32_t mv_part(uint32_t n, float f) {
    long v = lroundf((float)n * f);
    return f >= 1 ? n : v < 1 ? 1 : (uint32_t)v;
}
// ---- temporal anti-aliasing, AMD FSR 2 (fsr2_copy below): this frame's jitter, in the scene's pixels, while FSR 2
// resolved the frame before (a frame it doesn't resolve is never shown jittered: at most the first one)
static float fsr2_jx, fsr2_jy;
static uint64_t fsr2_jit_frame = ~0ull, fsr2_ok_frame = ~0ull;
static uint64_t fsr2_hist_frame = ~0ull;  // (the last frame resolved: fsr2_ok_frame also counts one shown whole, fsr2_copy)
static uint32_t fsr2_scene_w, fsr2_scene_h;  // (this frame's render size: fsr2_frame_jitter)
static bool fsr2_up_broken;  // (fsr2_copy: the picture and its depth weren't drawn at the same size while upscaling)
static int fsr2_uneven;      // (so many frames in a row)
// Counts the changes of what the upscalers' work depends on: after errors one is off until the next (dlaa.c, fsr2.cpp,
// fsr3.cpp, fsr4.cpp, fsr2_up_broken). A count, so that going to another choice and back is one too
unsigned vk_taa_settings_key(void) {
    const int v[] = {g_settings.upscaler, g_settings.taa, g_settings.taa_render, g_settings.dlss_render, g_settings.dlss_model, g_settings.res_mode, g_settings.up_dynamic, g_settings.render_pct,
                     g_settings.res_w, g_settings.res_h};
    unsigned k = 2166136261u;
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) k = (k ^ (unsigned)v[i]) * 16777619u;
    static unsigned last, count;
    if (!count || k != last) last = k, count++;
    return count;
}
// (test) LARECOMP_UPSCALE_FAIL=<n>[,<count>]: the upscalers' calls n to n + count - 1 fail
bool vk_upscale_fail_test(void) {
    static long at = -2, count = 1, calls;
    if (at == -2) {
        const char *e = getenv("LARECOMP_UPSCALE_FAIL");
        at = -1;
        if (e && sscanf(e, "%ld,%ld", &at, &count) < 1) at = -1;
    }
    return at >= 0 && calls++ >= at && calls <= at + count;
}
// The temporal anti-aliasing that runs (TAA_*): F1 > Video > Temporal anti-aliasing (LARECOMP_FSR2=0 / 1 overrides it:
// the game's / FSR 2). DLAA when it came up at the start - chosen but not up, a change waiting for the restart or no
// RTX GPU: the game's; FSR 3.1 while its DLL loads and its context works, else FSR 2.
// Upscaler NVIDIA DLSS, when NGX came up: DLSS resolves the scene (dlaa.c) whatever the temporal anti-aliasing says.
static bool dlss_upscaling(void) { return g_settings.upscaler == UPSCALE_DLSS && vk_dlaa_available(); }
static int taa_kind(void) {
    static int env = -2;
    if (env == -2) env = ENV("LARECOMP_FSR2") ? atoi(ENV("LARECOMP_FSR2")) != 0 : -1;
    if (env >= 0) return env ? TAA_FSR2 : TAA_GAME;
    if (dlss_upscaling()) return TAA_DLAA;
    switch (g_settings.taa) {
    case TAA_FSR2: return TAA_FSR2;
    case TAA_FSR3: return vk_fsr3_available() ? TAA_FSR3 : TAA_FSR2;
    case TAA_FSR4: return vk_fsr4_available() ? TAA_FSR4 : vk_fsr3_available() ? TAA_FSR3 : TAA_FSR2;
    case TAA_DLAA: return vk_dlaa_available() ? TAA_DLAA : TAA_GAME;
    default: return TAA_GAME;
    }
}
// F1 > Dynamic resolution with upscaling: the share follows the load (nvn/output_scale.c output_scale_up_share). Not with DLAA, which
// is DLSS at the full size
bool vk_taa_dynamic(void) {
    // (DLSS takes no size under its range while it changes, Ultra Performance is under it: drawn at that fixed size)
    if (dlss_upscaling() && g_settings.dlss_render / 100.0 < vk_dlaa_least_share() - 0.005) return false;
    return g_settings.up_dynamic && !ENV("LARECOMP_TAA_RENDER") &&
           (dlss_upscaling() || (taa_kind() != TAA_DLAA && settings_temporal_upscaling()));
}
// The Upscaling mode's share: Dynamic's top end (nvn/output_scale.c)
double vk_taa_top_share(void) {
    if (dlss_upscaling()) return fmin(100, fmax(33, g_settings.dlss_render)) / 100.0;
    return fmin(100, fmax(50, g_settings.taa_render)) / 100.0;
}
// The least share of the output's width and height that the running upscaler takes
double vk_taa_least_share(void) { return dlss_upscaling() ? vk_dlaa_least_share() : 1.0 / 3; }
// The scene's share of the resolution (device.c, each frame, for the next one's render scale): F1 > FSR 2 render
// resolution (LARECOMP_TAA_RENDER=<percent> overrides it, 50-100). Below 1 the scene is drawn into the top-left part of
// its images, as with Dynamic resolution, and FSR 2 upscales it to the whole of the shown image, the HUD drawn over it
// at the full resolution (textures.c renderer_set_present_full). Only while FSR 2 resolves the frames (it did in the
// last 30): a scene it can't resolve - its context failed, a frame without the game's copy - is shown through the
// game's own copy (stretched) for those 30 frames, then drawn whole. Dynamic resolution (its own share of the images)
// stands back meanwhile, as the whole internal resolution does (output_scale.c); and off for the session once its
// picture and depth came out at different sizes (fsr2_up_broken, logged): that would only flip between the two every
// 30 frames.
static float taa_share_wanted(void) {
    static unsigned key;
    if (key != vk_taa_settings_key()) key = vk_taa_settings_key(), fsr2_up_broken = false, fsr2_uneven = 0;
    static int env = -2;
    if (env == -2) env = ENV("LARECOMP_TAA_RENDER") ? atoi(ENV("LARECOMP_TAA_RENDER")) : -1;
    int pct = env > 0 ? env : g_settings.taa_render;
    pct = pct < 50 ? 50 : pct > 100 ? 100 : pct;
    if (env <= 0 && dlss_upscaling()) pct = g_settings.dlss_render < 33 ? 33 : g_settings.dlss_render > 99 ? 99 : g_settings.dlss_render;
    int kind = taa_kind();
    const bool dynamic = vk_taa_dynamic();
    static bool logged;
    if (!logged) {  // (one line: which of the temporal paths the setting chose)
        logged = true;
        LOG("[taa] setting %d, running %d, render %d%%%s\n", g_settings.taa, kind, pct, dynamic ? " (Dynamic)" : "");
    }
    // (DLAA chosen in Temporal anti-aliasing: the scene's own size - a temporal_aa_render left from FSR doesn't turn it
    // into DLSS upscaling; TAA_DLAA below 100% only with Upscaler NVIDIA DLSS, dlaa.c)
    if (dynamic) pct = 99;  // (never the whole: output_scale_up_share)
    if (pct == 100 || kind == TAA_GAME || (kind == TAA_DLAA && !dlss_upscaling()) || fsr2_up_broken ||
        (kind == TAA_FSR2 && vk_fsr2_stopped()))
        return 1;
    return dynamic ? (float)output_scale_up_share() : pct / 100.0f;
}
// The scene is meant to be drawn smaller and rebuilt by DLSS / FSR: its size comes from F1 > Output resolution
// and Render scale (output_scale.c). Also while one is loading or a menu has no scene to rebuild, or the size would change with each
bool vk_taa_upscaling(void) { return taa_share_wanted() < 1 && !(taa_kind() == TAA_DLAA && vk_dlaa_stopped()); }
// (F1's note: upscaling is chosen, but off after picture and depth of different sizes, or FSR 2 after errors)
bool vk_taa_up_stopped(void) {  // (upscale_rules.h)
    static UpStop s;
    taa_share_wanted();  // (first: it takes back the errors of other settings)
    return up_stopped(&s, vk_taa_settings_key(), g_settings.upscaler, g_settings.taa, vk_dlaa_stopped(),
                      fsr2_up_broken || (taa_kind() == TAA_FSR2 && vk_fsr2_stopped()));
}
// Once a frame: what the upscalers not in use hold in video memory goes back - at 4K hundreds of MB each -, a while after
// the choice changed (the last frames resolved are submitted by then; vk_fsr*_destroy waits for the GPU)
static void upscalers_idle(void) {
    static int last = -1;
    static uint64_t since;
    static bool done;
    int kind = taa_kind();
    uint64_t f = vk_frame_counter();
    if (kind != last) last = kind, since = f, done = false;
    vk_dlaa_idle(kind == TAA_DLAA);
    if (done || f < since + 600) return;
    done = true;
    if (kind != TAA_FSR2) vk_fsr2_destroy(g_vk.dev);
    if (kind != TAA_FSR3) vk_fsr3_destroy(g_vk.dev);
    if (kind != TAA_FSR4) vk_fsr4_destroy(g_vk.dev);
}
float vk_taa_render_share(void) {
    upscalers_idle();
    float k = taa_share_wanted();
    return fsr2_ok_frame == ~0ull || fsr2_ok_frame + 30 < vk_frame_counter() ? 1 : k;
}
static void fsr2_frame_jitter(void) {
    uint64_t f = vk_frame_counter();
    if (f == fsr2_jit_frame) return;
    fsr2_jit_frame = f;
    fsr2_jx = fsr2_jy = 0;
    TexBackend *db = mv_depth ? mv_depth->backend : NULL;  // (the scene's depth: mv_note_draw, the frame before)
    if (taa_kind() == TAA_GAME || !db || fsr2_ok_frame + 1 != f) return;
    // this frame's render size: the scale device.c set for it (it can change between frames)
    void renderer_get_scale(float *sx, float *sy);
    float rx, ry;
    renderer_get_scale(&rx, &ry);
    fsr2_scene_w = (uint32_t)content_extent((int)db->width, db->scalable, rx, db->ax);
    fsr2_scene_h = (uint32_t)content_extent((int)db->height, db->scalable, ry, db->ay);
    fsr2_scene_w = mv_part(fsr2_scene_w, mv_fx), fsr2_scene_h = mv_part(fsr2_scene_h, mv_fy);
    static uint32_t index;
    vk_fsr2_jitter(index++, fsr2_scene_w, mv_part(db->width, mv_fx), &fsr2_jx, &fsr2_jy);
    // The jitter in (0, 1) pixel, not (-0.5, 0.5): the same sample positions over the sequence, but never changing
    // sign. Z-A fades objects near the camera with a dither pattern that rounds the pixel position at its centre, so
    // a jitter changing sign moved the pattern of one layer against another's: through a fading umbrella, how much of
    // the background showed changed with the frame - a flicker DLAA and FSR 2 kept. LARECOMP_TAA_JITTER_BIAS=0: as before.
    static float bias = -9;
    if (bias < -8) bias = ENV("LARECOMP_TAA_JITTER_BIAS") ? (float)atof(ENV("LARECOMP_TAA_JITTER_BIAS")) : 0.5f;
    fsr2_jx += bias, fsr2_jy += bias;
}
// The 3D scene's passes take the jitter: those drawing with the scene's depth (a scalable, non-square depth target
// at its level 0) - not the shadow maps, the depth pyramid's levels, the full-screen passes or the HUD
static bool fsr2_scene_pass(void) {
    NvnTexture *d = st.rt.depth;
    TexBackend *b = d ? d->backend : NULL;
    if (!b || !b->scalable || d->width == d->height) return false;
    // A colour target not drawn at the scene's scale isn't the scene's: the clothing screen draws its character into
    // an image of its own (1600x1080) with the scene's depth, and the menu draws that image after the scene was resolved
    // - jittered, its edges shook. It takes the jitter only when DLAA resolves it too (pv_*, below).
    for (int i = 0; i < 8; i++) {
        TexBackend *cb = st.rt.color[i] ? st.rt.color[i]->backend : NULL;
        if (cb && !cb->scalable) return false;
    }
    return !(st.rt.has_dview && (st.rt.dview.setmask & 1) && st.rt.dview.base_level);
}

// ---- DLAA for the clothing screen's character (pv_*: the outfit screen, the clothing shop, the hair salon). The menu
// draws the character into an RGBA8 image of its own (1600x1080: alpha 255 on it, 0 and black around) with the
// scene's depth, then blends it over the blurred background (SRC_ALPHA, ONE_MINUS_SRC_ALPHA) after the scene was
// resolved. With DLAA, that image is drawn jittered too and
// resolved by DLSS features of its own as soon as the menu leaves it (pv_resolve, from the next render target
// change): one for its colour, one for its alpha (a grey picture), so that its edges are smoothed against whatever
// is behind. Its motion: the camera stays while the right stick turns the model, so the motion vectors come from
// the camera x the character's model matrix (vertex constant buffers 5 and 10), the scene's depth where it was drawn.
// Only at the scene's own scale (1x: the depth's pixels are the image's), else that image takes no jitter at all.
// LARECOMP_DLAA_PREVIEW=0: off (no jitter, no resolve).
static struct {
    NvnTexture *tex, *depth;
    uint64_t frame;
    float vp[16];       // (this frame's camera x model matrix, from its first draw)
    bool mixed, done;   // (draws with other model matrices; resolved)
} pv_cur;
static float pv_last_vp[16];
static uint64_t pv_last_frame = ~0ull, pv_ok_frame = ~0ull;
static int pv_on(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_DLAA_PREVIEW") || atoi(ENV("LARECOMP_DLAA_PREVIEW")) != 0;
    return on;
}
// this draw goes into such an image, and DLAA can resolve it
static bool pv_pass(void) {
    if (!pv_on() || taa_kind() != TAA_DLAA) return false;
    int nc = 0;
    for (int i = 0; i < 8; i++) nc += st.rt.color[i] != NULL;
    NvnTexture *c = st.rt.color[0], *d = st.rt.depth;
    if (nc != 1) return false;
    TexBackend *cb = c ? c->backend : NULL, *db = d ? d->backend : NULL;
    if (!cb || !db || cb->scalable || !db->scalable || d->width == d->height) return false;
    if (cb->format != VK_FORMAT_R8G8B8A8_SRGB && cb->format != VK_FORMAT_R8G8B8A8_UNORM) return false;
    if (db->sx != 1 || db->sy != 1 || vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) return false;  // (1x only)
    if (cb->width > db->width || cb->height > db->height) return false;
    // (the character's image is 1600x1080 at any output size; smaller ones drawn the same way - a 274x262 one while the
    // game loads after Continue - only lose the jitter, as fsr2_scene_pass says: no DLSS features of their own)
    if (cb->width < 1280 || cb->height < 720) {
        static int nl;
        if (nl++ < 3) LOG("[dlaa] %ux%u image drawn with the scene's depth: no jitter, not resolved (not the clothing screen's)\n", cb->width, cb->height);
        return false;
    }
    return !(st.rt.has_dview && (st.rt.dview.setmask & 1) && st.rt.dview.base_level);
}
// notes the draw's transform; true: it takes the jitter (DLSS resolved the image last frame)
static bool pv_note(void) {
    extern uint64_t vk_frame_counter(void);
    uint64_t f = vk_frame_counter();
    bool jit = pv_ok_frame + 1 == f;
    if (pv_cur.frame != f || pv_cur.tex != st.rt.color[0]) {
        pv_cur.frame = f, pv_cur.tex = st.rt.color[0], pv_cur.depth = st.rt.depth;
        memset(pv_cur.vp, 0, sizeof pv_cur.vp);
        pv_cur.mixed = pv_cur.done = false;
    }
    if (!st.ubuf[0][2].addr || st.ubuf[0][2].size < 64 || !st.ubuf[0][7].addr || st.ubuf[0][7].size < 64) return jit;
    const float *P = (const float *)(uintptr_t)st.ubuf[0][2].addr, *M = (const float *)(uintptr_t)st.ubuf[0][7].addr;
    // clip = cb5 x cb10's first 4x4 (the model: columns, as the camera's; its inverse follows it) x the vertex. (Checked
    // by warping one frame's picture with the motion vectors onto the next, the model turning: error 3.5, against 11.6
    // with no motion and 18.7 with the model's rotation the other way.)
    float C[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            C[i + 4 * j] = P[i] * M[4 * j] + P[i + 4] * M[4 * j + 1] + P[i + 8] * M[4 * j + 2] + P[i + 12] * M[4 * j + 3];
    for (int i = 0; i < 16; i++) if (!isfinite(C[i])) return jit;
    if (pv_cur.vp[15] == 0 && pv_cur.vp[11] == 0 && pv_cur.vp[3] == 0) memcpy(pv_cur.vp, C, sizeof C);  // (the first)
    else if (memcmp(C, pv_cur.vp, sizeof C)) pv_cur.mixed = true;
    return jit;
}
uint32_t nvn_window_origin(void);

// textures.c: t is being freed - the executor's state stops naming it. The render targets stay bound across command
// lists, and a freed one was still in st.rt: a later list's pass began on it, which made it a new backend and put the
// freed texture back on the live list (textures.c g_live); the next texture freed then read that entry's garbage -
// a crash in live_remove when the game freed textures walking into a new area of the city.
void vk_exec_texture_destroyed(NvnTexture *t) {
    bool rt = false;
    for (int i = 0; i < 8; i++) if (st.rt.color[i] == t) st.rt.color[i] = NULL, rt = true;
    if (st.rt.depth == t) st.rt.depth = NULL, rt = true;
    if (rt) st.rt_dirty = true;  // (an open pass keeps its views: they are destroyed once the GPU is done)
    for (int i = 0; i < 4; i++) if (feedback_tex[i] == t) feedback_tex[i] = NULL;
    snapshots_invalidate(t);
    for (int i = 0; i < 8; i++) if (snap_tex[i] == t) snap_tex[i] = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) snaps[i].key = NULL;
    for (int i = 0; i < 2; i++) if (hdr_snaps[i].shown == t) hdr_snaps[i].shown = NULL;
    if (hdr_game && hdr_game == t->backend) hdr_game = NULL;
    if (mv_depth == t) mv_depth = NULL;
    gtao_forget(t);
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// ---- FSR 2 (fsr2_frame): the scene camera per frame - the view-projection in vertex constant buffer 5 of the
// G-buffer draws (4+ colour targets) - and their depth target.
static void mv_note_draw(Prog *pr) {
    extern uint64_t vk_frame_counter(void);
    uint64_t f = vk_frame_counter();
    int n = 0;
    for (int i = 0; i < 8; i++) n += st.rt.color[i] != NULL;
    // (the shaders' constant buffer k is the stage's binding k - 3: cbuf_info. The G-buffer vertex shaders' clip
    // position is cb5[0..3] (rows) x their model matrix, cb10)
    if (mv_frame[0] == f || !st.rt.depth || !st.ubuf[0][2].addr || st.ubuf[0][2].size < 64) return;
    if (n < 4) return;
    const float *m = (const float *)(uintptr_t)st.ubuf[0][2].addr;
    for (int i = 0; i < 16; i++) if (!isfinite(m[i])) return;
    if (m[12] == 0 && m[13] == 0 && m[14] == 0) return;  // (perspective: w depends on the position)
    float a0 = m[0] * m[5] - m[1] * m[4], a1 = m[0] * m[6] - m[2] * m[4], a2 = m[0] * m[7] - m[3] * m[4], a3 = m[1] * m[6] - m[2] * m[5],
          a4 = m[1] * m[7] - m[3] * m[5], a5 = m[2] * m[7] - m[3] * m[6], b0 = m[8] * m[13] - m[9] * m[12], b1 = m[8] * m[14] - m[10] * m[12],
          b2 = m[8] * m[15] - m[11] * m[12], b3 = m[9] * m[14] - m[10] * m[13], b4 = m[9] * m[15] - m[11] * m[13], b5 = m[10] * m[15] - m[11] * m[14];
    if (fabsf(a0 * b5 - a1 * b4 + a2 * b3 + a3 * b2 - a4 * b1 + a5 * b0) < 1e-9f) return;
    mv_frame[1] = mv_frame[0], memcpy(mv_vp[1], mv_vp[0], sizeof mv_vp[0]);
    mv_frame[0] = f, memcpy(mv_vp[0], m, sizeof mv_vp[0]);
    mv_depth = st.rt.depth;
    // Handheld mode: 1280x720 in the top-left of targets that stay 1920x1080. DLSS and FSR work on that part - taken for
    // the whole target, the camera's motion came out wrong by up to half and the jitter was two thirds of what they were told
    const float *vp = st.viewport[0];
    float fx = vp[2] / (float)mv_depth->width, fy = fabsf(vp[3]) / (float)mv_depth->height;
    bool part = vp[0] == 0 && (vp[1] == 0 || vp[1] == -vp[3]) && fx > 0.2f && fx < 0.99f && fabsf(fx - fy) < 0.01f;
    mv_fx = part ? fx : 1, mv_fy = part ? fy : 1;
}

// Where the camera of a view x projection stands: the point whose clip x, y and w are all 0 (Cramer's rule)
static bool camera_at(const float m[16], float at[3]) {
    const float *x = m, *y = m + 4, *z = m + 8, *t = m + 12;  // (what a step along each axis adds to the clip position)
    #define DET(a, b, c) ((a)[0] * ((b)[1] * (c)[3] - (b)[3] * (c)[1]) - (b)[0] * ((a)[1] * (c)[3] - (a)[3] * (c)[1]) + \
                          (c)[0] * ((a)[1] * (b)[3] - (a)[3] * (b)[1]))
    float d = DET(x, y, z);
    if (fabsf(d) < 1e-12f) return false;
    at[0] = -DET(t, y, z) / d, at[1] = -DET(x, t, z) / d, at[2] = -DET(x, y, t) / d;
    #undef DET
    return true;
}
// (framegen.c) No made frames between the last frame's picture and this one's: no scene was drawn in one of them, the camera
// turned by more than 18 degrees, or it jumped - by more than 1.5 m (the game's unit) and four times its last step. Running
// with the camera swinging around is up to 0.35 m a frame at 35 fps; what is faster than that still speeds up over a few
bool vk_camera_cut(uint64_t f) {
    static uint64_t step_f;
    static float step;
    if (mv_frame[0] != f || mv_frame[1] + 1 != f) return true;
    const float *a = mv_vp[0], *b = mv_vp[1];  // (the view axis: w's column)
    float la = sqrtf(a[3] * a[3] + a[7] * a[7] + a[11] * a[11]), lb = sqrtf(b[3] * b[3] + b[7] * b[7] + b[11] * b[11]);
    float p[3], q[3], last = step_f + 1 == f ? step : 0;
    if (!camera_at(a, p) || !camera_at(b, q)) return true;
    step = sqrtf((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2])), step_f = f;
    if (step > 1.5f && step > 4 * last) return true;
    return la > 0 && lb > 0 && (a[3] * b[3] + a[7] * b[7] + a[11] * b[11]) / (la * lb) < 0.95f;
}

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

// Does a stage of pr read t's stencil? (Only then does a draw that changed the stencil alone make the copy an old one.)
static bool samples_stencil(Prog *pr, const NvnTexture *t) {
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) if (infos[sg]->tex[i].stencil && shader_texture_object(sg, &infos[sg]->tex[i]) == t) return true;
    return false;
}
static VkImageView stencil_of(TexBackend *copy) {  // (none: no stencil in this format)
    static const VkComponentMapping id = {0};
    if (!(copy->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) return VK_NULL_HANDLE;
    return vk_image_view(copy, VK_IMAGE_VIEW_TYPE_2D, copy->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_STENCIL_BIT);
}
// Can the draw change the stencil?
static bool stencil_writes(void) {
    if (!st.ds[3] || !((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)) return false;
    const uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;  // (fixed_state: front and back, three of 4 bits each)
    for (int k = 0; k < 6; k++) if (stencil_op((ops >> (k * 4)) & 0xF) != VK_STENCIL_OP_KEEP) return true;
    return false;
}

static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    depth_in_place = false;
    if (st.rt.depth && draw_writes_depth()) depth_written();
    static int off = -1;
    if (off < 0) off = ENV("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!is_attachment(t)) continue;
            // Drawn into one mip level above the base, reading the texture's other levels: a mip chain being built,
            // no feedback loop - sampled in place. Pokémon Z-A builds its depth pyramid this way (each level from the
            // one above, the whole texture sampled at an explicit level); the snapshot held level 0 only and was
            // reused for the following levels, so most of the pyramid came out empty or stale, and the game's GPU
            // occlusion culling, which reads it, dropped visible objects: tables, statues, trees and stalls vanishing
            // and coming back with the camera.
            if (t == st.rt.depth && st.rt.has_dview && (st.rt.dview.setmask & 1) && st.rt.dview.base_level) continue;
            {
                bool mip = false;
                for (int k = 0; k < st.rt.ncolor; k++)
                    if (t == st.rt.color[k] && st.rt.has_cview[k] && (st.rt.cview[k].setmask & 1) && st.rt.cview[k].base_level) mip = true;
                if (mip) continue;
            }
            if (t == st.rt.depth && depth_can_stay()) {
                if (!pass_reads) st.rt_dirty = true;  // (a pass of its own, behind what was drawn into the image)
                depth_in_place = true;
                // (its last copy may be frames old by now: forgotten, or a draw that writes it too would read that one: self_write)
                for (int k = 0; k < 8; k++) if (snap_tex[k] == t && !snap_ok[k]) snap_tex[k] = NULL;
                continue;
            }
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = ENV("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            uint32_t pw, ph;
            snapshot_part(pr, t, src, &pw, &ph);
            // (a copy of a smaller part than this draw reads - the scale grew, another shader -, or of another size: made again)
            if (existing && (existing->part_w < pw || existing->part_h < ph || existing->copy.width != src->width ||
                             existing->copy.height != src->height)) existing = NULL;
            const bool sten = samples_stencil(pr, t);
            // (self_write: a draw can't count on depth it writes itself. The stencil it reads must be the present one all the same)
            if (!nosnap && si >= 0 && (snap_ok[si] || self_write) && (snap_sten[si] || !sten) && existing) {
                feedback_tex[nfeedback] = t;
                feedback_sten[nfeedback] = sten ? stencil_of(&existing->copy) : VK_NULL_HANDLE;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            // The area copied: only as far as the game has drawn into it (LARECOMP_SNAP_REGION=0: the whole texture).
            // Pokémon Z-A in handheld mode draws 1280x720 into targets made 1920x1080 (its docked size): a depth +
            // stencil snapshot of the whole target took 7 ms of a 16 ms frame on the Steam Deck (RADV, [gpuprof]).
            // The extent is the largest viewport / scissor seen at this texture's snapshots (it only grows, so a later
            // bigger draw is still covered; a new size resets it). Steam Deck, the city at night, standing still: 47.1 ->
            // 50.7 fps, 1% low 36.7 -> 41.1 (b97, 2026-11-02). LARECOMP_LOG_SNAP=1: each snapshot's area, logged.
            uint32_t cw = src->width, ch = src->height;
            {
                static int region = -1, lg = -1;
                if (region < 0) region = !ENV("LARECOMP_SNAP_REGION") || atoi(ENV("LARECOMP_SNAP_REGION")) != 0;
                if (lg < 0) lg = ENV("LARECOMP_LOG_SNAP") != NULL;
                const float *v = st.viewport[0];
                float vx1 = v[0] + v[2], vy1 = v[3] < 0 ? v[1] : v[1] + v[3];
                int sx1 = st.scissor[0][0] + st.scissor[0][2], sy1 = st.scissor[0][1] + st.scissor[0][3];
                uint32_t ew = (uint32_t)ceilf(vx1 > 0 ? vx1 : 0), eh = (uint32_t)ceilf(vy1 > 0 ? vy1 : 0);
                if (sx1 > 0 && (uint32_t)sx1 < ew) ew = (uint32_t)sx1;  // (a scissor inside the viewport bounds it)
                if (sy1 > 0 && (uint32_t)sy1 < eh) eh = (uint32_t)sy1;
                // (the viewport is in the game's units: our render scale applied, as the image is)
                if (t->width && t->height) ew = (uint32_t)ceilf(ew * (float)src->width / t->width), eh = (uint32_t)ceilf(eh * (float)src->height / t->height);
                Snap *sp = NULL;
                for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t) sp = &snaps[k];
                // (Direct3D 12 copies depth only whole: CopyTextureRegion takes no box there, and Dozen passes ours on)
                bool whole = g_vk.dozen && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT);
                if (region && !whole && sp && ew && eh) {
                    if (ew > sp->reg_w) sp->reg_w = ew;
                    if (eh > sp->reg_h) sp->reg_h = eh;
                    if (sp->reg_w < cw) cw = sp->reg_w;
                    if (sp->reg_h < ch) ch = sp->reg_h;
                }
                // (the viewport is the whole image's also when the scene fills only a part of it: at 4K with DLSS at 50% a quarter)
                if (pw < cw) cw = pw;
                if (ph < ch) ch = ph;
                if (sp) sp->part_w = pw, sp->part_h = ph;
                if (lg) {
                    static int nlog;
                    if (nlog++ < 60 || nlog % 600 == 0)
                        LOG("[snap] %ux%u fmt %d: viewport %.0f,%.0f %.0fx%.0f scissor %d,%d %dx%d -> copy %ux%u%s\n", src->width,
                            src->height, src->format, v[0], v[1], v[2], v[3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2],
                            st.scissor[0][3], cw, ch, region ? "" : " (whole: LARECOMP_SNAP_REGION off)");
                }
            }
            gp_mark(cb, "feedback snapshot %ux%u fmt %d (copied %ux%u)", src->width, src->height, src->format, cw, ch);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, 0, 1}, .dstSubresource = {src->aspect, 0, 0, 1},
                              .extent = {cw, ch, 1}};
            rec_CmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_sten[nfeedback] = sten ? stencil_of(dst) : VK_NULL_HANDLE;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = snap_sten[si] = true;
            st.rt_dirty = true;
        }
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Lean constant blocks: the scale table (66 rows, 1 KB) and the driver constants (up to 2 KB) were zero-filled in
// full and compared in full per stage and draw, although only a few rows / entries carry anything. These build and
// compare only those (the scale table's rows 0..ntex and 65; the driver constants' storage buffer entries below the
// size the shader reads) and write the same bytes as before. LARECOMP_VK_NO_CBUF_LEAN=1: the full blocks, as before.
static int cbuf_lean_v = -1;
static bool cbuf_lean(void) {
    if (cbuf_lean_v < 0) cbuf_lean_v = getenv("LARECOMP_VK_NO_CBUF_LEAN") == NULL;
    return cbuf_lean_v;
}
// The scale table of a graphics stage: rows 0..nt, 65 and, in a fragment shader's (sg 1), as many limits as row 65 says in .y
// (rscale_limits; no shader reads that) of rs are set, the other rows a shader reads are zero (not read from rs).
static VkSpan rscale_dedupe(int sg, const float rs[RSCALE_ROWS][4], int nt) {
    static struct { uint64_t seq; int nt; float r[RSCALE_ROWS][4]; VkSpan span; } last[2];
    uint64_t seq = vk_pending_seq();
    const size_t used = (size_t)(nt + 1) * 16, lim = (size_t)rs[65][1] * 16;  // (lim 0, nearly always: every image is whole)
    if (last[sg].seq == seq && last[sg].nt == nt && !memcmp(last[sg].r, rs, used) && !memcmp(last[sg].r[65], rs[65], 16) &&
        (!lim || !memcmp(last[sg].r[RSCALE_LIMIT], rs[RSCALE_LIMIT], lim))) {
        prof_cb_reused++;
        return last[sg].span;
    }
    VkSpan s = vk_transient(sg ? RSCALE_ROWS * 16 : 66 * 16, 256);
    memcpy(s.ptr, rs, used);
    if (nt < 64) memset((uint8_t *)s.ptr + used, 0, (size_t)(64 - nt) * 16);
    memcpy((uint8_t *)s.ptr + 65 * 16, rs[65], 16);
    if (lim) memcpy((uint8_t *)s.ptr + RSCALE_LIMIT * 16, rs[RSCALE_LIMIT], lim), memcpy(last[sg].r[RSCALE_LIMIT], rs[RSCALE_LIMIT], lim);
    else if (sg) memset((uint8_t *)s.ptr + RSCALE_LIMIT * 16, 0, (size_t)(nt < RSCALE_LIMITS ? nt : RSCALE_LIMITS) * 16);  // (its slots' rows)
    last[sg].seq = seq; last[sg].nt = nt; memcpy(last[sg].r, rs, used); memcpy(last[sg].r[65], rs[65], 16); last[sg].span = s;
    prof_cb_copied++;
    return s;
}
// ---- storage buffers the game rewrites one frame ahead (overlap; renderer.m snap_storage)
// The game's tiled light / exposure lists: each frame its CPU memcpys the list for the frame after this one into the
// buffer the frame being drawn reads (7281e33500+32640 and 7281e3bd00+2040, alternating by frame), which the Switch's
// fence made safe. With the fence deferred that copy lands while the GPU still reads the list: screen-aligned tiles
// without shadow, a dark saturated picture when the exposure program (72a8da6000) reads it - worse the slower the GPU.
// Other storage data (the skinning program 72a8da0000's outputs, read in place by the exposure program and by draws
// binding them as vertex data from an offset into the pool: BowWow's body) is only ever written by the GPU and must
// stay where the game put it.
// Which is which is decided per memory range, with no wait and no probe of the programs (renderer.m 660bead). A range
// a draw reads as storage is shader-consumed game data (the lists): COPY for good - every binder of it, the compute
// dispatches that read or modify it too, works on a copy taken at translation, refreshed whenever its data changes
// (hash) and otherwise kept, so the GPU's own modifications stay. The CPU's rewrite can't be told from the data:
// standing still it rewrites the same bytes, and the boxes come from the GPU reading the list while it is rewritten
// (an M6 at 4x in the woods), so no hash decides this case - and on the title screen a probe would have settled the
// lists in place for good. A range only compute slots bind gets a one-frame PROBE on its first use in a level (all
// binders on the copy, the GPU can't touch the original) and its next use looks at the original: changed, the CPU
// rewrites it - COPY; unchanged, a GPU output or static (the skinning outputs, which draws then bind as vertex data
// from an offset into the pool) - IN PLACE for good, probed again when the level changes or after 10 s unused. With
// the write watch below (the default where the heap import allows it) a compute-only range starts in place and is
// copied from the first CPU store into it instead - the probe is the fallback; a copied range is never demoted. Each
// range's decision is logged once ("[snap] ...", the small per-object ranges capped). ~100 KB copied and hashed per
// frame in the field.
// Where the copies live: shaders address storage by guest address through the heap import (one buffer, lazy chunks,
// gfast's copy of the bound ranges), which covers only the heap the game set up (gmem_heap_size; Metal has the whole
// range in one buffer and uses its top). So the ring sits right after the game's heap and gmem_heap_size includes it:
// the one-buffer import takes it in, lazy mode imports its chunk when a copy is first bound (gmem_chunk_bind touches
// the effective addresses), gfast copies from it. Windows commits it (a userptr import needs committed pages).
// The ring is two halves: copies fill one; when it is full the submission pending then is noted for it and the other
// half is taken, after waiting for the submission noted when that half was left - so its freed slots are idle. Live
// copies stay where they are across switches (the allocator walks past them; rs_copy_make), so the GPU's own writes
// into a copy survive; a copy unused for 10 s is released. At ~100 KB a frame that wait is long satisfied; a half
// filling within one submission (not a real case) binds the original for that draw.
// LARECOMP_OVERLAP_SNAP=0: off (everything in place, as before: shows the race).
#define SNAP_HALF (32ull << 20)  // (8 MB until Z-A: its 4 MB culling input, with its pristine image, filled a half alone - "copy ring full")
#define SNAP_KEEP (1ull << 20)    // after the two halves: Z-A's mesh records (MR_SIZE), the GPU's own
#define SNAP_RING (2 * SNAP_HALF + SNAP_KEEP)
_Static_assert(SNAP_RING == GWIN_RING, "gwin_pick reserves the ring");
enum { RS_PROBE, RS_COPY, RS_PLACE };
typedef struct { uint64_t addr, size, copy, pristine, hash, frame; uint32_t gen, level, wgen; uint8_t mode; bool cs_bound, draw_bound; } RangeState;  // (wgen: watch_check; pristine: rs_copy_make)
// 2048 entries (512 until Z-A: its royale zones bind more small per-object ranges than that, and the table evicted
// every frame - an evicted range is probed again, and the GPU's writes during a probe frame go to a copy the draws
// don't read: textures flickering). rs_find's cache keeps the lookup off a scan of the whole table.
#define RS_MAX 2048
static RangeState rs_tab[RS_MAX];
static uint64_t rs_store_frame[RS_MAX];  // (watch: the frame of the previous CPU write seen on a range's own pages)
static int nrs;
static int snap_state = -1;        // -1 not decided (the heap not set up yet), 0 off, 1 on
static uint64_t snap_base;         // heap offset of the ring (on)
static uint64_t snap_off;          // used bytes of the current half
static int snap_half;              // the half being filled
static uint64_t snap_half_seq[2];  // the submission pending when each half was last left (its copies may be in use until then)
static uint32_t snap_gen = 1;      // (bumped at a half switch: older copies are never bound again)
static uint32_t rs_level_gen = 1;
static Range sb_eff[6][16];        // the current draw's / dispatch's storage table with the copies' addresses (snap_apply)
static bool sb_eff_on;
static inline const Range *sbufs(int stage) { return sb_eff_on ? sb_eff[stage] : st.sbuf[stage]; }

static uint64_t range_hash(uint64_t addr, uint64_t size) {
    const uint64_t *w = (const uint64_t *)(uintptr_t)addr;
    uint64_t h = 1469598103934665603ull, n = size / 8;
    for (uint64_t i = 0; i < n; i++) h = (h ^ w[i]) * 1099511628211ull;
    if (size & 7) {  // (the last 1-7 bytes too: a 4- or 12-byte range's final field changing was invisible)
        uint64_t t = 0;
        memcpy(&t, (const uint8_t *)(uintptr_t)addr + n * 8, size & 7);
        h = (h ^ t ^ (size & 7) << 56) * 1099511628211ull;
    }
    return h;
}
static void snap_ring_import_tail(void);  // (with the lazy chunks below)
static void mr_reset(void);
// Decided once the game's heap is set up (SetHeapSize), which is before anything is drawn: the ring follows the heap.
static bool snap_on(void) {
    if (snap_state >= 0) return snap_state;
    bool phys = gwin()->phys;  // (a physical-memory window: the ring gwin_pick reserved after it, or none)
    uint64_t heap = phys ? gwin_.ring : kernel_heap_size();
    if (phys && !heap) {
        snap_state = 0;
        if (overlap_on()) LOG("[vk] storage snapshots off: no room for the ring after the guest memory window\n");
        return false;
    }
    if (!heap) return false;  // (not decided yet)
    const char *e = getenv("LARECOMP_OVERLAP_SNAP");
    snap_state = (!e || atoi(e) != 0) && overlap_on();
    if (snap_state) {
        snap_base = (heap + 0xFFFF) & ~0xFFFFull;  // (minImportedHostPointerAlignment: 64 KB at most)
        if (snap_base + SNAP_RING > (phys ? gwin_max : HEAP_MAX)) {
            snap_state = 0;
            LOG("[vk] storage snapshots off: the game's heap fills the range\n");
        } else {
            plat_commit(gwin_base + snap_base, SNAP_RING);  // (Windows: backed before the import pins it)
            LOG("[vk] storage buffers the CPU rewrites: copies at %llx (%llu MB ring after the game's %s)\n",
                (unsigned long long)(gwin_base + snap_base), (unsigned long long)(SNAP_RING >> 20), phys ? "physical memory" : "heap");
            snap_ring_import_tail();  // (lazy chunks: one imported short of the ring already is imported again over it)
        }
    }
    return snap_state;
}
static uint64_t snap_ring_end(void) { return snap_on() ? snap_base + SNAP_RING : 0; }  // (heap offset; 0: no ring)
// The ring for the copies of a compute dispatch's uniform buffers outside the window (cbuf_info): the snapshots' own
// when they are on; with them off (no overlap - AMD's default) the same ring after a physical-memory window, which
// gwin_pick reserved and the import covers. Not over lazy chunks without the snapshots (the ring isn't imported then).
static int uring_state = -1;  // -1 not decided, 0 none, 1 the ring set up here (snapshots off)
static bool copy_ring_on(void) {
    if (snap_on()) return true;
    if (snap_state < 0 || gc_lazy) return false;  // (not decided yet / lazy chunks)
    if (uring_state < 0) {
        uring_state = 0;
        uint64_t base = (gwin_.ring + 0xFFFF) & ~0xFFFFull;
        if (gwin()->phys && gwin_.ring && base + SNAP_RING <= gwin_max) {
            snap_base = base;
            plat_commit(gwin_base + snap_base, SNAP_RING);
            uring_state = 1;
            LOG("[vk] compute uniform buffers outside the guest memory window: copies at %llx\n", (unsigned long long)(gwin_base + snap_base));
        }
    }
    return uring_state == 1;
}
static void snap_reset(void) {  // (vk_exec_reset: a reboot - the heap is set up again, its pages replaced)
    snap_state = -1;
    uring_state = -1;
    snap_base = snap_off = 0;
    snap_half = 0;
    snap_half_seq[0] = snap_half_seq[1] = 0;
    snap_gen++;
    nrs = 0;
    sb_eff_on = false;
    mr_reset();
}
static void rs_level_tick(void) {  // (a new level: every range is probed again on its next use)
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (lv && strncmp(lv, last, sizeof last - 1)) { snprintf(last, sizeof last, "%s", lv); rs_level_gen++; }
}
static void rs_log(RangeState *e, const char *what, bool cs_slot, uint64_t f) {  // (rare: a new range, a decision)
    static int n;
    if (e->size >= 2040 ? n < 100000 : n++ < 200)  // (the small per-object ranges are many: capped)
        LOG("[snap] %llx+%llu %s (%s bind, frame %llu)\n", (unsigned long long)e->addr, (unsigned long long)e->size, what, cs_slot ? "compute" : "draw", (unsigned long long)f);
}
// A copy lives until its entry remakes it (the original changed) or releases it (unused for 10 s): a half switch no
// longer remakes every copy from its original, which lost the GPU's own writes into a copy - the exposure program's
// into the lists - for a frame (renderer.m 1ea4b16). The allocator moves forward through the current half and walks
// past live copies; a slot freed by a remake (the GPU may still read it) is reused only after the half is left and
// taken again, which waits for the submission pending when it was left - the same guarantee as before.
// The offset in the current half where `need` bytes fit from `at` on, skipping live copies (with their pristine
// images); ~0 when none
static uint64_t rs_ring_fit(uint64_t at, uint64_t need) {
    uint64_t half_lo = gwin_base + snap_base + (uint64_t)snap_half * SNAP_HALF;
    for (bool moved = true; moved && at + need <= SNAP_HALF;) {
        moved = false;
        for (int i = 0; i < nrs; i++) {
            const RangeState *o = &rs_tab[i];
            if (!o->copy || o->copy < half_lo || o->copy >= half_lo + SNAP_HALF) continue;
            uint64_t olo = o->copy - half_lo, ohi = (olo + o->size * (o->pristine ? 2 : 1) + 255) & ~255ull;
            if (at < ohi && at + need > olo) { at = ohi; moved = true; }
        }
    }
    return at + need <= SNAP_HALF ? at : ~0ull;
}
// `need` bytes (256-aligned) of the ring past the live copies: their guest address, or 0 when none can be taken now
// (see the half switch above). A copy being remade is skipped too: the merge in rs_copy_make reads it.
static uint64_t ring_take(uint64_t need) {
    uint64_t at = rs_ring_fit((snap_off + 255) & ~255ull, need);
    if (at == ~0ull) {  // this half is full: the other one, once the GPU is done with what it held
        int other = snap_half ^ 1;
        uint64_t seq = snap_half_seq[other], done = vk_completed_seq();
        if (seq > done) {
            if (seq > renderer_issued_seq()) return 0;  // (still being recorded: can't be waited for - in place this once)
            wait_why = "storage snapshot ring";
            vk_wait_seq(seq);
        }
        snap_half_seq[snap_half] = vk_pending_seq();
        snap_half = other;
        snap_off = 0;
        at = rs_ring_fit(0, need);
        if (at == ~0ull) {  // (the half is all live copies: not in practice - most entries far smaller than a half)
            static int warned;
            if (warned++ < 3) LOG("[snap] copy ring full: %llu bytes in place\n", (unsigned long long)need);
            return 0;
        }
    }
    snap_off = at + need;
    return gwin_base + snap_base + (uint64_t)snap_half * SNAP_HALF + at;
}
// A copy a compute dispatch binds carries the GPU's own writes into it (the exposure program 72a8da6000 keeps its
// adaptation state in the 2040-byte exposure list it reads and writes; the lists' tile data beside it is the CPU's).
// When the CPU changes the original the copy is remade from it - and the GPU's state went back to whatever the
// original held when the copy was first taken: the screen at half brightness for one frame (the path by the Face
// Shrine; two frames three apart, one per list buffer; renderer.m 69a3524). So such a copy keeps a pristine image of
// what it was copied from right behind it, and a remake merges: a byte the GPU changed (copy != pristine) that the
// CPU didn't (original == pristine) keeps the GPU's value; everything else is the original's, the CPU's write winning
// where both changed (its write is the later one, as in place). Draw-only copies have no GPU state and no image.
// A copy of e's range in the ring: its guest address, or 0 when none can be made now
static uint64_t rs_copy_make(RangeState *e, uint64_t h) {
    bool keep = e->cs_bound;
    uint64_t old = e->copy, old_p = e->pristine;
    uint64_t at = ring_take((e->size * (keep ? 2 : 1) + 255) & ~255ull);
    if (!at) return 0;
    uint8_t *dst = (uint8_t *)(uintptr_t)at;
    const uint8_t *src = (const uint8_t *)(uintptr_t)e->addr;
    memcpy(dst, src, e->size);
    if (keep && old && old_p) {
        const uint8_t *oc = (const uint8_t *)(uintptr_t)old, *op = (const uint8_t *)(uintptr_t)old_p;
        uint64_t kept = 0;
        for (uint64_t i = 0; i < e->size; i++) if (oc[i] != op[i] && src[i] == op[i]) { dst[i] = oc[i]; kept++; }
        if (kept) {
            static int n;
            extern uint64_t renderer_exec_frame(void);
            if (n++ < 20 || getenv("LARECOMP_LOG_BINDS"))
                LOG("[snap] %llx+%llu remade: %llu bytes of the GPU's kept (frame %llu)\n", (unsigned long long)e->addr,
                    (unsigned long long)e->size, (unsigned long long)kept, (unsigned long long)renderer_exec_frame());
        }
    }
    e->copy = at;
    if (keep) { e->pristine = at + e->size; memcpy((void *)(uintptr_t)e->pristine, src, e->size); }
    else e->pristine = 0;
    e->hash = h, e->gen = snap_gen;
    stat_snap_bytes += e->size;
    stat_snap_copies++;
    return e->copy;
}
static void rs_release_unused(uint64_t f) {  // (every 600 frames) copies of entries unbound for 10 s go back to the ring
    static uint64_t last;
    if (f - last < 600) return;
    last = f;
    for (int i = 0; i < nrs; i++) if (rs_tab[i].copy && f - rs_tab[i].frame > 600) rs_tab[i].copy = rs_tab[i].pristine = 0;
}
// Write watch (compute-only ranges; renderer.m cf98fff / c3580a8). The CPU's rewrite of a range can't be seen in its
// bytes (the light lists are rewritten with the same bytes while the view stands still, and the race is the GPU reading
// them mid-rewrite), so a range bound only by compute slots starts in place and the OS's page write tracking tells,
// at its first bind of each frame, whether the CPU wrote any of its pages since the last look: then it is copied from
// then on. The tracking is the vertex cache's and the texture upload checks' (plat_written_pages, the shared page
// generations vc_page_gen): Windows GetWriteWatch over the guest window reserved with MEM_WRITE_WATCH, Linux the
// userfaultfd asynchronous write-protect bits read with PAGEMAP_SCAN. Neither changes a page's protection, and
// neither sees the GPU's own writes (DMA sets no dirty bit): a GPU output stays in place. The Metal backend
// write-protects the pages and catches the store in the fault handler instead; on Windows that (VirtualProtect on
// pages imported with VK_EXT_external_memory_host, NVIDIA) left the GPU reading wrong data - the picture at half
// brightness, grass and HUD digits missing - so the Vulkan backend never changes the protection of imported memory.
// Where the OS gives no tracking (Linux over a userptr or dma-buf heap: the tracking is off there, a kernel without
// PAGEMAP_SCAN, a Windows window reserved without write watch) the one-frame hash probe is the fallback, logged.
// Page granularity (4 KB; 16 KB and 64 KB kernels on arm64 Linux as the kernel reports): a store into a neighbour on
// the same page marks the range too (the lists share a page) - copied, the safe side - except a page shared with a
// small parameter block (watch_check), and a single write (an initialisation) doesn't copy (snap_storage).
// LARECOMP_OVERLAP_WATCH=0: off (compute-only ranges get the one-frame hash probe, as before).
static bool heap_is_userptr(void);  // (with the heap import below)
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);  // (the page tables below)
#define WATCH_PAGE 4096ull  // (the page tables' page, VC_PAGE below)
static bool watch_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_OVERLAP_WATCH");
        uint32_t g;
        on = !e || atoi(e) != 0;
        if (on && pages_cpu_written(HEAP_BASE, 4096, 0, &g) < 0) {
            on = 0;
            LOG("[vk] storage write watch off: no page write tracking%s (the hash probe instead)\n", heap_is_userptr() ? " over a userptr heap import" : "");
        } else LOG("[vk] storage write watch %s (compute-bound ranges copied once the OS's page write tracking sees a CPU write; no page protection)\n",
                   on ? "on" : "off (LARECOMP_OVERLAP_WATCH=0)");
    }
    return on;
}
// Did the CPU write any page of the range since the range last looked (e->wgen)? The look stamps the pages (every
// look resets the OS bits, so the generation table carries what other lookers saw). 1 written, 0 not, -1 no tracking.
// A page dirty bit can't tell which range on the page was stored to. A store into a small parameter block (the
// skinning dispatch's 12-byte slot 5, rewritten every frame) says nothing about the buffers beside it: counted as
// theirs, it copied BowWow's skinning output - a GPU output the CPU reads back every frame (his chain) - so the
// dispatch wrote the copy, the CPU read the frozen original, and his body came apart as a companion indoors (Metal
// 1ea4b16). So a range of 256 bytes or more counts only its dirty pages that no watched range under 256 bytes shares;
// the light / exposure lists (32640 / 2040 bytes, one allocation the CPU memcpys) share pages only with each other
// and keep their coverage. A small range counts every dirty page of its own.
static int watch_check(RangeState *e) {
    uint32_t since = e->wgen, now = e->wgen;
    int w = pages_cpu_written(e->addr, e->size, since, &now);
    e->wgen = now;
    if (w != 1 || e->size < 256) return w;
    for (uint64_t plo = e->addr & ~(WATCH_PAGE - 1); plo < e->addr + e->size; plo += WATCH_PAGE) {
        bool small_mate = false;
        for (int k = 0; k < nrs && !small_mate; k++) {
            const RangeState *o = &rs_tab[k];
            if (o != e && o->size < 256 && o->cs_bound && o->addr < plo + WATCH_PAGE && plo < o->addr + o->size) small_mate = true;
        }
        if (small_mate) continue;
        uint32_t pg_now;  // (this page written since the range's last look? The look above stamped it: no OS bits left)
        if (pages_cpu_written(plo, WATCH_PAGE, since, &pg_now) == 1) return 1;  // (a dirty page of its own)
    }
    return 0;  // (only pages shared with small parameter blocks were written: theirs)
}

// Pages holding GPU-filled indirect draw parameters (draw_indirect notes them): the culling compute that writes the
// instance counts binds them as storage, and a copy took its writes away from where the draws read them - the first
// Z-A run with the copies (2026-11-01: no instance count the GPU read differed from the submission's any more). Kept
// in place: the CPU's words there have their own submit-time snapshot (ia_snap_submit).
#define IP_HASH 4096
static uint64_t ip_page[IP_HASH];  // (page number + 1; 0: empty)
static void ind_page_note(uint64_t pa) {
    for (uint64_t pg = pa >> 12; pg <= (pa + 19) >> 12; pg++) {
        uint32_t h = (uint32_t)(pg * 0x9E3779B97F4A7C15ull >> 52) & (IP_HASH - 1);
        while (ip_page[h] && ip_page[h] != pg + 1) h = (h + 1) & (IP_HASH - 1);
        if (!ip_page[h]) {
            static int n;
            if (n++ >= IP_HASH / 2) return;  // (full enough: no more pages - none seen in Z-A beyond a few)
            ip_page[h] = pg + 1;
        }
    }
}
// By page, not by the blocks' own bytes: Z-A's 4 MB buffer right after its 256 KB of parameter records only shares a
// page with them, and copied (an exact byte test, b68 on the Deck) the player character didn't appear and textures
// flickered from the start - it holds GPU outputs the draws read in place. In place (b66) it ran 1 h 45 through four
// night transitions at 60 fps.
static bool ind_pages_hit(uint64_t addr, uint64_t size) {
    for (uint64_t pg = addr >> 12; pg <= (addr + size - 1) >> 12; pg++) {
        uint32_t h = (uint32_t)(pg * 0x9E3779B97F4A7C15ull >> 52) & (IP_HASH - 1);
        for (; ip_page[h]; h = (h + 1) & (IP_HASH - 1))
            if (ip_page[h] == pg + 1) return true;
    }
    return false;
}

// The address a binder of [addr, addr+size) uses: the original or its copy (cs_slot: bound by a compute dispatch)
static uint64_t snap_storage(uint64_t addr, uint64_t size, bool cs_slot) {
    if (!snap_on() || !addr || !size || addr < gwin_base || addr - gwin_base + size > snap_base) return addr;
    if (ind_pages_hit(addr, size)) {  // (indirect draw parameters: in place, see above)
        static int logged;
        if (logged < 8) {
            logged++;
            LOG("[snap] %llx+%llu in place: holds GPU-filled indirect draw parameters (%s bind)\n", (unsigned long long)addr,
                (unsigned long long)size, cs_slot ? "compute" : "draw");
        }
        return addr;
    }
    // Pokémon Z-A (a physical-memory window): a range over 128 KB stays in place. Its big storage ranges (256 KB, 1 MB,
    // 4 MB next to the indirect parameter records) are the culling's own GPU working buffers, which draws also read in
    // place (vertex streams aren't redirected to copies), and the one-frame hash probe can't tell the GPU's in-flight
    // writes (the overlap) from the CPU's. Copied (b68 on the Deck: a 64 MB ring had room for them) the GPU's wait
    // grew to 875 ms within 20 s and the player character didn't appear; with the old 16 MB ring they mostly found no
    // room and stayed in place (b66: 1 h 45 through four night transitions). What the CPU rewrites there is small: the
    // light / exposure lists and the per-object blocks, all under 64 KB.
    if (gwin_.phys && size > (128u << 10)) {
        static int logged;
        if (logged++ < 8) LOG("[snap] %llx+%llu in place: a GPU working buffer (over 128 KB, Pokémon Z-A)\n", (unsigned long long)addr, (unsigned long long)size);
        return addr;
    }
    if (size > SNAP_HALF / 2) {  // (the tile lists grow with the render resolution: ~1.2 MB at 7680x4320; a half holds two of these)
        static int logged;
        if (logged++ < 4) LOG("[vk] storage range %llx+%llu too large for a snapshot: read in place\n", (unsigned long long)addr, (unsigned long long)size);
        return addr;
    }
    if (!gwin_.phys && kernel_heap_size() > snap_base) {  // (the game grew its heap into the ring: off from now on)
        static bool logged;
        if (!logged) { logged = true; LOG("[vk] storage snapshots off: the game's heap grew into the ring\n"); }
        snap_state = 0;
        return addr;
    }
    extern int nvn_pool_flags_at(uint64_t addr);
    int pf = nvn_pool_flags_at(addr);
    if (pf < 0 || (pf & 1)) return addr;  // (CPU_NO_ACCESS: static data, nothing to race with)
    rs_level_tick();
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    rs_release_unused(f);
    // A draw's storage read from the game's per-frame pools (CPU_UNCACHED | GPU_UNCACHED, 0x12: the 64-byte per-object
    // blocks at changing addresses, hundreds a frame) is copied without an entry: a fresh range every frame filled the
    // table in a few minutes, and the table starting over remade every copy from its original - the exposure list's
    // GPU state with it (one dark frame per list buffer, see rs_copy_make). Its slot is free again at once: reused only
    // after the half is left and taken again (the wait in ring_take), as a remade copy's old slot.
    if (!cs_slot && (pf & 0x13) == 0x12 && size <= 65536) {
        uint64_t at = ring_take((size + 255) & ~255ull);
        if (!at) return addr;
        memcpy((void *)(uintptr_t)at, (const void *)(uintptr_t)addr, size);
        stat_snap_bytes += size;
        stat_snap_copies++;
        return at;
    }
    RangeState *e = NULL;
    {   // (a direct-mapped cache of the last index per address and size, checked - entries move when one is dropped)
        static int16_t rs_cache[4096];
        uint32_t h = (uint32_t)(((addr >> 4) ^ (size * 0x9E3779B1u)) * 0x9E3779B97F4A7C15ull >> 52) & 4095;
        int c = rs_cache[h] - 1;
        if (c >= 0 && c < nrs && rs_tab[c].addr == addr && rs_tab[c].size == size) e = &rs_tab[c];
        else {
            for (int i = 0; i < nrs; i++) if (rs_tab[i].addr == addr && rs_tab[i].size == size) { e = &rs_tab[i]; break; }
            if (e) rs_cache[h] = (int16_t)(e - rs_tab + 1);
        }
    }
    uint64_t c;
    if (!e) {
        int k = nrs;
        if (nrs == RS_MAX) {  // table full: the entry bound longest ago makes room (never the whole table at once)
            k = 0;
            for (int i = 1; i < nrs; i++) if (rs_tab[i].frame < rs_tab[k].frame) k = i;
            rs_log(&rs_tab[k], "evicted (table full, bound longest ago)", cs_slot, f);
        } else nrs++;
        e = &rs_tab[k];
        memset(e, 0, sizeof *e);
        rs_store_frame[e - rs_tab] = 0;
        e->addr = addr, e->size = size, e->mode = RS_PROBE, e->level = rs_level_gen, e->frame = f;
        e->cs_bound = cs_slot;
        if (!cs_slot) e->mode = RS_COPY, e->draw_bound = true;  // a draw's storage read: copied for good (see above)
        else if (watch_on()) {  // a compute-only range: in place; the first CPU write its pages' tracking shows makes it a copy
            e->mode = RS_PLACE;
            watch_check(e);  // (from now: the look stamps its pages)
            rs_log(e, "new: in place, CPU writes tracked", cs_slot, f);
            return addr;
        }
        // the probe frame (or the first copy): every binder this frame takes this copy (frame == f below); a probe's
        // decision is at the next frame's use, when a CPU rewrite can have happened
        c = rs_copy_make(e, range_hash(addr, size));
        if (!c) {  // (no copy possible now: the entry is dropped - not probed yet - and the range is created again next time)
            rs_log(e, "no copy now (the ring's other half is still in flight): in place this once", cs_slot, f);
            if (k != --nrs) { rs_tab[k] = rs_tab[nrs]; rs_store_frame[k] = rs_store_frame[nrs]; }  // (an evicted slot: the last entry moves in)
            return addr;
        }
        rs_log(e, cs_slot ? "new: probe" : "new: copy (a draw's storage read)", cs_slot, f);
        return c;
    }
    if (cs_slot) e->cs_bound = true; else e->draw_bound = true;
    if (e->frame == f) {  // (bound again this frame)
        if (e->mode == RS_PLACE && cs_slot) return addr;
        if (!cs_slot && e->mode != RS_COPY) {  // (a draw's storage read of a range probed / settled in place this frame: copied for good)
            e->mode = RS_COPY;
            rs_log(e, "-> copy (a draw's storage read)", cs_slot, f);
            c = rs_copy_make(e, range_hash(addr, size));
            return c ? c : addr;
        }
        if (e->copy) return e->copy;
        c = rs_copy_make(e, e->hash);
        return c ? c : addr;
    }
    // probe again on a new level or after 10 s unused - only the hash fallback's in-place ranges: a copied range stays
    // copied (a draw's storage read, a CPU store seen), a watched one just gets its pages armed again
    bool again = !watch_on() && e->mode == RS_PLACE && (e->level != rs_level_gen || f - e->frame > 600);
    e->level = rs_level_gen;
    e->frame = f;
    if (!cs_slot && e->mode != RS_COPY) {  // a draw reads it as storage: copied for good (see above)
        e->mode = RS_COPY;
        rs_log(e, "-> copy (a draw's storage read)", cs_slot, f);
        c = rs_copy_make(e, range_hash(addr, size));
        return c ? c : addr;
    }
    if (e->mode == RS_PLACE && e->cs_bound && watch_on()) {  // (tracked: the OS's dirty bits decide, no hash)
        if (watch_check(e) != 1) return addr;
        // A write once (an initialisation: BowWow's skinning buffers at his spawn) stays in place; writes that keep
        // coming (within 8 frames of the previous one) are the CPU rewriting it: copied from now on (renderer.m 1ea4b16)
        int k = (int)(e - rs_tab);
        if (!rs_store_frame[k] || f - rs_store_frame[k] > 8) { rs_store_frame[k] = f; return addr; }
        e->mode = RS_COPY;
        rs_log(e, "-> copy (CPU writes keep coming on its own pages)", cs_slot, f);
        c = rs_copy_make(e, range_hash(addr, size));
        return c ? c : addr;
    }
    if (e->mode == RS_PLACE && !again && e->cs_bound) return addr;
    uint64_t h = range_hash(addr, size);
    if (again && !e->draw_bound) {  // (a draw-read range stays a copy across levels)
        e->mode = RS_PROBE;
        rs_log(e, "probe again (level / unused)", cs_slot, f);
        c = rs_copy_make(e, h);
        return c ? c : addr;
    }
    switch (e->mode) {
    case RS_PLACE:  // (never a compute slot's: a change can only be the CPU's)
        if (h == e->hash) return addr;
        e->mode = RS_COPY;
        rs_log(e, "in place -> copy (changed later)", cs_slot, f);
        break;
    case RS_PROBE:  // the use after the probe: did the CPU touch the original meanwhile?
        if (h == e->hash) { e->mode = RS_PLACE; e->copy = e->pristine = 0; rs_log(e, "probe -> in place (unchanged)", cs_slot, f); return addr; }
        e->mode = RS_COPY;
        rs_log(e, "probe -> copy (the CPU rewrote it)", cs_slot, f);
        break;
    default:  // RS_COPY
        if (h == e->hash && e->copy) return e->copy;  // unchanged: the copy (maybe GPU-written: its state) is current
        break;
    }
    c = rs_copy_make(e, h);
    return c ? c : addr;
}

// (debug) LARECOMP_LOG_BINDS=1: guest memory the GPU reads in place, per frame (bytes bound; distinct ranges once),
// and the ranges of the previous frame whose contents the game rewrote by the time this frame is translated: with
// the frame fence deferred (overlap) the GPU may still read them - the racing data. kind: 0 vertex, 1 index,
// 2 storage (a draw's read), 3 compute slot.
static void bind_note(int kind, uint64_t addr, uint64_t size) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_BINDS") != NULL;
    if (!on || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || size < 8) return;
    extern int nvn_pool_flags_at(uint64_t addr);
    enum { REC = 8192 };
    static struct { uint64_t addr, size, hash; uint8_t kind; } rec[REC];
    static int nrec;
    static uint64_t frame, all[4], uniq[4], wr[4];
    static uint32_t n[4];
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (f != frame) {
        // the previous frame's ranges, rewritten since?
        uint64_t chg[4] = {0}, chgn[4] = {0};
        int shown = 0;
        for (int i = 0; i < nrec; i++) {
            if (range_hash(rec[i].addr, rec[i].size) == rec[i].hash) continue;
            chg[rec[i].kind] += rec[i].size; chgn[rec[i].kind]++;
            if (frame % 120 == 0 && shown++ < 12)
                LOG("[race] frame %llu %s %llx+%llu pool flags %#x\n", (unsigned long long)frame,
                    rec[i].kind == 0 ? "vertex" : rec[i].kind == 1 ? "index" : rec[i].kind == 2 ? "storage" : "compute",
                    (unsigned long long)rec[i].addr, (unsigned long long)rec[i].size, nvn_pool_flags_at(rec[i].addr));
        }
        if (frame % 120 == 0 || chgn[0] + chgn[1] + chgn[2] + chgn[3])
            LOG("[binds] frame %llu: vertex %llu KB (%llu KB distinct, %u binds), index %llu KB (%llu), storage %llu KB (%llu, %u), compute %llu KB (%llu) | in CPU-writable pools: %llu/%llu/%llu/%llu KB | rewritten since: vertex %llu KB/%llu, index %llu KB/%llu, storage %llu KB/%llu, compute %llu KB/%llu\n",
                (unsigned long long)frame, (unsigned long long)(all[0] >> 10), (unsigned long long)(uniq[0] >> 10), n[0], (unsigned long long)(all[1] >> 10), (unsigned long long)(uniq[1] >> 10),
                (unsigned long long)(all[2] >> 10), (unsigned long long)(uniq[2] >> 10), n[2], (unsigned long long)(all[3] >> 10), (unsigned long long)(uniq[3] >> 10),
                (unsigned long long)(wr[0] >> 10), (unsigned long long)(wr[1] >> 10), (unsigned long long)(wr[2] >> 10), (unsigned long long)(wr[3] >> 10),
                (unsigned long long)(chg[0] >> 10), (unsigned long long)chgn[0], (unsigned long long)(chg[1] >> 10), (unsigned long long)chgn[1],
                (unsigned long long)(chg[2] >> 10), (unsigned long long)chgn[2], (unsigned long long)(chg[3] >> 10), (unsigned long long)chgn[3]);
        nrec = 0; memset(all, 0, sizeof all); memset(uniq, 0, sizeof uniq); memset(n, 0, sizeof n); memset(wr, 0, sizeof wr);
        frame = f;
    }
    all[kind] += size; n[kind]++;
    for (int i = 0; i < nrec; i++) if (rec[i].addr == addr && rec[i].size == size) return;
    if (nrec == REC) return;
    rec[nrec].addr = addr; rec[nrec].size = size; rec[nrec].kind = (uint8_t)kind;
    rec[nrec].hash = range_hash(addr, size);
    nrec++;
    uniq[kind] += size;
    int pf = nvn_pool_flags_at(addr);
    if (pf < 0 || !(pf & 1)) wr[kind] += size;  // (distinct bytes in pools the CPU can write: what a snapshot would copy)
}

// ---- Pokémon Z-A's mesh records (its culling compute: three dispatches a frame), under the overlap: a copy the GPU owns
// Storage 1 of those dispatches is 2048 records of 128 bytes, one per mesh, and both sides write it. The CPU: the number of
// objects (word 2), the bounds, .. - the whole record, whenever the mesh changes (each new one twice in an area's first frames).
// The GPU, while it culls: the objects done so far (word 0) and the lengths of the lists of visible ones (words 24-27). The
// object that brings word 0 up to word 2 knows it is the last: it writes the mesh's indirect parameters and sets those words
// back to 0 for the next view. The CPU's record has zeros there too, which is right with the GPU idle, as the frame's fence
// promises. With the overlap the GPU can be in the last frame's culling just then: word 0 starts again from 0 in the middle, is
// not 0 at the end, and may go past word 2, which nothing sets back - the lists then get longer with every frame, out of the 1 MB
// they have (storage 4) and over what comes next: the indirect parameters (storage 3), which then hold instance numbers (as in #70
// #81 #82 #86 #106). It stayed so for the rest of the area: thousands of draws skipped, others with thousands of instances.
// So the dispatches get a copy of the records at the end of the snapshots' ring. The CPU never writes that, and the GPU no
// longer writes the game's, which so holds the CPU's words alone: what differs there from the submission before is what the
// CPU wrote for this one (mr_scan, on the game's thread before the lists are queued), and goes into the copy on the GPU, between
// two dispatches (mr_apply). LARECOMP_MESH_RECORDS=0: in place, as before.
#define MR_SIZE 0x40000u
#define MR_REC 128u
#define MR_N (MR_SIZE / MR_REC)
#define MR_Q 4096u  // changed records on their way (a power of two)
_Static_assert(MR_SIZE <= SNAP_KEEP, "the mesh records' copy");
typedef struct { uint64_t after; uint32_t gen, rec, mask, w[MR_REC / 4]; } MrChange;  // (after: the last item queued before)
static MrChange *mr_q;
static _Atomic uint32_t mr_head, mr_tail;
static _Atomic uint32_t mr_gen;   // counts the times the copy started again from the whole of the game's records (0: none in use)
static _Atomic bool mr_lost;      // the changes no longer fit: start again
static uint8_t *mr_base;          // (published by mr_gen) what the copy started from
static uint64_t mr_addr;          // (the same) the game's records
static bool mr_due;               // (the render thread) this dispatch uses the copy
static uint32_t mr_cpu[MR_SIZE / 4];  // (the render thread) the CPU's words in the copy as the next dispatch finds it (cull_wide_look)
static uint64_t stat_mr_scans, stat_mr_ns, stat_mr_recs, stat_mr_starts;  // (cullwatch.h)
static void mr_reset(void) { atomic_store(&mr_gen, 0); mr_addr = 0; }
// The copy in video memory. The culling reads each batch's record several times and counts in it, every one of those a trip
// across PCIe while the copy lies in the ring; only the GPU uses it, so on a card with memory of its own it lies there: 256 KB.
// The shaders know the copy by its place in the ring (cull_records_patch): what they address there they find in a buffer of its
// own. The copy moves as a whole, between two dispatches: back to the ring for good if a culling shader comes that doesn't know.
// Not where the GPU shares the processor's memory (integrated ones; a guest memory import the GPU calls its own): nothing to gain.
// LARECOMP_CULL_RECORDS=0: in the ring, as before.
int g_cull_records = -2;          // (1: in video memory, 0: in the ring)
static VkBuffer mr_vbuf;
static VmaAllocation mr_vmem;
static bool mr_vram;              // the copy is there now
static bool mr_novram;            // (a shader that doesn't know it: no more)
static bool mr_cs;                // (the render thread) the dispatch's shader looks for the copy in the buffer: stage_set binds it
static bool mr_vram_can(void) {
    static int can = -1;
    if (can < 0) {
        const VkPhysicalDeviceMemoryProperties *mp;
        vmaGetMemoryProperties(g_vk.vma, &mp);
        bool own = false;         // (a heap that isn't the GPU's: the processor's memory is another)
        for (uint32_t i = 0; i < mp->memoryHeapCount; i++) own |= !(mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
        can = own && g_vk.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        if (can) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = MR_SIZE,
                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            can = vmaCreateBuffer(g_vk.vma, &bi, &ai, &mr_vbuf, &mr_vmem, NULL) == VK_SUCCESS;
        }
    }
    return can;
}
static int cull_records(void) {
    if (g_cull_records == -2) { const char *e = ENV("LARECOMP_CULL_RECORDS"); g_cull_records = !e || atoi(e) != 0; }
    return g_cull_records;
}
static bool mr_on(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_MESH_RECORDS") || atoi(ENV("LARECOMP_MESH_RECORDS")) != 0;
    return on && gwin_.phys && snap_on();
}
// (the game's thread, before its lists are queued; `after`: the last item queued) the records the CPU changed since last time
static void mr_scan_locked(uint64_t after) {
    static uint8_t *seen;
    static uint32_t gen;
    uint32_t g = atomic_load_explicit(&mr_gen, memory_order_acquire);
    if (!g || atomic_load_explicit(&mr_lost, memory_order_relaxed)) return;
    uint64_t t0 = SDL_GetTicksNS();
    if (!seen && !(seen = malloc(MR_SIZE))) return;
    if (g != gen) memcpy(seen, mr_base, MR_SIZE), gen = g;
    const uint8_t *now = (const uint8_t *)(uintptr_t)mr_addr;
    for (uint32_t at = 0; at < MR_SIZE; at += 4096) {
        if (!memcmp(now + at, seen + at, 4096)) continue;
        for (uint32_t o = at; o < at + 4096; o += MR_REC) {
            if (!memcmp(now + o, seen + o, MR_REC)) continue;
            uint32_t h = atomic_load_explicit(&mr_head, memory_order_relaxed);
            if (h - atomic_load_explicit(&mr_tail, memory_order_acquire) >= MR_Q) { atomic_store(&mr_lost, true); return; }  // (no culling takes them: another area's memory by now)
            MrChange *c = &mr_q[h & (MR_Q - 1)];
            c->after = after, c->gen = g, c->rec = o / MR_REC, c->mask = 0;
            memcpy(c->w, now + o, MR_REC);
            for (uint32_t w = 0; w < MR_REC / 4; w++) c->mask |= (uint32_t)(c->w[w] != ((const uint32_t *)(const void *)(seen + o))[w]) << w;
            memcpy(seen + o, c->w, MR_REC);
            atomic_store_explicit(&mr_head, h + 1, memory_order_release);
        }
    }
    stat_mr_scans++, stat_mr_ns += SDL_GetTicksNS() - t0;
}
static void mr_scan(uint64_t after) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // (one thread submits the frame's lists; should another too)
    pthread_mutex_lock(&lock);
    mr_scan_locked(after);
    pthread_mutex_unlock(&lock);
}
static void mr_bind(void);  // (with mr_apply, by dispatch_compute_)

// Before a draw (stages 0 and 1: the slots the shader reads addresses of, si->ssbo_read) or a dispatch (stage 5: every
// bound slot): the stage's effective storage table, with the copies' addresses where a range is snapshotted. Every
// reader of the table in the draw / dispatch (drv_dedupe, cbuf_info, gmem_direct_pick, gmem_chunk_bind, gfast_prepare,
// vc_mark_sbufs) takes sbufs(stage); st.sbuf itself keeps the game's bindings (rehashed next frame).
static void snap_apply(int stage, uint32_t read_mask) {
    bool on = snap_on();
    for (int i = 0; i < 16; i++)
        if (st.sbuf[stage][i].addr && ((read_mask >> i) & 1)) bind_note(stage == 5 ? 3 : 2, st.sbuf[stage][i].addr, st.sbuf[stage][i].size);
    if (!on) {
        sb_eff_on = mr_due = false;
        if (stage == 5)
            for (int i = 0; i < 16; i++) gw_note("compute storage", st.sbuf[5][i].addr, st.sbuf[5][i].size, st.program ? st.program->stages[5].code_addr : 0);
        return;
    }
    sb_eff_on = true;
    memcpy(sb_eff[stage], st.sbuf[stage], sizeof sb_eff[stage]);
    for (int i = 0; i < 16; i++) {
        Range *r = &sb_eff[stage][i];
        if (r->addr && ((read_mask >> i) & 1)) r->addr = snap_storage(r->addr, r->size, stage == 5);
    }
    if (stage == 5) mr_bind();
    if (stage == 5)
        for (int i = 0; i < 16; i++) gw_note("compute storage", st.sbuf[5][i].addr, st.sbuf[5][i].size, st.program ? st.program->stages[5].code_addr : 0);
}

// The driver constants of a graphics stage (cbuf 0, size bytes): zero but for the stage's storage buffer table at
// base (16 bytes an entry: address low, high, size). Compared by the entries within size.
static VkSpan drv_dedupe(int stage, uint64_t size) {
    static struct { uint64_t seq, size; int stage; Range sb[16]; VkSpan span; } last[2];
    int slot = stage == 1;
    uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
    int ne = size > base ? (int)((size - base + 15) / 16) : 0;
    if (ne > 16) ne = 16;
    uint64_t seq = vk_pending_seq();
    const Range *sb = sbufs(stage);  // (overlap: a snapshotted range's copy)
    if (last[slot].seq == seq && last[slot].size == size && last[slot].stage == stage &&
        !memcmp(last[slot].sb, sb, (size_t)ne * sizeof(Range))) {
        prof_cb_reused++;
        return last[slot].span;
    }
    uint32_t drv[0x800 / 4];
    memset(drv, 0, size);
    for (int i = 0; i < ne; i++) {  // (an entry may run past size: drv is 0x800 bytes, only size of them are copied)
        uint32_t *e = &drv[(base + 16 * i) / 4];
        e[0] = (uint32_t)sb[i].addr;
        e[1] = (uint32_t)(sb[i].addr >> 32);
        e[2] = (uint32_t)sb[i].size;
    }
    VkSpan s = vk_transient_copy(drv, size, 256);
    last[slot].seq = seq; last[slot].size = size; last[slot].stage = stage; last[slot].span = s;
    memcpy(last[slot].sb, sb, (size_t)ne * sizeof(Range));
    prof_cb_copied++;
    return s;
}

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        // The driver constants are made from the stage's buffer bindings (and a dispatch's group size) alone: a draw
        // binding the same ones as the previous draw of its kind, in the same submission, shares that copy. Comparing
        // those few hundred bytes replaced building the 2 KB table and comparing it whole, twice a draw (7% of the
        // render thread, the one that limits the frame rate on slower CPUs).
        uint64_t size = si->cbuf_size[0] > 0x800 ? 0x800 : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (stage != 5 && cbuf_lean()) return ubo_span(drv_dedupe(stage, size), size);
        if (size < 0x500 && stage == 5) size = 0x500;
        const Range *sb = sbufs(stage);  // (overlap: a snapshotted range's copy)
        struct { uint64_t size, sb[16][2], ub[16][2]; uint32_t g[4]; } key;
        memset(&key, 0, sizeof key);
        key.size = size;
        for (int i = 0; i < 16; i++) key.sb[i][0] = sb[i].addr, key.sb[i][1] = sb[i].size;
        if (stage == 5) {
            for (int i = 0; i < 16; i++) key.ub[i][0] = st.ubuf[5][i].addr, key.ub[i][1] = st.ubuf[5][i].size;
            key.g[0] = gx, key.g[1] = gy, key.g[2] = gz;
            extern uint64_t g_gmem_va;
            key.g[3] = (uint32_t)(g_gmem_va >> 8);  // (a new import: another address in the constants)
        }
        // A compute shader reads its uniform buffers through the table below with global memory loads, which reach
        // only the guest memory window: one outside it read zero (Pokémon Z-A: the rain's particle update read its
        // gravity and drag from 0x745... as 0 - every drop stopped after one step). Those get a copy in the ring, made
        // now (its contents at this dispatch: no table shared with an earlier dispatch then).
        uint16_t ucopy = 0;
        if (stage == 5 && si->uses_gmem)
            for (int i = 0; i < 16; i++) {
                uint64_t a = st.ubuf[5][i].addr, sz = st.ubuf[5][i].size;
                if (a && sz && sz <= 0x10000 && (a < gwin_base || a + sz > gwin_base + gwin_max)) ucopy |= 1u << i;
            }
        if (ucopy && !copy_ring_on()) {
            static int nlog;
            if (nlog++ < 4) LOG("[vk] compute uniform buffers outside the gmem window (mask %#x, program %llx): no ring for copies, read as zero\n",
                                ucopy, (unsigned long long)st.program->stages[5].code_addr);
            ucopy = 0;
        }
        static struct { uint64_t seq; __typeof__(key) key; VkSpan span; } last[3];
        int slot = stage == 5 ? 2 : stage == 1 ? 1 : 0;
        uint64_t seq = vk_pending_seq();
        if (!ucopy && last[slot].seq == seq && !memcmp(&last[slot].key, &key, sizeof key)) return ubo_span(last[slot].span, size);
        uint32_t drv[0x800 / 4] = {0};
        if (si->uses_gmem) {  // storage buffers outside the guest memory window: their shader accesses read zero
            static int nlog;
            for (int i = 0; i < 16 && nlog < 30; i++) {
                uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
                if (a && (a < gwin_base || a + sz > gwin_base + gwin_max)) {
                    nlog++;
                    LOG("[vk] storage buffer outside the gmem window: stage %d sb%d %llx+%llx (program %llx)\n", stage, i,
                        (unsigned long long)a, (unsigned long long)sz, (unsigned long long)st.program->stages[stage].code_addr);
                }
            }
        }
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                uint64_t ua = st.ubuf[5][i].addr, us = st.ubuf[5][i].size;
                if ((ucopy >> i) & 1) {
                    uint64_t c = ring_take((us + 255) & ~255ull);
                    if (c) { memcpy((void *)(uintptr_t)c, (const void *)(uintptr_t)ua, us); ua = c; stat_snap_bytes += us; }
                }
                u[0] = (uint32_t)ua; u[1] = (uint32_t)(ua >> 32); u[2] = (uint32_t)us;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)sb[i].addr; e[1] = (uint32_t)(sb[i].addr >> 32); e[2] = (uint32_t)sb[i].size;
            }
            extern uint64_t g_gmem_va, g_gmem_guest, g_gmem_va_size;  // (translate.c maxwell_gmem_bda: the heap by address)
            uint64_t wl_, wn_;
            gmem_window_get(&wl_, &wn_);
            if (g_gmem_va && g_gmem_guest == gwin_base + wl_) {
                uint32_t *e = &drv[GMEM_BDA_OFF / 4];
                uint64_t words = g_gmem_va_size / 4;
                e[0] = (uint32_t)g_gmem_va; e[1] = (uint32_t)(g_gmem_va >> 32); e[2] = words > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)words;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)sb[i].addr;
                e[1] = (uint32_t)(sb[i].addr >> 32);
                e[2] = (uint32_t)sb[i].size;
            }
        }
        VkSpan sp = vk_transient_copy(drv, size, 256);
        last[slot].seq = seq, last[slot].key = key, last[slot].span = sp;
        return ubo_span(sp, size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    // (lazy heap chunks) pointers in it import their chunks: scanned once per shared copy (LARECOMP_VK_NO_SCAN_ONCE=1:
    // at every draw, as before)
    static int scan_once = -1;
    if (scan_once < 0) scan_once = getenv("LARECOMP_VK_NO_SCAN_ONCE") == NULL;
    if (gc_lazy && si->uses_gmem && scan_once) return ubo_span(guest_copy_ex(r.addr, size, true), size);
    if (gc_lazy && si->uses_gmem) gc_scan_pointers((const uint32_t *)(uintptr_t)r.addr, size);
    return ubo_span(guest_copy(r.addr, size), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = gwin_base): the guest memory window imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;
// LARECOMP_VK_GMEM_WINDOW=<MB>: import only the top <MB> of the heap instead of all of it. On the Steam Deck the 3.2 GB host-pointer (userptr) import is
// revalidated by amdgpu at every submit: 1.75 ms x 75 submits a frame, 87 % of the render thread (6.7 fps; 21 fps without the import). Z-A's compute
// storage buffers all sit in an 8 MB spot near the heap's end. gmem_lo: heap offset of the import's first byte (0: the whole heap).
static uint64_t gmem_lo, gmem_window;
#define GM_IN(a, sz) (gmem_buf && (a) >= gwin_base + gmem_lo && (a) + (sz) <= gwin_base + gmem_lo + gmem_size)
#define GM_OFF(a) ((a) - gwin_base - gmem_lo)
// The window is anchored at the end of the physical region (gwin_max: constant for the session, so shaders may bake it): [lo, gwin_max).
// Only with a physical-memory window (no heap), else the whole heap as before. The generated shader code computes ga = addr - base, ok = ga < size,
// so translate_program / build_compute set base and size to the window too (the window changed them by lo: text and buildings read the wrong place).
// default: on an integrated GPU (the Steam Deck: the full import cost 87 % of the render thread), 384 MB, and on any AMD GPU
// on Linux (amdgpu revalidates a userptr import at every submit there too: an RX 7800 XT at ~7 fps with all of it);
// LARECOMP_VK_GMEM_WINDOW=0 imports it all
// The game fills its memory from the top, so the more of the world is loaded, the lower the characters' skinned vertices
// (transform feedback) lie: ~200 MB below the end of the pool at 1x, 265-306 MB with every option turned up or Loading distance
// at 3x (one street of Lumiose). Past the 256 MB this was, they read as zero: the player, Pokémon and people missing or in spikes
// (Steam Deck). 512 MB with a distance above 1x at the start; 384 without, as the distances can be turned up while playing and
// the window can't follow (its base is baked into the shaders). Steam Deck, all effects: 53.6 fps at 256 MB, 51.6 at 512,
// 49.3 at 1024.
static bool gmem_switch2_edition(void) {
    // A .nup's Switch 2 Edition upgrade add-on: the importer writes its RomFS image as aoc/0100f43008c45001.bin.
    // The larger edition's assets reach below the top 256 MB of the physical window, which leaves those textures
    // reading as zero (the world and all of its text black, the HUD art fine): import the whole window instead.
    FILE *f = fopen("extracted/aoc/0100f43008c45001.bin", "rb");
    if (f) fclose(f);
    return f != NULL;
}
static void gmem_window_init(void) {
    const char *w = ENV("LARECOMP_VK_GMEM_WINDOW");
    bool small = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, s2 = false;
#ifdef __linux__
    small = small || g_vk.props.vendorID == 0x1002;
    // A discrete AMD GPU: the Switch 2 Edition's assets reach below the top 256 MB, so import 1 GB (the whole 3.2 GB
    // window costs too much on amdgpu: ~11 fps against 30 at 1 GB on the RX 9070 XT). An APU keeps the small one.
    if (small && g_vk.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && gmem_switch2_edition())
        small = false, s2 = true;
#endif
    bool far = g_settings.draw_dist > 100 || g_settings.appear_dist > 100 || g_settings.load_dist > 100;
    gmem_window = w ? strtoull(w, NULL, 10) << 20 : s2 ? 1024ull << 20 : !small ? 0 : far ? 512ull << 20 : 384ull << 20;
}
static void gmem_window_get(uint64_t *lo, uint64_t *len) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;  // (the translator and the render thread - run_queued_now - both ask)
    pthread_once(&once, gmem_window_init);
    if (!gmem_window || !gwin()->phys || gwin_max <= gmem_window) { *lo = 0; *len = gwin_max; return; }
    // (the window is the game's top <MB> plus the storage copies' ring above it: anchored at the window's end, the
    // 64 MB ring pushed 48 MB of game memory out of the import - read as zero: the player character missing, vertex
    // explosions; b69 on the Deck)
    uint64_t top = gwin()->ring ? gwin_.ring : gwin_max;
    *lo = top > gmem_window ? (top - gmem_window) & ~0xFFFFFull : 0;
    *len = gwin_max - *lo;
}

// Host memory [host, host + size) as a buffer (VK_EXT_external_memory_host; page-aligned). The allocation's result:
// out of memory tells whole_import_probe_oom to go lazy.
static VkResult host_import_ptr(void *host, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem, bool bda) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &mp) != VK_SUCCESS || !mp.memoryTypeBits)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
    VkMemoryAllocateFlagsInfo fl = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &imp, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = bda ? (void *)&fl : (void *)&imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    // (Dozen rounds a heap of 4 MB or more up to 4 MB and opens that much at the pointer: the guest window's 3285 MB
    // asked Direct3D 12 for 3288, the last 3 uncommitted - refused, VK_ERROR_INVALID_EXTERNAL_HANDLE, and the world drew
    // nothing. The tail is committed and the size rounded the same way; the buffer stays the window's size)
    if (g_vk.dozen && size >= (4u << 20) && (size & ((4u << 20) - 1))) {
        uint64_t up = (size + (4u << 20) - 1) & ~(uint64_t)((4u << 20) - 1);
        plat_commit((uint64_t)(uintptr_t)host + size, up - size);
        ai.allocationSize = up;
    }
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) { LOG("[vk] host import: vkAllocateMemory %d (%llu MB, type %u)\n", r, (unsigned long long)(ai.allocationSize >> 20), ai.memoryTypeIndex); return r; }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | (bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VkBuffer buf;
    r = vkCreateBuffer(g_vk.dev, &bi, NULL, &buf);
    if (r != VK_SUCCESS) { LOG("[vk] host import: vkCreateBuffer %d\n", r); vkFreeMemory(g_vk.dev, mem, NULL); return r; }
    r = vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (r != VK_SUCCESS) { LOG("[vk] host import: vkBindBufferMemory %d\n", r); vkDestroyBuffer(g_vk.dev, buf, NULL); vkFreeMemory(g_vk.dev, mem, NULL); return r; }
    *out_buf = buf;
    *out_mem = mem;
    return VK_SUCCESS;
}
// Heap bytes [off, off + size) as a buffer (a page-aligned range of the mapped heap).
static bool host_import(uint64_t off, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem, bool bda) {
    return host_import_ptr((void *)(uintptr_t)(HEAP_BASE + off), size, out_buf, out_mem, bda) == VK_SUCCESS;
}

// One import of the whole heap, tried once at the start where it should fit but not by much (device.c
// whole_import_fits: g_vk.heap_probe): HEAP_MAX of scratch host memory imported and used by one submission, then
// freed. True: it ran out of memory (the import or the submission: issue #205's driver took the import and failed
// the first submission), and the heap is imported in lazy chunks instead - decided here, at device creation (vk_exec_init),
// before any shader is translated or the game starts. Costs: the import pins HEAP_MAX of RAM for a moment (well under a
// second). Any other failure: logged, and the heap is imported as one buffer as before.
// LARECOMP_VK_SIM_HEAP_OOM=1: the probe runs, then reports out of memory (tests the fallback on any GPU).
static bool whole_import_probe_oom(void) {
    const uint64_t size = HEAP_MAX, align = 64 << 10;  // (minImportedHostPointerAlignment: 4 KB here, 64 KB at most)
    const char *sim = getenv("LARECOMP_VK_SIM_HEAP_OOM");
    rec_idle();  // (the queue below is the recorder's: idle and empty while this runs)
    uint64_t t0 = plat_now_ns();
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    const char *step = "host memory";
    void *raw = malloc(size + align);
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    if (raw) {
        step = "import";
        r = host_import_ptr((void *)(((uintptr_t)raw + align - 1) & ~(uintptr_t)(align - 1)), size, &buf, &mem, false);
    }
    if (r == VK_SUCCESS) {  // a submission that uses it: where the driver makes it resident
        step = "submission";
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g_vk.qfam};
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkCommandBuffer cb = VK_NULL_HANDLE;
        r = vkCreateCommandPool(g_vk.dev, &pi, NULL, &pool);
        if (r == VK_SUCCESS) r = vkCreateFence(g_vk.dev, &fi, NULL, &fence);
        if (r == VK_SUCCESS) {
            VkCommandBufferAllocateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                              .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            r = vkAllocateCommandBuffers(g_vk.dev, &ci, &cb);
        }
        if (r == VK_SUCCESS) {
            VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                           .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(cb, &bi);
            vkCmdFillBuffer(cb, buf, 0, 256, 0);         // (zeros into zeroed memory: the start and the end of it)
            vkCmdFillBuffer(cb, buf, size - 256, 256, 0);
            r = vkEndCommandBuffer(cb);
        }
        if (r == VK_SUCCESS) {
            VkCommandBufferSubmitInfo cbs = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
            VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbs};
            r = vkQueueSubmit2(g_vk.queue, 1, &si, fence);
            if (r == VK_SUCCESS) r = vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, 10000000000ull);
        }
    }
    if (r == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
    if (fence) vkDestroyFence(g_vk.dev, fence, NULL);
    if (pool) vkDestroyCommandPool(g_vk.dev, pool, NULL);
    if (buf) vkDestroyBuffer(g_vk.dev, buf, NULL);
    if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
    free(raw);
    bool oom = r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY;
    if (r == VK_SUCCESS && sim && atoi(sim)) { oom = true; r = VK_ERROR_OUT_OF_DEVICE_MEMORY; step = "simulated (LARECOMP_VK_SIM_HEAP_OOM)"; }
    unsigned ms = (unsigned)((plat_now_ns() - t0) / 1000000);
    if (oom)
        LOG("[vk] guest heap: one import of %llu MB ran out of memory (%s, error %d, %u ms): falling back to chunks "
            "imported as the game binds them\n", (unsigned long long)(size >> 20), step, r, ms);
    else if (r != VK_SUCCESS)
        LOG("[vk] guest heap: one import of %llu MB failed to test (%s, error %d, %u ms): one buffer as before\n",
            (unsigned long long)(size >> 20), step, r, ms);
    else
        LOG("[vk] guest heap: one import of %llu MB works here (%u ms)\n", (unsigned long long)(size >> 20), ms);
    return oom;
}

// ---- The guest window's copy in video memory (gmir). Direct3D 12 (Mesa's Dozen) opens the host-pointer import as a
// cross-adapter heap, which the GPU reads uncached: measured on an RTX 4060 Ti (dx12 heaptest), loads 60x slower than
// video memory and atomics 150x, and Z-A's crowd dispatches - loops of atomics on guest memory - took 300-500 ms each
// (the world at ~1 fps). Here the shaders, vertex reads and indirect parameters use a device-local copy of the
// imported range instead (gmem_buf), kept in step both ways:
// - CPU writes: before each submission, the pages the OS write tracking saw written (every query of it marks them,
//   gmir_dirty) are copied from the import into the copy, first thing in the submission (vk_submit_extra's upload
//   buffer, after a full barrier: no earlier submission still reads them);
// - GPU writes: the ranges marked GPU-written while recording (vc_mark_gpu: storage slots, transform feedback) are
//   copied back into the import at the end of the submission. (Stores to addresses no slot names stay in the copy:
//   GPU-only state, as the crowds' - the game's CPU doesn't read those.)
// Off by default (see gmir_mode); LARECOMP_VK_GMEM_MIRROR=1 turns it on, on any GPU. Needs the
// OS write tracking (Windows: the guest window's MEM_WRITE_WATCH); without it, off.
static uint32_t *vc_page_gen;  // (below, with the vertex cache)
static uint32_t vc_gen;
static bool pt_init(void);
#define GMIR_PAGE 4096ull  // (= VC_PAGE)
static int gmir_mode(void) {
    static int m = -1;
    // (off by default: with the window bound in storage windows the crowd shaders' "slowness" turned out to be a loop
    // that never ended - the import in place runs at full speed - and the copy loses GPU stores to addresses no slot
    // names, which the crowds' indirect parameters are: device lost within a minute)
    if (m < 0) { const char *e = getenv("LARECOMP_VK_GMEM_MIRROR"); m = e ? atoi(e) != 0 : 0; }
    return m;
}
static bool gmir_on;
static VkBuffer gmir_host;             // the host-pointer import: the copies' source and destination
static VkDeviceMemory gmir_host_mem;
static uint64_t *gmir_bits;            // per window page (offset / GMIR_PAGE): dirty, in gmir_list
static uint32_t *gmir_list, gmir_n, gmir_cap;
static bool gmir_all;                  // every page (the first upload, or more dirty pages than the list holds)
#define GMIR_BACK 4096
static struct { uint64_t lo, hi; } gmir_back[GMIR_BACK];  // window offsets the GPU writes in this submission
static int gmir_back_n;
#define GMIR_REPORT 65536u  // (LARECOMP_SHADER_GUARD_REPORT: the area past the copy, translate.c maxwell_guard_word)
static VkBuffer gmir_rb;
static VmaAllocation gmir_rb_mem;
static uint32_t *gmir_rb_ptr;
static uint64_t gmir_up_bytes, gmir_back_bytes, gmir_poll_ns;  // (logged every ~10 s)

static void gmir_dirty(uint64_t p) {
    if (!gmir_bits || gmir_all) return;
    if (gmir_bits[p >> 6] >> (p & 63) & 1) return;
    gmir_bits[p >> 6] |= 1ull << (p & 63);
    if (gmir_n < gmir_cap) gmir_list[gmir_n++] = (uint32_t)p;
    else gmir_all = true;
}

static void gmir_back_add(uint64_t lo, uint64_t hi) {
    if (!gmir_on) return;
    if (lo < gmem_lo) lo = gmem_lo;
    if (hi > gmem_lo + gmem_size) hi = gmem_lo + gmem_size;
    if (hi <= lo) return;
    for (int i = gmir_back_n - 1; i >= 0 && i >= gmir_back_n - 8; i--)  // (the recent ones: slots repeat)
        if (lo <= gmir_back[i].hi && hi >= gmir_back[i].lo) {
            if (lo < gmir_back[i].lo) gmir_back[i].lo = lo;
            if (hi > gmir_back[i].hi) gmir_back[i].hi = hi;
            return;
        }
    if (gmir_back_n == GMIR_BACK) {  // (full: the last one grows to cover it)
        if (lo < gmir_back[GMIR_BACK - 1].lo) gmir_back[GMIR_BACK - 1].lo = lo;
        if (hi > gmir_back[GMIR_BACK - 1].hi) gmir_back[GMIR_BACK - 1].hi = hi;
        return;
    }
    gmir_back[gmir_back_n].lo = lo, gmir_back[gmir_back_n].hi = hi;
    gmir_back_n++;
}

static int gmir_cmp(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }

// (vk_submit_extra) the CPU's writes since the last submission, into the copy
static void gmir_upload(void) {
    if (!gmir_on) return;
    static uint64_t *pages;
    enum { POLL = 1 << 18 };  // (1 GB of pages a poll; more: all)
    if (!pages) pages = malloc(sizeof *pages * POLL);
    uint64_t t0 = plat_now_ns(), pg = GMIR_PAGE;
    int n = pages ? plat_written_pages(gwin_base + gmem_lo, gmem_size, pages, POLL, &pg) : -1;
    if (n < 0) gmir_all = true;
    else {
        uint32_t g = ++vc_gen;
        if (n >= POLL) {
            for (uint64_t q = gmem_lo / GMIR_PAGE; q < (gmem_lo + gmem_size) / GMIR_PAGE; q++) vc_page_gen[q] = g;
            gmir_all = true;
        } else for (int k = 0; k < n; k++) {
            uint64_t q = (pages[k] - gwin_base) / GMIR_PAGE;
            vc_page_gen[q] = g;
            gmir_dirty(q);
        }
    }
    gmir_poll_ns += plat_now_ns() - t0;
    if (!gmir_all && !gmir_n) return;
    static VkBufferCopy rg[1024];
    int nr = 0;
    VkCommandBuffer cb = vk_upload_cmd();
    if (gmir_all) {
        rg[nr++] = (VkBufferCopy){0, 0, gmem_size};
        gmir_up_bytes += gmem_size;
        memset(gmir_bits, 0, (HEAP_MAX / GMIR_PAGE + 63) / 64 * 8);
    } else {
        qsort(gmir_list, gmir_n, sizeof *gmir_list, gmir_cmp);
        for (uint32_t i = 0; i < gmir_n; i++) {
            uint64_t q = gmir_list[i];
            gmir_bits[q >> 6] &= ~(1ull << (q & 63));
            uint64_t a = q * GMIR_PAGE;
            if (a < gmem_lo || a >= gmem_lo + gmem_size) continue;
            uint64_t off = a - gmem_lo, len = GMIR_PAGE;
            if (off + len > gmem_size) len = gmem_size - off;
            if (nr && rg[nr - 1].srcOffset + rg[nr - 1].size == off) { rg[nr - 1].size += len; }
            else {
                if (nr == 1024) { rec_CmdCopyBuffer(cb, gmir_host, gmem_buf, (uint32_t)nr, rg); nr = 0; }
                rg[nr++] = (VkBufferCopy){off, off, len};
            }
            gmir_up_bytes += len;
        }
    }
    if (nr) rec_CmdCopyBuffer(cb, gmir_host, gmem_buf, (uint32_t)nr, rg);
    vk_full_barrier(cb);  // (vc_flush's copies, next in this buffer, read the copy)
    gmir_n = 0;
    gmir_all = false;
}

// (vk_submit_extra, at the end of the main buffer) the GPU's writes of this submission, back into guest memory
static void gmir_copy_back(VkCommandBuffer cb) {
    if (!gmir_on || !gmir_back_n) return;
    static VkBufferCopy rg[GMIR_BACK];
    for (int i = 0; i < gmir_back_n; i++) {
        uint64_t off = gmir_back[i].lo - gmem_lo;
        rg[i] = (VkBufferCopy){off, off, gmir_back[i].hi - gmir_back[i].lo};
        gmir_back_bytes += rg[i].size;
    }
    vk_full_barrier(cb);
    rec_CmdCopyBuffer(cb, gmem_buf, gmir_host, (uint32_t)gmir_back_n, rg);
    vk_full_barrier(cb);
    gmir_back_n = 0;
    if (gmir_rb) {  // (LARECOMP_SHADER_GUARD_REPORT) the report area, read back; logged as it arrives
        static int logged;
        uint32_t cnt = gmir_rb_ptr[0];
        if (cnt && logged < 60) {
            for (uint32_t k = 0; k < cnt && k < 400 && logged < 60; k++, logged++) {
                const uint32_t *e = gmir_rb_ptr + 4 + k * 12;
                LOG("[guard] shader %08x stuck at pc %x: r%u=%08x r%u=%08x r%u=%08x r%u=%08x r%u=%08x (%u threads this time)\n", e[1], e[0],
                    e[2], e[3], e[4], e[5], e[6], e[7], e[8], e[9], e[10], e[11], cnt);
            }
        }
        VkBufferCopy rc = {gmem_size, 0, GMIR_REPORT};
        rec_CmdCopyBuffer(cb, gmem_buf, gmir_rb, 1, &rc);
        vk_full_barrier(cb);
    }
    static uint64_t next;
    uint64_t now = SDL_GetTicksNS();
    if (now >= next) {
        extern _Atomic uint64_t vkc_views_made, vkc_views_freed;
        if (next) LOG("[vk] gmem copy: %.1f MB up, %.1f MB back, write tracking polls %.1f ms (last ~10 s); image views made %llu, "
                      "live %llu\n", gmir_up_bytes / 1048576.0, gmir_back_bytes / 1048576.0, gmir_poll_ns / 1e6,
                      (unsigned long long)vkc_views_made, (unsigned long long)(vkc_views_made - vkc_views_freed));
        gmir_up_bytes = gmir_back_bytes = gmir_poll_ns = 0;
        next = now + 10000000000ull;
    }
}

// (gmem_import) the copy in video memory of an import just made: buf / mem become it, the import is kept for the copies
static bool gmir_make(VkBuffer *buf, VkDeviceMemory *mem, uint64_t size) {
    if (!gmir_mode() || !pt_init()) return false;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size + GMIR_REPORT,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
    VkBuffer b;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &b) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_vk.dev, b, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            !(mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            type = i;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = type};
    VkDeviceMemory m;
    if (type == UINT32_MAX || vkAllocateMemory(g_vk.dev, &ai, NULL, &m) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, b, NULL);
        LOG("[vk] gmem copy in video memory: no room for %llu MB, the import is used in place\n", (unsigned long long)(size >> 20));
        return false;
    }
    if (vkBindBufferMemory(g_vk.dev, b, m, 0) != VK_SUCCESS) { vkDestroyBuffer(g_vk.dev, b, NULL); vkFreeMemory(g_vk.dev, m, NULL); return false; }
    if (!gmir_bits) {
        gmir_bits = calloc((HEAP_MAX / GMIR_PAGE + 63) / 64, 8);
        gmir_cap = 1u << 20;
        gmir_list = malloc(sizeof *gmir_list * gmir_cap);
    }
    if (gmir_host) vk_defer_buffer(gmir_host, gmir_host_mem);
    gmir_host = *buf, gmir_host_mem = *mem;
    *buf = b, *mem = m;
    gmir_on = true;
    gmir_all = true;  // (the first submission copies all of it)
    if (ENV("LARECOMP_SHADER_GUARD_REPORT") && !gmir_rb) {
        VkBufferCreateInfo rbi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GMIR_REPORT, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO,
                                       .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo inf;
        if (vmaCreateBuffer(g_vk.vma, &rbi, &aci, &gmir_rb, &gmir_rb_mem, &inf) == VK_SUCCESS) {
            gmir_rb_ptr = inf.pMappedData;
            memset(gmir_rb_ptr, 0, GMIR_REPORT);
            maxwell_guard_word = (uint32_t)(size / 4);
            LOG("[guard] report on: compute shaders that run into their loop bound log where they were\n");
        }
    }
    LOG("[vk] gmem: the import's copy in video memory (%llu MB): shaders read it, kept in step with guest memory "
        "(LARECOMP_VK_GMEM_MIRROR=0: the import in place)\n", (unsigned long long)(size >> 20));
    return true;
}

// Guest window bytes [lo, lo + size) for shader global memory (gmem_info; the window: gwin - the heap, or Pokémon Z-A's
// physical memory)
static bool gmem_import(uint64_t lo, uint64_t size) {
    VkBuffer buf;
    VkDeviceMemory mem;
#ifdef _WIN32
    // (test, #39 #72) LARECOMP_VK_GMEM_PREFAULT=1: every page of the window touched before the import - committed
    // pages the game never wrote have no physical page yet, and a driver that maps only the pages present at the
    // import would fault a shader's read of one. An atomic add of 0: a guest thread's store at the same moment stays.
    const char *pf = ENV("LARECOMP_VK_GMEM_PREFAULT");
    if (pf && atoi(pf)) {
        uint64_t t0 = SDL_GetTicksNS();
        for (uint64_t a = gwin_base + lo; a < gwin_base + lo + size; a += 4096) __atomic_fetch_add((volatile uint32_t *)(uintptr_t)a, 0, __ATOMIC_RELAXED);
        LOG("[vk] gmem prefault: %llu MB touched in %llu ms (LARECOMP_VK_GMEM_PREFAULT)\n", (unsigned long long)(size >> 20),
            (unsigned long long)((SDL_GetTicksNS() - t0) / 1000000));
    }
#endif
    VkResult r = host_import_ptr((void *)(uintptr_t)(gwin_base + lo), size, &buf, &mem, g_vk.gmem_addr);
    if (r != VK_SUCCESS) {
        LOG("[vk] gmem import: %d (%llu MB)\n", r, (unsigned long long)(size >> 20));
        // (#157: a driver refuses an import over pages that aren't committed - the first one found, in 1 MB steps;
        // once, at a failure only: VirtualQuery is slow over the window)
        char st[160];
        for (uint64_t a = gwin_base + lo; a < gwin_base + lo + size; a += 1u << 20)
            if (plat_page_state(a, st, sizeof st) && strncmp(st, "committed", 9)) {
                LOG("[vk] gmem import: guest %llx (window +%llu MB) is %s\n", (unsigned long long)a,
                    (unsigned long long)((a - gwin_base - lo) >> 20), st);
                break;
            }
        return false;
    }
    if (g_vk.gmem_addr) {  // (#39 #72: a page fault's address minus this start is the guest address base + lo + that)
        VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
        uint64_t va = vkGetBufferDeviceAddress(g_vk.dev, &ai);
        LOG("[vk] guest window import at device address [%#llx, %#llx) = guest [%llx, %llx)\n", (unsigned long long)va,
            (unsigned long long)(va + size), (unsigned long long)(gwin_base + lo), (unsigned long long)(gwin_base + lo + size));
        extern uint64_t g_gmem_va, g_gmem_guest, g_gmem_va_size;
        g_gmem_va = va, g_gmem_guest = gwin_base + lo, g_gmem_va_size = size;
    }
    gmem_lo = lo, gmem_size = size;  // (gmir_make's copies use them)
    gmir_make(&buf, &mem, size);
    if (gmem_buf) vk_defer_buffer(gmem_buf, gmem_mem);  // the heap grew: the pending submission may still use the old import
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_lo = lo;
    LOG("[vk] guest heap imported for shader global memory: %llu MB from heap offset %llu MB\n", (unsigned long long)(size >> 20), (unsigned long long)(lo >> 20));
    return true;
}

// Linux, AMD (RADV): the import above is a userptr buffer, and amdgpu checks every page of a userptr buffer again on
// each submission - 3.2 GB of heap, ~45 ms of driver time a frame on a ROG Ally X, Steam Deck, Radeon laptops (issues
// #40, #51). Here the heap is instead allocated by the driver (cached system memory, exported as a dma-buf) and that
// memory is mapped at HEAP_BASE before the game starts, so the GPU sees an ordinary buffer. Called from boot (main.c)
// on the main thread before any guest thread exists; a reboot frees it with gmem_buf (vk_exec_reset) and the guest
// window's reset unmaps it, so the next boot gets fresh zeroed memory. Costs: the whole HEAP_MAX is committed once the
// GPU first uses it, and Linux write tracking can't watch this mapping (the heap is then re-checked like on Beta 4).
// Nothing writes the heap before boot (the start screen doesn't use guest memory): the mapping replaces it unseen.
// The mapping: where the driver has VK_EXT_map_memory_placed (RADV, Mesa 24.1+), it maps the memory at HEAP_BASE
// itself, through its own DRM file as for any vkMapMemory. Else the memory is exported as a dma-buf and that is
// mmapped there - which some systems refuse (issue #92: RX 6800 XT, Mesa 25.0.7, "Permission denied"), and then
// the whole heap was a userptr import again.
// Default on for RADV; LARECOMP_VK_HEAP_DMABUF=0 off, =1 on any Linux driver with dma-buf export or placed maps.
// LARECOMP_VK_HEAP_PLACED=0: the dma-buf mapping even where placed maps exist (tests).
#ifdef __linux__
static bool gmem_dmabuf;  // the heap is the driver's memory mapped at HEAP_BASE
static bool gmem_placed;  // ... by the driver (vkMapMemory2KHR, placed): unmapped through it at a reboot

// The driver maps `mem` (HEAP_MAX, one allocation) at HEAP_BASE. NULL, or why not; HEAP_BASE is ordinary guest
// memory again after a failure.
static const char *heap_map_placed(VkDeviceMemory mem) {
#ifndef VK_EXT_map_memory_placed
    (void)mem;
    return "built without VK_EXT_map_memory_placed";  // (g_vk.map_placed is never set then)
#else
    PFN_vkMapMemory2KHR map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkMapMemory2KHR");
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkUnmapMemory2KHR");
    if (!map2 || !unmap2) return "no vkMapMemory2KHR";
    // First mapped anywhere, to know the driver can map it at all: a placed map replaces what's at HEAP_BASE before
    // the driver's own mmap can fail
    VkMemoryMapInfoKHR mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .memory = mem, .offset = 0, .size = VK_WHOLE_SIZE};
    VkMemoryUnmapInfoKHR ui = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = mem};
    void *p = NULL;
    if (map2(g_vk.dev, &mi, &p) != VK_SUCCESS || !p) return "the driver can't map it";
    unmap2(g_vk.dev, &ui);
    VkMemoryMapPlacedInfoEXT pl = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)(uintptr_t)HEAP_BASE};
    mi.flags = VK_MEMORY_MAP_PLACED_BIT_EXT;
    mi.pNext = &pl;
    p = NULL;
    VkResult r = map2(g_vk.dev, &mi, &p);
    if (r == VK_SUCCESS && p == (void *)(uintptr_t)HEAP_BASE) return NULL;
    if (r == VK_SUCCESS) unmap2(g_vk.dev, &ui);
    // (the old mapping may be gone: plain zeroed memory again, registered for write tracking like a reboot's)
    if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + HEAP_MAX)) FATAL("cannot restore the guest heap mapping\n");
    return "the driver's placed mapping failed";
#endif
}

// The driver memory heap at a reboot (vk_exec_reset, GPU idle, guest threads stopped): the driver's mapping is left
// as a reserved range (or unmapped), then HEAP_BASE gets fresh zeroed guest memory at once, so no hole is left in the
// guest window until the window's reset.
static void heap_unmap_placed(void) {
    if (!gmem_placed) return;
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkUnmapMemory2KHR");
    VkMemoryUnmapInfoKHR ui = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = gmem_mem,
                               .flags = 0};
#ifdef VK_EXT_map_memory_placed
    if (g_vk.unmap_reserve) ui.flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT;
#endif
    if (unmap2) unmap2(g_vk.dev, &ui);
    gmem_placed = false;
}

static bool guest_heap_dmabuf(void) {
    if (gmem_buf || !g_vk.dev || !(g_vk.dmabuf || g_vk.map_placed) || getenv("LARECOMP_VK_NO_GMEM")) return false;
    const char *e = getenv("LARECOMP_VK_HEAP_DMABUF");
    if (e ? !atoi(e) : !strstr(g_vk.props.deviceName, "RADV")) return false;
    // Pokémon Z-A has no heap: its memory is the window (gwin: physical memory, 7676b00000 on 2.0.2), past the end of this
    // mapping. gmem_buf set here kept gmem_info from importing that window, so shaders read this empty buffer: the world
    // and all text black, the HUD art and 60 fps intact, no error (RX 7800 XT, RADV; an APU's system heap is too small to
    // get here, which is why the Steam Deck never showed it). Asked of the files as gmem_chunk_shift does: this runs
    // before the boot sets g_game_is_la. LARECOMP_VK_HEAP_DMABUF=1 still forces it.
    extern bool game_files_are_la(const char *game_dir);
    if (!e && (!g_game_is_la || !game_files_are_la("extracted"))) return false;
    const uint64_t size = HEAP_MAX;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT;  // (cached: the game's CPU work runs in it)
    int type = -1;
    uint64_t largest = 0;  // (the largest heap with a cached host-visible type, for the log when none is big enough)
    for (uint32_t i = 0; i < mp.memoryTypeCount && type < 0; i++) {
        if ((mp.memoryTypes[i].propertyFlags & want) != want) continue;
        uint64_t hs = mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size;
        if (hs >= size) type = (int)i;
        else if (hs > largest) largest = hs;
    }
    if (type < 0) {
        if (largest)  // (Steam Deck: a 3072 MB system heap)
            LOG("[vk] heap as driver memory: the driver's cached system memory heap (%llu MB) is smaller than the guest heap "
                "(%llu MB)\n", (unsigned long long)(largest >> 20), (unsigned long long)(size >> 20));
        else LOG("[vk] heap as driver memory: no cached host-visible memory type\n");
        return false;
    }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    const char *pe = getenv("LARECOMP_VK_HEAP_PLACED");
    bool placed = g_vk.map_placed && (!pe || atoi(pe));
    if (!placed && !g_vk.dmabuf) { LOG("[vk] heap as driver memory: no way to map it here\n"); return false; }
    bi.pNext = placed ? NULL : &eb;  // (an exportable buffer only for the dma-buf mapping)
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { LOG("[vk] heap as driver memory: buffer failed\n"); return false; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    if (!(req.memoryTypeBits & (1u << type))) {
        LOG("[vk] heap as driver memory: memory type %d not allowed for the buffer\n", type);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    if (req.size != size) {  // (the mapping must cover exactly the heap: guest memory follows it)
        LOG("[vk] heap as driver memory: the allocation would be %llu bytes, not %llu\n", (unsigned long long)req.size,
            (unsigned long long)size);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = buf};
    VkExportMemoryAllocateInfo ex = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                     .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = placed ? (void *)&ded : (void *)&ex,
                               .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) { LOG("[vk] heap as driver memory: allocation failed (%d)\n", r); vkDestroyBuffer(g_vk.dev, buf, NULL); return false; }
    const char *why = NULL;
    if (placed) {
        why = vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS ? "binding failed" : heap_map_placed(mem);
        if (why) {
            LOG("[vk] heap as driver memory: placed mapping at %llx failed (%s): the heap is shared as before\n",
                (unsigned long long)HEAP_BASE, why);
            vkDestroyBuffer(g_vk.dev, buf, NULL);
            vkFreeMemory(g_vk.dev, mem, NULL);
            return false;
        }
        gmem_placed = true;
        goto mapped;
    }
    PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdKHR");
    VkMemoryGetFdInfoKHR fi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem,
                               .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    if (!get_fd || get_fd(g_vk.dev, &fi, &fd) != VK_SUCCESS || fd < 0) why = "no dma-buf for it";
    // First mapped anywhere, to know the driver lets it be mapped at all: MAP_FIXED unmaps what's at HEAP_BASE before
    // the driver is asked, so a refusal there would leave the heap unmapped (review of 2c27f3d)
    if (!why) {
        void *probe = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (probe == MAP_FAILED) why = strerror(errno);
        else munmap(probe, size);
        if (probe == MAP_FAILED) LOG("[vk] heap as driver memory: the dma-buf can't be mapped (%s)\n", why);
    }
    if (!why && mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) !=
                    (void *)(uintptr_t)HEAP_BASE) {
        why = strerror(errno);
        // (the old mapping is gone: plain zeroed memory again, registered for write tracking like a reboot's)
        if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + size)) FATAL("cannot restore the guest heap mapping\n");
    }
    if (fd >= 0) close(fd);  // (the mapping keeps the dma-buf)
    VkResult br = why ? VK_SUCCESS : vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (!why && br != VK_SUCCESS) {
        why = "binding failed";
        if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + size)) FATAL("cannot restore the guest heap mapping\n");
    }
    if (why) {
        LOG("[vk] heap as driver memory: mapping at %llx failed (%s): the heap is shared as before\n",
            (unsigned long long)HEAP_BASE, why);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        vkFreeMemory(g_vk.dev, mem, NULL);
        return false;
    }
mapped:;
    // the game expects a zeroed heap; the kernel hands out zeroed pages, but 8 spread pages are checked to be sure
    static const uint8_t zero_page[4096];
    for (int i = 0; i < 8; i++)
        if (memcmp((const void *)(uintptr_t)(HEAP_BASE + size / 8 * i), zero_page, sizeof zero_page)) {
            LOG("[vk] heap as driver memory: not zeroed, clearing it\n");
            memset((void *)(uintptr_t)HEAP_BASE, 0, size);
            break;
        }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_dmabuf = true;
    LOG("[vk] guest heap as driver memory (%s, memory type %d): %llu MB at %llx - all of it is held in system memory "
        "once the GPU first uses it\n", gmem_placed ? "placed map" : "dma-buf", type, (unsigned long long)(size >> 20), (unsigned long long)HEAP_BASE);
    return true;
}
#endif

// The guest heap's GPU memory on Linux: the driver's own (above) where it can be, else host-pointer imports - the
// whole heap (gmem_import) or 16 MB chunks as draws first bind them (gc_lazy: RADV without the dma-buf heap, Steam
// Deck; GPUs whose storage buffers can't span the heap). On Mesa's drivers every such import is a userptr buffer, and
// page write tracking (platform/linux.c: userfaultfd write protection, PAGEMAP_SCAN) changes the protection of pages
// inside them: each tracking query over vertex or texture memory is an MMU-notifier invalidation of the imports it
// overlaps, so the kernel driver waits for the GPU to finish with them and checks their pages again at the next
// submission (amdgpu; the CPU and GPU stop overlapping - Steam Deck, issue #181: 30 fps on Beta 4, 20 with tracking
// over the whole-heap import). Chunks only make the re-check smaller, not the wait. So with any userptr import,
// tracking is off, as on Beta 4 (the vertex cache and the texture checks go without it). NVIDIA's own driver pins
// the pages instead and keeps it. Decided here, at boot, before any query protected a page. LARECOMP_WRITE_TRACKING=1:
// on anyway.
static bool gmem_userptr;  // the heap is imported by host pointer: userptr (vertex cache default, vcache_lookup)
static bool heap_is_userptr(void) { return gmem_userptr; }  // (the storage write watch: off over a userptr import)
static const char *heap_tracking_reason(void) {  // (overlap_on: why there is no page write tracking here)
    if (gmem_userptr) return "the guest heap is a userptr import, which the OS can't track";
#ifdef __linux__
    if (gmem_dmabuf) return "the guest heap is driver memory (dma-buf), which the OS can't track";
    return "no userfaultfd write tracking or PAGEMAP_SCAN (Linux 6.7+)";
#else
    return "the guest window has no write watch";
#endif
}
// The whole heap as one userptr import (not chunks) on AMD: each submission has amdgpu check all of its pages
static bool heap_whole_userptr(void) { return gmem_userptr && !gc_lazy && g_vk.props.vendorID == 0x1002; }

void backend_guest_heap_prepare(void) {
    gmem_userptr = false;
#ifdef __linux__
    guest_heap_dmabuf();
#endif
    if (!g_vk.dev) return;
    gmem_chunk_shift();  // (the chunk / lazy decision, before the first draw binds anything)
#ifdef __linux__
    // driver memory: write tracking can't watch that mapping (its queries over the heap would fail; PAGEMAP_SCAN
    // refuses a range without userfaultfd write protection), so it's off there too
    if (gmem_dmabuf) { plat_write_tracking_off("the guest heap is driver memory"); return; }
    if (!g_vk.host_import || getenv("LARECOMP_VK_NO_GMEM") || g_vk.props.vendorID == 0x10DE) return;
    gmem_userptr = true;
    plat_write_tracking_off(gc_lazy ? "the guest heap is imported in userptr chunks" : "the guest heap is a userptr import");
#endif
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = ENV("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import || gc_lazy;  // (lazy: chunks instead)
    uint64_t want = (gwin_want() + 0xFFFF) & ~0xFFFFull;
    if (want > gwin_max) want = gwin_max;
    uint64_t wlo, wlen;
    gmem_window_get(&wlo, &wlen);
    if (!gmem_window) wlo = 0;
    static int nlog;
    if (!nlog++) LOG("[vk] gmem: window %llu MB, import %s\n", (unsigned long long)(want >> 20), off ? "off" : "on");
    if (!off && want > gmem_lo + gmem_size && !gmem_import(wlo, want - wlo)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size + (gmir_on ? GMIR_REPORT : 0)};
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// ---- the guest heap for shaders in chunks (shader.h maxwell_gmem_chunk_shift)
// Chunks for two reasons:
// - a GPU whose storage buffers can't span HEAP_MAX (maxStorageBufferRange: 1 GB on Intel): binding one range past
//   that limit is out of spec, and the UHD 630's driver then read garbage beyond 1 GB: dark lighting, black objects
//   (issue #8). Lazy chunks as below (device.c lazy_heap_predicted); where they aren't possible (or with
//   LARECOMP_VK_GMEM_LAZY=0), windows of the one imported heap, one binding each;
// - lazy import (gmem_lazy): on Linux/AMD the import is a userptr buffer and amdgpu checks every page of such a buffer
//   again on each submission - 3.2 GB of heap, ~45 ms of driver time a frame (issues #40, #51). The dma-buf heap
//   (guest_heap_dmabuf) avoids that, but needs a cached host-visible memory type that can hold HEAP_MAX, and APUs
//   have none (Steam Deck: a 3072 MB system heap; Ryzen 3200G: 3172 MB, so the 3220 MB import is also over its GTT
//   budget: issues #40, #92). The GPU itself reads only a little of the heap in place: 73 MB over a four-area tour
//   (vertex and index data 67 MB, storage buffers 9 MB), 15-28 MB a frame, scattered over the whole 3.25 GB (measured
//   on the Metal backend, which binds the same ranges). So each 16 MB chunk is imported on its own when a draw or
//   dispatch first binds a range in it (23 chunks, 368 MB, over that tour), and only the imported chunks exist for the
//   driver to check: a fraction of the pages, under the GTT budget, and still the game's own memory (nothing to copy
//   back). Vertex and index data bind their chunk directly; shaders (LDG/STG) take the chunk's device address and
//   size from a table (GChunks, rewritten when a chunk is imported) and go through a buffer reference after a bounds
//   check: a chunk not imported has size 0, the access reads 0 / drops the store, and the shader counts it in GMiss
//   with the lowest word index hit: such a chunk (a pointer the game keeps in a uniform buffer, which no bind told us
//   about) is imported for the next frame, and the count is in the stats (after a chunk's first use it should stay 0).
//   Buffer device addresses are enabled only where this mode will be used (device.c lazy_heap_predicted): on RADV
//   they put every allocation on the driver's global BO list.
//   Default on RADV when the dma-buf heap doesn't apply, wherever one storage buffer can't span the heap and where the
//   system memory heap (or its budget) can't hold one import of it (8 GB laptops: issue #205), and where one import
//   was tried at the start and ran out of memory (whole_import_probe_oom; LARECOMP_VK_SIM_HEAP_OOM=1 simulates it);
//   LARECOMP_VK_GMEM_LAZY=1 anywhere (tests), =0 off.
// LARECOMP_VK_GMEM_CHUNK_MB=<n> forces chunks of n MB (a power of two, 1 GB at most), =0 one buffer.
#define GC_MAX GMEM_CHUNKS_MAX
static struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t size, addr;  // (addr: the chunk's device address, lazy mode)
} gc[GC_MAX];
static int gc_n;             // chunks over HEAP_MAX
static uint32_t gc_shift;    // 0: one buffer
static bool gc_lazy;         // imports per chunk (else windows of gmem_buf)
static VkBuffer gc_dummy, gc_miss_buf;
static VmaAllocation gc_dummy_mem, gc_miss_mem;
static uint32_t *gc_miss;    // GMiss, host-visible: per chunk, accesses that found no chunk, then the lowest word index
static VkDescriptorSetLayout gc_layout;
static VkDescriptorSet gc_set;
static uint64_t gc_set_seq;
static uint32_t gc_gen, gc_set_gen;  // (gen: bumped when a chunk is imported; the set is rebuilt per submission and gen)
static int gc_scanned;                // chunks imported for a pointer found in a uniform buffer
static uint8_t gc_remembered[GC_MAX]; // chunks shaders reached without a bind (a miss, a pointer): imported again after a reboot
                                      // and, through cache/gmem_chunks.txt, at the next start (a machine misses a chunk once)
static bool gc_file_loaded;
static uint64_t gc_remembered_heap;   // the heap size the remembered chunks were imported at this boot (0: not yet)

// cache/gmem_chunks.txt: one heap byte offset (hex) per line of a chunk shaders reached without a bind. Offsets, not
// chunk numbers: the chunk size depends on the GPU. Loaded once, into gc_remembered; written whenever one is added.
static void gc_remembered_load(void) {
    if (gc_file_loaded) return;
    gc_file_loaded = true;
    FILE *f = fopen("cache/gmem_chunks.txt", "r");
    if (!f) return;
    char line[64];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long off = strtoull(line, NULL, 16);
        int k = (int)(off >> gc_shift);
        if (k >= 0 && k < gc_n && !gc_remembered[k]) { gc_remembered[k] = 1; n++; }
    }
    fclose(f);
    if (n) LOG("[vk] guest heap: %d chunks shaders reached without a bind last time (cache/gmem_chunks.txt): imported at the start\n", n);
}
static void gc_remembered_save(void) {
    mkdir("cache", 0755);
    FILE *f = fopen("cache/gmem_chunks.txt.tmp", "w");
    if (!f) return;
    for (int k = 0; k < gc_n; k++)
        if (gc_remembered[k]) fprintf(f, "%llx\n", (unsigned long long)((uint64_t)k << gc_shift));
    fclose(f);
    remove("cache/gmem_chunks.txt");
    rename("cache/gmem_chunks.txt.tmp", "cache/gmem_chunks.txt");
}
static void gc_remember(int k) {
    if (gc_remembered[k]) return;
    gc_remembered[k] = 1;
    gc_remembered_save();
}
static int gc_imported;
static uint64_t gc_imported_bytes, stat_gc_misses;

static bool gmem_lazy(void) {
    static int lazy = -1;
    if (lazy >= 0) return lazy;
    lazy = g_vk.lazy_heap;
    if (!lazy && g_vk.heap_probe && !getenv("LARECOMP_VK_NO_GMEM")) lazy = whole_import_probe_oom();
    if (lazy && (!g_vk.host_import || !g_vk.bda || !g_vk.ssbo_chunks)) {
        LOG("[vk] lazy heap import: not possible here (%s)\n", !g_vk.host_import ? "no host memory import" : !g_vk.bda ? "no buffer device addresses" : "no stores from fragment / vertex shaders");
        lazy = 0;
    }
    return lazy;
}

// Decided once (pthread_once): the render thread's draws, the translation and pipeline workers and the boot
// (backend_guest_heap_prepare) all ask, and a second caller must not see a half-made decision (shift is 0 until the
// fit loop below ends - a shader translated then would use one buffer while draws bind chunks).
static int gc_shift_decided = -1;
static void gmem_chunk_decide(void);
static pthread_once_t gc_decide_once = PTHREAD_ONCE_INIT;
static uint32_t gmem_chunk_shift(void) {
    pthread_once(&gc_decide_once, gmem_chunk_decide);
    return (uint32_t)gc_shift_decided;
}
static void gmem_chunk_decide(void) {
    int shift;
    // Pokémon Z-A has no heap: its window (gwin: physical memory) is imported as one buffer, as before the chunks -
    // they are laid over HEAP_BASE / HEAP_MAX (data root's extracted/: asked here, the boot may come after this)
    extern bool game_files_are_la(const char *game_dir);
    if (!g_game_is_la || !game_files_are_la("extracted")) {
        gc_lazy = maxwell_gmem_lazy = maxwell_gmem_fs_miss = false;
        gc_shift = 0, gc_n = 0, gc_shift_decided = 0;
        // Windows of the one import (no lazy chunks) where one storage buffer can't span the window: Dozen (DirectX 12)
        // takes a storage buffer of 2^27 words at most (a raw view's elements: 512 MB; it reports 128), and every
        // read past that came back 0 - Z-A's crowd shaders took a jump table entry of 0 and looped back to their
        // start for good, the world drew nothing. LARECOMP_VK_GMEM_CHUNK_MB=<MB>: windows of that size on any GPU.
        const char *e = getenv("LARECOMP_VK_GMEM_CHUNK_MB");
        int sh = 0;
        if (e) { uint64_t b = strtoull(e, NULL, 10) << 20; if (b) sh = 63 - __builtin_clzll(b); }
        else if (g_vk.dozen) sh = 29;
        // (AMD as well, whatever it reports - 4095 MB on an RX 9060 XT: past 2 GB into one buffer its reads go wrong as if
        // the offset were a signed 32-bit number. The page faults of #146-#151 were always 960-980 MB BELOW the window's
        // start = 4096 MB minus an offset of ~3.1 GB, near the top of the 3.2 GB window; the device losses after the
        // crowd shaders (#154 #159 #162, a TDR) are Dozen's endless loop on reads that came back wrong. With 512 MB
        // windows no offset reaches 2 GB: #151's RX 9060 XT played 31 min on Vulkan past its old crash, test-amd-windows.
        // =0 above: one buffer, as before)
        else if (g_vk.props.vendorID == 0x1002) sh = 29;
        // (also wherever one storage buffer can't reach the whole window: binding past maxStorageBufferRange is out of
        // spec, and a driver may read 0 there as Dozen did - the crowd shaders' endless loop. Intel: 1 GB, #153)
        uint64_t lim = g_vk.props.limits.maxStorageBufferRange;
        if (!sh && !e && lim && gwin_max > lim) sh = lim >= (1ull << 29) ? 29 : 63 - __builtin_clzll(lim);
        if (sh > 30) sh = 30;
        uint64_t span = gwin_max;
        int n = sh ? (int)((span + (1ull << sh) - 1) >> sh) : 0;
        uint32_t per_stage = g_vk.props.limits.maxPerStageDescriptorStorageBuffers;
        if (sh && (n > GC_MAX || (uint32_t)n + 8 > per_stage)) {
            LOG("[vk] guest memory windows of %llu MB: %d don't fit (%u storage buffers a stage): one buffer\n",
                (unsigned long long)(1ull << sh) >> 20, n, per_stage);
            sh = 0, n = 0;
        }
        if (sh) {
            gc_shift = (uint32_t)sh, gc_n = n, gc_shift_decided = sh;
            LOG("[vk] guest memory: the game's window bound to shaders in %d windows of %llu MB (one storage buffer reaches "
                "%llu MB here)\n", n, (unsigned long long)(1ull << sh) >> 20, (unsigned long long)g_vk.props.limits.maxStorageBufferRange >> 20);
            return;
        }
        LOG("[vk] guest memory: one import of the game's window (%llu MB; one storage buffer reaches %llu MB here)\n",
            (unsigned long long)(gwin_max >> 20), (unsigned long long)(lim >> 20));
        return;
    }
    const char *e = getenv("LARECOMP_VK_GMEM_CHUNK_MB");
    uint64_t lim = g_vk.props.limits.maxStorageBufferRange;
    gc_lazy = gmem_lazy();
    shift = 0;
    if (e) { uint64_t b = strtoull(e, NULL, 10) << 20; if (b) shift = 63 - __builtin_clzll(b); }
    else if (gc_lazy) shift = 24;
    else if (HEAP_MAX > lim && lim) shift = 63 - __builtin_clzll(lim);
    if (shift > 30) shift = 30;  // (1 GB at most: NVIDIA computes a block's length in signed 32 bits, a 2 GB range reads as negative)
    // The table holds GC_MAX chunks at most, and a stage's storage buffers (the windows, gfast, binding 17) its limit
    // (Intel: 200): a chunk size that doesn't fit grows until it does (4 MB asked for -> 16 MB). One buffer only where
    // one buffer is within maxStorageBufferRange.
    int asked = shift, n = 0;
    uint32_t per_stage = g_vk.props.limits.maxPerStageDescriptorStorageBuffers, per_set = g_vk.props.limits.maxDescriptorSetStorageBuffers;
    if (shift && gc_lazy && !g_vk.ssbo_chunks) {
        LOG("[vk] guest heap chunks: not possible here (no stores from fragment / vertex shaders): one buffer\n");
        shift = 0;
    }
    while (shift) {
        n = (int)((HEAP_MAX + (1ull << shift) - 1) >> shift);
        bool fits = n <= GC_MAX && (gc_lazy || ((uint32_t)n + 8 <= per_stage && (uint32_t)n + 1 <= per_set));
        if (fits) break;
        if ((1ull << shift) >= HEAP_MAX) { shift = 0; break; }  // (not even one chunk fits: one buffer)
        shift++;
    }
    if (shift != asked && asked)
        LOG("[vk] guest heap chunks of %llu MB don't fit here (%d chunks at most, %u storage buffers a stage, %u a set): %s\n",
            (unsigned long long)(1ull << asked) >> 20, GC_MAX, per_stage, per_set, shift ? "larger chunks" : "one buffer");
    if (!shift && HEAP_MAX > lim && lim) LOG("[vk] warning: one storage buffer over the heap exceeds this GPU's %llu MB range\n", (unsigned long long)lim >> 20);
    if (!shift) gc_lazy = false;
    gc_shift = (uint32_t)shift;
    gc_n = shift ? n : 0;
    maxwell_gmem_lazy = gc_lazy;
    maxwell_gmem_fs_miss = gc_lazy && getenv("LARECOMP_VK_GMEM_FS_MISS") && atoi(getenv("LARECOMP_VK_GMEM_FS_MISS")) != 0;
    if (maxwell_gmem_fs_miss) LOG("[vk] lazy chunks: every fragment shader counts misses, no early tests (LARECOMP_VK_GMEM_FS_MISS)\n");
    if (shift) LOG("[vk] guest heap bound to shaders in %llu MB %s (storage buffers up to %llu MB here)\n",
                   (unsigned long long)(1ull << shift) >> 20, gc_lazy ? "chunks, imported as the game binds them" : "windows", (unsigned long long)lim >> 20);
    gc_shift_decided = shift;
}

// The heap mapped so far, as the imports see it (SetHeapSize; pages beyond it don't exist yet).
static uint64_t gmem_heap_size(void) {
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    uint64_t ring = snap_ring_end();  // (overlap: the storage copies' ring right after the heap is the GPU's too)
    if (ring > want) want = ring;
    return want > HEAP_MAX ? HEAP_MAX : want;
}

static bool host_import(uint64_t off, uint64_t size, VkBuffer *buf, VkDeviceMemory *mem, bool bda);

// Lazy mode: chunk k imported (again, if the heap grew into it since). False: not mapped yet / the import failed.
static bool gc_import(int k) {
    uint64_t off = (uint64_t)k << gc_shift, heap = gmem_heap_size();
    if (k < 0 || k >= gc_n || off >= heap) return false;
    uint64_t size = heap - off < (1ull << gc_shift) ? heap - off : 1ull << gc_shift;
    if (gc[k].buf && gc[k].size >= size) return true;
    VkBuffer buf;
    VkDeviceMemory mem;
    if (!host_import(off, size, &buf, &mem, true)) {
        static int warned;
        if (warned++ < 8) LOG("[vk] guest heap chunk %d (%llu MB at +%llu MB): import failed\n", k, (unsigned long long)size >> 20, (unsigned long long)off >> 20);
        return false;
    }
    if (gc[k].buf) {  // (the heap grew into the chunk: the pending submission may still use the old import)
        vk_defer_buffer(gc[k].buf, gc[k].mem);
        gc_imported_bytes -= gc[k].size;
    } else {
        gc_imported++;
    }
    VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
    gc[k].buf = buf; gc[k].mem = mem; gc[k].size = size;
    gc[k].addr = vkGetBufferDeviceAddress(g_vk.dev, &ai);
    gc_imported_bytes += size;
    gc_gen++;
    return true;
}

// (snap_on, lazy chunks) The chunk holding the end of the game's heap may have been imported before the ring was
// decided, short of it: imported again over the ring (gc_import replaces it; the old import goes once its submissions
// are done). snap_state is set before this runs, so gmem_heap_size's answer includes the ring here.
static void snap_ring_import_tail(void) {
    if (!gc_lazy || !gc_shift) return;
    for (int k = (int)(snap_base >> gc_shift); k <= (int)((snap_base + SNAP_RING - 1) >> gc_shift) && k < gc_n; k++)
        if (gc[k].buf && gc[k].size < gmem_heap_size() - ((uint64_t)k << gc_shift)) gc_import(k);
}

// Pointers the game keeps in its uniform buffers (the lighting pass's light list, the grass's instance tables): the
// chunk a shader reaches that way has no storage buffer bound over it, so it is imported from the uniform buffer's
// contents - which the per-draw copy reads anyway - before the draw. Without this the first frame in such a chunk
// read 0 (chunk 47 at +752 MB at every scene entry, chunk 50 at the first grass cut: 576 misses over a tour). An
// 8-byte-aligned word pair that happens to look like a heap address imports a chunk for nothing: bounded, and logged.
#define GC_SCAN_MAX 48
static int gc_scan_warned;
static void gc_scan_pointers(const uint32_t *w, uint64_t bytes) {
    uint64_t heap = gmem_heap_size();
    prof_scan_calls++;
    prof_scan_bytes += bytes;
    for (uint64_t i = 0; i + 1 < bytes / 4; i += 2) {
        uint64_t v = (uint64_t)w[i] | (uint64_t)w[i + 1] << 32;
        if (v < HEAP_BASE || v - HEAP_BASE >= heap) continue;
        int k = (int)((v - HEAP_BASE) >> gc_shift);
        if (k >= gc_n || gc[k].buf) continue;
        if (gc_scanned >= GC_SCAN_MAX) {
            if (!gc_scan_warned++) LOG("[vk] guest heap: %d chunks imported for pointers in uniform buffers: no more\n", gc_scanned);
            return;
        }
        if (gc_import(k)) {
            gc_scanned++;
            gc_remember(k);
            LOG("[vk] guest heap chunk %d (+%llu MB): a pointer in a uniform buffer (%llx): imported\n", k,
                (unsigned long long)((uint64_t)k << gc_shift) >> 20, (unsigned long long)v);
        }
    }
}

// Whether a pointer scan can still import anything: some chunk of the heap mapped so far isn't imported (and the
// scan's import limit isn't used up). Once every chunk is in, the scans are skipped (guest_copy_ex).
static bool gc_scan_needed(void) {
    static uint64_t c_heap;
    static uint32_t c_gen;
    static int c_scanned = -1, c_warned;
    static bool c_need = true;
    uint64_t heap = gmem_heap_size();
    if (heap != c_heap || gc_gen != c_gen || gc_scanned != c_scanned || gc_scan_warned != c_warned) {
        c_heap = heap; c_gen = gc_gen; c_scanned = gc_scanned; c_warned = gc_scan_warned;
        c_need = false;
        if (gc_scanned < GC_SCAN_MAX || !gc_scan_warned) {
            int n = (int)((heap + (1ull << gc_shift) - 1) >> gc_shift);
            if (n > gc_n) n = gc_n;
            for (int k = 0; k < n && !c_need; k++) c_need = !gc[k].buf;
        }
    }
    return c_need;
}

// A heap range a draw or dispatch binds: its chunks get imported (lazy mode), and the chunk after it as well - the
// game's storage buffers are bound with sizes the shaders read past (the lighting pass's tile list: the misses sat
// 1-9 MB into the chunk after the bound range), and a size of 0 means "the rest of the buffer".
static void gc_touch(uint64_t off, uint64_t size) {
    if (!gc_lazy || off >= HEAP_MAX) return;
    int k0 = (int)(off >> gc_shift), k1 = (int)((off + (size ? size : 1) - 1) >> gc_shift) + 1;
    if (k1 >= gc_n) k1 = gc_n - 1;
    for (int k = k0; k <= k1; k++) if (!gc[k].buf) gc_import(k);
}

// The chunk set's layout: lazy mode the table (GChunks), GMiss and the draw's chunks (GDir<k>); windows one storage
// binding each (shader.h).
// (once: pipeline layouts are made on the build workers, sets on the render thread)
static pthread_once_t gc_layout_once = PTHREAD_ONCE_INIT;
static void gmem_chunk_layout_make(void);
static VkDescriptorSetLayout gmem_chunk_layout(void) {
    pthread_once(&gc_layout_once, gmem_chunk_layout_make);
    return gc_layout;
}
static void gmem_chunk_layout_make(void) {
    gmem_chunk_shift();  // (gc_lazy / gc_n decided)
    VkShaderStageFlags st_ = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    static VkDescriptorSetLayoutBinding lb[GC_MAX];
    uint32_t nb = 0;
    if (gc_lazy) {
        lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_CHUNK_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, st_, NULL};
        lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_MISS_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
        for (int k = 0; k < GMEM_DIRECT_MAX; k++)
            lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_DIRECT_BINDING + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
    } else {
        for (int k = 0; k < gc_n; k++) lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_CHUNK_BINDING + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
    }
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nb, .pBindings = lb};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &gc_layout));
}

// The chunk set for the pending submission: the table of imported chunks, GMiss and the draw's chunks dk[k] (-1: none)
// as GDir<k> (lazy), or the windows. Lazy sets are kept per submission and chunk generation, keyed by dk: a frame has a
// handful of storage buffer chunk combinations, so a draw binds a set it already has (no allocation, no update).
#define GC_SET_CACHE 32
static uint64_t gc_direct_bytes(int k) {  // (GDir<k>'s range: the chunk, within the storage buffer range limit)
    uint64_t lim = g_vk.props.limits.maxStorageBufferRange;
    return lim && gc[k].size > lim ? lim & ~3ull : gc[k].size;
}
static VkDescriptorSet gmem_chunk_set(const int dk[GMEM_DIRECT_MAX]) {
    if (!gc_dummy) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gc_dummy, &gc_dummy_mem, &info));
        memset(info.pMappedData, 0, 4096);
        bi.size = sizeof(uint32_t) * 2 * GC_MAX;  // n[GC_MAX] accesses, w[GC_MAX] lowest word index hit
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gc_miss_buf, &gc_miss_mem, &info));
        gc_miss = info.pMappedData;
        memset(gc_miss, 0, sizeof(uint32_t) * GC_MAX);
        memset(gc_miss + GC_MAX, 0xFF, sizeof(uint32_t) * GC_MAX);
    }
    uint64_t seq = vk_pending_seq();
    // A boot, or a reboot: the chunks shaders reached without a bind last time (this process, or cache/gmem_chunks.txt),
    // before they miss again. Once a boot per heap size (a chunk beyond the heap mapped so far comes when it grows) -
    // not "while nothing is imported": copies and storage buffers import chunks before the first set is built.
    if (gc_lazy && gc_remembered_heap != gmem_heap_size()) {
        gc_remembered_heap = gmem_heap_size();
        gc_remembered_load();
        for (int k = 0; k < gc_n; k++) if (gc_remembered[k] && !gc[k].buf) gc_import(k);
    }
    static struct { VkDescriptorSet set; int dk[GMEM_DIRECT_MAX]; } cache[GC_SET_CACHE];
    static int ncache, next;
    static VkSpan tab_span;  // (the table for this submission and generation, shared by its sets)
    // (windows: also when the heap was imported again since - guest_direct / gfast_prepare re-import as it grows
    // mid-submission, and a set still on the old import read zeros past its end for the rest of the submission)
    static VkBuffer gc_set_heap;
    if (gc_set_seq != seq || gc_set_gen != gc_gen || (!gc_lazy && gc_set_heap != gmem_buf)) { ncache = 0; next = 0; gc_set = VK_NULL_HANDLE; }
    if (!gc_lazy) {
        if (gc_set) return gc_set;
    } else {
        for (int j = 0; j < ncache; j++)
            if (!memcmp(cache[j].dk, dk, sizeof cache[j].dk)) return cache[j].set;
    }
    static VkDescriptorBufferInfo bi[GC_MAX + 2 + GMEM_DIRECT_MAX];
    static VkWriteDescriptorSet w[GC_MAX + 2 + GMEM_DIRECT_MAX];
    VkDescriptorSet set = vk_alloc_set(gmem_chunk_layout());
    uint32_t nw = 0;
    if (gc_lazy) {  // GChunks: uvec4 per chunk = device address lo, hi, words (0: not imported), 0
        if (!ncache) {
            static uint32_t tab[GC_MAX * 4];
            for (int k = 0; k < gc_n; k++) {
                tab[k * 4 + 0] = (uint32_t)gc[k].addr; tab[k * 4 + 1] = (uint32_t)(gc[k].addr >> 32);
                tab[k * 4 + 2] = gc[k].buf ? (uint32_t)(gc[k].size >> 2) : 0; tab[k * 4 + 3] = 0;
            }
            tab_span = vk_transient_copy(tab, sizeof tab, 256);
        }
        bi[0] = (VkDescriptorBufferInfo){tab_span.buf, tab_span.off, sizeof(uint32_t) * GC_MAX * 4};
        bi[1] = (VkDescriptorBufferInfo){gc_miss_buf, 0, sizeof(uint32_t) * 2 * GC_MAX};
        w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_CHUNK_BINDING,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[0]};
        w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_MISS_BINDING,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]};
        for (int j = 0; j < GMEM_DIRECT_MAX; j++) {  // (GDir<j>: the chunk's own import, whole; unused: the zero buffer)
            int k = dk[j];
            bi[2 + j] = k >= 0 && k < gc_n && gc[k].buf ? (VkDescriptorBufferInfo){gc[k].buf, 0, gc_direct_bytes(k)}
                                                       : (VkDescriptorBufferInfo){gc_dummy, 0, 4096};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_DIRECT_BINDING + j,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2 + j]};
        }
        int slot = ncache < GC_SET_CACHE ? ncache++ : (next++ % GC_SET_CACHE);
        cache[slot].set = set;
        memcpy(cache[slot].dk, dk, sizeof cache[slot].dk);
    } else {  // windows of the one import; one past it is the dummy (reads 0, as the zero buffer before the import)
        VkDescriptorBufferInfo all = gmem_info();
        for (int k = 0; k < gc_n; k++) {
            uint64_t off = (uint64_t)k << gc_shift;
            if (all.buffer == gmem_buf && gmem_buf && off < gmem_size)
                bi[k] = (VkDescriptorBufferInfo){gmem_buf, off, gmem_size - off < (1ull << gc_shift) ? gmem_size - off : 1ull << gc_shift};
            else bi[k] = (VkDescriptorBufferInfo){gc_dummy, 0, 4096};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_CHUNK_BINDING + k,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[k]};
        }
    }
    rec_UpdateDescriptorSets(nw, w);
    gc_set = set; gc_set_seq = seq; gc_set_gen = gc_gen; gc_set_heap = gmem_buf;
    return set;
}

// Lazy mode, a draw: the imported chunks under its vertex / fragment storage buffers, in slot order (shader.h
// GMEM_DIRECT_MAX): gd[] for the shaders' GDirect push constants (the range each GDir<k> covers), dk[] the chunks for
// the set's GDir<k> bindings. A range over two chunks gives both. Accesses there are storage buffer loads, not the table.
// LARECOMP_VK_GMEM_DIRECT=0: none (every access through the table, as before; no shader change).
static void gmem_direct_pick(uint32_t stages, uint32_t gd[GMEM_DIRECT_MAX * 4], int dk[GMEM_DIRECT_MAX]) {
    static int on = -1;
    if (on < 0) {
        on = !getenv("LARECOMP_VK_GMEM_DIRECT") || atoi(getenv("LARECOMP_VK_GMEM_DIRECT")) != 0;
        if (!on) LOG("[vk] lazy chunks: storage buffer chunks through the table too (LARECOMP_VK_GMEM_DIRECT=0)\n");
    }
    memset(gd, 0, sizeof(uint32_t) * GMEM_DIRECT_MAX * 4);
    for (int j = 0; j < GMEM_DIRECT_MAX; j++) dk[j] = -1;
    int n = 0;
    for (int stage = 0; on && stage < 2; stage++) {
        if (!(stages & (1u << stage))) continue;
        for (int i = 0; i < 16 && n < GMEM_DIRECT_MAX; i++) {
            uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: a snapshotted range's copy)
            if (a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) continue;
            uint64_t off = a - HEAP_BASE;
            int k0 = (int)(off >> gc_shift), k1 = (int)((off + (sz ? sz : 1) - 1) >> gc_shift);
            for (int k = k0; k <= k1 && k < gc_n && n < GMEM_DIRECT_MAX; k++) {
                if (!gc[k].buf) continue;
                int j = 0;
                while (j < n && dk[j] != k) j++;
                if (j < n) continue;
                dk[n] = k;
                gd[n * 4 + 0] = (uint32_t)(((uint64_t)k << gc_shift) >> 2);
                gd[n * 4 + 1] = (uint32_t)(gc_direct_bytes(k) >> 2);
                gd[n * 4 + 2] = (uint32_t)gc[k].addr;
                gd[n * 4 + 3] = (uint32_t)(gc[k].addr >> 32);
                n++;
            }
        }
    }
}

// Binds the chunk set for a draw / dispatch whose shaders (stages: a mask of 1 << stage) use global memory: their storage
// buffers' chunks first.
static struct { VkDescriptorSet set; uint32_t index; bool direct; uint32_t gd[GMEM_DIRECT_MAX * 4]; } gm_last;  // (gmem_chunk_bind's last)
static void gmem_chunk_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set_index, uint32_t stages) {
    static int log_sb = -1;  // LARECOMP_LOG_GMEM_SBUF=1: each distinct storage buffer bound to a gmem shader, once
    if (log_sb < 0) log_sb = getenv("LARECOMP_LOG_GMEM_SBUF") != NULL;
    for (int stage = 0; stage < 6; stage++) {
        if (!(stages & (1u << stage))) continue;
        for (int i = 0; i < 16; i++) {
            uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: a snapshotted range's copy - its chunk)
            if (a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) continue;
            if (log_sb) {
                static uint64_t seen[64]; static int nseen;
                uint64_t key = a ^ (sz << 40) ^ ((uint64_t)(stage * 16 + i) << 56);
                int j = 0; while (j < nseen && seen[j] != key) j++;
                if (j == nseen && nseen < 64) { seen[nseen++] = key; LOG("[vk] gmem sbuf stage %d slot %d: %llx + %llx (chunk %d)\n", stage, i, (unsigned long long)a, (unsigned long long)sz, (int)((a - HEAP_BASE) >> gc_shift)); }
            }
            gc_touch(a - HEAP_BASE, sz);
        }
    }
    uint32_t gd[GMEM_DIRECT_MAX * 4];
    int dk[GMEM_DIRECT_MAX] = {-1, -1, -1, -1};
    bool direct = gc_lazy && bp == VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (direct) gmem_direct_pick(stages, gd, dk);
    VkDescriptorSet set = gmem_chunk_set(dk);
    rec_CmdBindDescriptorSets(cb, bp, layout, set_index, 1, &set, 0, NULL);
    if (direct) rec_CmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof gd, gd);
    gm_last.set = set, gm_last.index = set_index, gm_last.direct = direct;  // (planar reflections replay the draw)
    if (direct) memcpy(gm_last.gd, gd, sizeof gd);
}

// Once a frame (the present's submission): a chunk shaders missed is imported for the next frame; the lowest address
// that missed is logged (a pointer the game keeps in a uniform buffer, which no bind told us about).
static void gc_frame(void) {
    if (!gc_shift || !gc_miss || !gc_lazy) return;
    for (int k = 0; k < gc_n; k++) {
        uint32_t m = gc_miss[k], w = gc_miss[GC_MAX + k];
        if (!m) continue;
        gc_miss[k] = 0;
        gc_miss[GC_MAX + k] = 0xFFFFFFFFu;
        stat_gc_misses += m;
        static int nlog;
        if (nlog++ < 40) LOG("[vk] guest heap chunk %d (+%llu MB): %u shader accesses before its import, lowest %llx: imported for the next frame\n", k,
                             (unsigned long long)((uint64_t)k << gc_shift) >> 20, m, (unsigned long long)HEAP_BASE + ((uint64_t)w << 2));
        gc_touch((uint64_t)k << gc_shift, 1);
        gc_remember(k);
    }
}

// In lazy mode the heap-side offsets of a copy are in chunks: one vkCmdCopyBuffer per chunk piece. other = the GPU side.
static void gmem_copy(VkCommandBuffer cb, VkBuffer other, const VkBufferCopy *cp, int n, bool to_heap) {
    if (!gc_lazy) {
        if (to_heap) rec_CmdCopyBuffer(cb, other, gmem_buf, (uint32_t)n, cp);
        else rec_CmdCopyBuffer(cb, gmem_buf, other, (uint32_t)n, cp);
        return;
    }
    for (int i = 0; i < n; i++) {
        uint64_t h = to_heap ? cp[i].dstOffset : cp[i].srcOffset, o = to_heap ? cp[i].srcOffset : cp[i].dstOffset, left = cp[i].size;
        while (left) {
            int k = (int)(h >> gc_shift);
            uint64_t in = h - ((uint64_t)k << gc_shift), piece = (1ull << gc_shift) - in < left ? (1ull << gc_shift) - in : left;
            if (k < gc_n && (gc[k].buf || gc_import(k)) && in + piece <= gc[k].size) {
                VkBufferCopy c = to_heap ? (VkBufferCopy){o, in, piece} : (VkBufferCopy){in, o, piece};
                if (to_heap) rec_CmdCopyBuffer(cb, other, gc[k].buf, 1, &c);
                else rec_CmdCopyBuffer(cb, gc[k].buf, other, 1, &c);
            }
            h += piece; o += piece; left -= piece;
        }
    }
}

// The heap is there for the GPU over this range (one import, or lazy chunks: imported on demand).
static bool gmem_covers(uint64_t off, uint64_t size) {
    if (gc_lazy) {
        if (off + size > gmem_heap_size()) return false;
        gc_touch(off, size);
        for (int k = (int)(off >> gc_shift); k <= (int)((off + size - 1) >> gc_shift); k++) if (!gc[k].buf) return false;
        return true;
    }
    return gmem_buf && off + size <= gmem_size;
}


// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it.
// Accesses outside the table use the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes
// to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf
static int gfast_n;
// The copy back after a storing dispatch: only the bound buffers' own bytes, gfast_buf -> heap. The merged ranges
// above also span alignment padding and the gaps between buffers - other data, which the CPU (a frame ahead) or
// earlier GPU work may rewrite while the dispatch runs: copied back, the stale bytes clobbered it (Pokémon Z-A: an
// indirect draw's instance count became an old float, 2 billion instances, device lost).
static VkBufferCopy gfast_back[16];
static int gfast_back_n;
// Even the exact bytes clobbered the CPU's writes: the game fills an indirect draw's index count / first index on the
// CPU while the culling dispatch writes its instance count, both in one buffer. A frame ahead, the CPU wrote a new
// mesh's counts there while the GPU worked on its copy; the copy back restored the old mesh's (Pokémon Z-A: ~12% of
// the culled draws used another mesh's index range - sheets and beams across the sky, the player sunk in a grey slab).
// So a twin of the copy, untouched by the dispatch, goes along, and a merge shader writes back only the words that
// differ from it. LARECOMP_VK_GFAST_MERGE=0: the plain copy back.
static VkBuffer gorig_buf;
static VmaAllocation gorig_mem;
static VkPipeline gmerge_pipe;
static VkPipelineLayout gmerge_layout;
static VkDescriptorSetLayout gmerge_set_layout;
static int gmerge_on = -1;
static bool gfast_stores;  // (set before gfast_prepare: the dispatch stores to global memory)

static bool gmerge_init(void) {
    if (gmerge_on < 0) gmerge_on = !ENV("LARECOMP_VK_GFAST_MERGE") || atoi(ENV("LARECOMP_VK_GFAST_MERGE")) != 0;
    if (!gmerge_on || gmerge_pipe) return gmerge_on && gmerge_pipe;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &gorig_buf, &gorig_mem, NULL) != VK_SUCCESS) { gmerge_on = 0; return false; }
    VkDescriptorSetLayoutBinding b[3];
    for (int i = 0; i < 3; i++)
        b[i] = (VkDescriptorSetLayoutBinding){.binding = (uint32_t)i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                              .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &gmerge_set_layout));
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &gmerge_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &pi, NULL, &gmerge_layout));
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = gmerge_layout,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                .module = vk_builtin_shader("gfast_merge.comp"), .pName = "main"}};
    VK_CHECK(vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, NULL, &gmerge_pipe));
    return true;
}

static VkDescriptorBufferInfo mr_info(void);
static VkDescriptorBufferInfo gfast_info(void) {
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

// ---- transform feedback mirror. Pokémon Z-A skins its characters with transform feedback - ~140 sessions a frame,
// their buffers in one ~6 MB arena - and its draws then read the results as vertex streams. Written into the guest
// heap's import (host memory), every vertex was a scattered write across PCIe: 3 ms of GPU time a frame (7 with
// mods/MaxLOD). Instead the sessions write a device-local mirror of the arena (XFB_BUFFER_INDEX), the vertex streams
// inside parts written that way read it (guest_direct), and at each session's end the parts written are copied back
// to the heap (one small DMA transfer), for anything else that reads them there. Ranges outside the mirror's 128 MB
// window go to the heap as before; the window follows the sessions when they move (xm_prepare). LARECOMP_VK_XFB_MIRROR=0:
// off, =1: on. Off by default on AMD GPUs (#22: an RX 9070 XT lost the device on an invalid GPU read in exactly these
// skinning draws, with robust access on and submissions made one at a time) - their transform feedback goes to the
// heap's import as before the mirror.
#define XM_SIZE (128ull << 20)  // (64 MB: after going to another area, the sessions spanned 77 MB)
#define XM_CHUNK 256ull
static VkBuffer xm_buf;
static VmaAllocation xm_mem;
static uint64_t xm_lo;  // guest address of the mirror's first byte (0: not placed yet)
// how many times the window moved (xm_prepare): offsets into the mirror from before a move name other memory - the
// per-object motion vectors' copy of last frame's arena (objmv_*) is only used when no move came after it
static uint32_t xm_moves;
// the frame each chunk was last written by transform feedback (+1; 0: never): only this frame's are read from the
// mirror - the game reuses the arena's memory (other data written by the CPU when areas / outfits change: read from
// the mirror, a stale skinning drew the player black)
static uint32_t xm_written[XM_SIZE / XM_CHUNK];
static VkBufferCopy xm_back[256];  // this submission's written ranges (mirror -> heap)
static int xm_back_n;
static bool xm_draw;  // this draw's transform feedback goes to the mirror
static bool xm_open;  // between two sessions that may share a pass: the earlier ones' output isn't in the heap yet
static int xm_before;  // how many of xm_back are theirs
static bool xm_wild;   // one of them stored to memory by address: where can't be told, so nothing shares its pass
static struct { uint64_t lo, hi; } xm_read[1024];  // the vertex buffers they read (perhaps from the mirror)
static int xm_nread;

static bool xm_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = ENV("LARECOMP_VK_XFB_MIRROR");
        int cs = g_settings.gpu_compat[GPU_XFB_MIRROR];  // (F1 > Compatibility)
        on = e ? atoi(e) != 0 : cs != GPU_AUTO ? cs == GPU_ON : g_vk.props.vendorID != 0x1002;
        if (!on && !e) LOG("[vk] transform feedback mirror off (%s; LARECOMP_VK_XFB_MIRROR=1: on)\n",
                           cs == GPU_OFF ? "F1 > Compatibility" : "this AMD GPU, F1 > Compatibility to turn it on");
        gpu_compat_note(GPU_XFB_MIRROR, on && g_vk.host_import);
    }
    return on && g_vk.host_import;
}

static bool xm_inside(uint64_t a, uint64_t n) { return xm_lo && a >= xm_lo && a + n <= xm_lo + XM_SIZE; }

static bool xm_all_written(uint64_t a, uint64_t n) {
    if (!n || !xm_inside(a, n)) return false;
    uint32_t now = (uint32_t)vk_frame_counter() + 1;
    for (uint64_t c = (a - xm_lo) / XM_CHUNK; c <= (a + n - 1 - xm_lo) / XM_CHUNK; c++)
        if (xm_written[c] != now) return false;
    return true;
}

// before a transform feedback draw: can its buffers all go to the mirror? (then they're marked written, and queued
// for the copy back)
static bool xm_prepare(void) {
    if (!xm_on() || !gmem_buf) return false;
    if (!xm_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = XM_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &xm_buf, &xm_mem, NULL) != VK_SUCCESS) { xm_buf = VK_NULL_HANDLE; return false; }
    }
    // The sessions don't stay where the window was placed: in some runs a few were below it from the first scene on (4-11
    // of ~110 a frame), and after going to another area they spanned 76-77 MB, ~40 a frame outside 64 MB from then on,
    // also back in the first scene (where the GPU went from 7.2 to 10.5-10.9 ms a frame: the mirror's gain lost). Each frame's sessions' span is kept; when some fell outside
    // last frame and the span fits, the window is placed around it again, at the next frame's first session (nothing
    // is read from the mirror then: only this frame's chunks are, and they're cleared). Not while copies back to the heap
    // are queued: their offsets are the old window's. LARECOMP_XM_FOLLOW=0: the window stays where it was first placed.
    static int follow = -1;
    if (follow < 0) follow = ENV("LARECOMP_XM_FOLLOW") ? atoi(ENV("LARECOMP_XM_FOLLOW")) != 0 : 1;
    static uint64_t sp_f = ~0ull, sp_lo, sp_hi;
    static uint32_t sp_out, sp_n;
    uint64_t fc = vk_frame_counter();
    if (fc != sp_f) {
        // (log: the first 3 frames with sessions outside, each move, and every 10 s how many frames had some)
        static uint32_t out_frames, out_sessions, nlog;
        static uint64_t last_sum;
        uint64_t now = SDL_GetTicksNS();
        if (out_frames && now - last_sum > 10000000000ull) {
            LOG("[vk] transform feedback mirror: %u frames in the last %.0f s with sessions outside it (%u sessions)\n", out_frames,
                (now - last_sum) / 1e9, out_sessions);
            out_frames = out_sessions = 0, last_sum = now;
        } else if (!out_frames) last_sum = now;
        if (sp_f != ~0ull && sp_out && xm_lo) {
            bool fits = sp_hi > sp_lo && sp_hi - sp_lo <= XM_SIZE - (4ull << 20);
            bool move = follow && fits && !xm_back_n;
            out_frames++, out_sessions += sp_out;
            if (nlog < 3 || move) {
                nlog++;
                LOG("[vk] frame %llu: %u of %u transform feedback sessions outside the mirror (%llx-%llx; sessions at %llx-%llx)%s\n",
                    (unsigned long long)sp_f, sp_out, sp_n, (unsigned long long)xm_lo, (unsigned long long)(xm_lo + XM_SIZE),
                    (unsigned long long)sp_lo, (unsigned long long)sp_hi,
                    move ? ": moved" : !follow ? "" : !fits ? ": too far apart to move" : ": copies queued, next frame");
            }
            if (move) {  // centred on the span, on a 1 MB boundary
                uint64_t lo = ((sp_lo + sp_hi) / 2 - XM_SIZE / 2) & ~0xFFFFFull;
                if (lo > sp_lo) lo = sp_lo & ~0xFFFFFull;
                if (lo < gwin_base) lo = gwin_base;
                if (sp_hi <= lo + XM_SIZE) {
                    xm_lo = lo;
                    memset(xm_written, 0, sizeof xm_written);
                    xm_moves++;
                    LOG("[vk] transform feedback mirror moved to %llx (+%llu MB)\n", (unsigned long long)xm_lo, (unsigned long long)(XM_SIZE >> 20));
                }
            }
        }
        sp_f = fc, sp_lo = ~0ull, sp_hi = 0, sp_out = sp_n = 0;
    }
    sp_n++;
    for (int b = 0; b < 4; b++) {
        if (!xfb_addr[b] || !xfb_size[b]) continue;
        if (xfb_addr[b] < sp_lo) sp_lo = xfb_addr[b];
        if (xfb_addr[b] + xfb_size[b] > sp_hi) sp_hi = xfb_addr[b] + xfb_size[b];
    }
    for (int b = 0; b < 4; b++)
        if (xfb_addr[b] && xfb_size[b] && xm_lo && !xm_inside(xfb_addr[b], xfb_size[b])) { sp_out++; break; }
    for (int b = 0; b < 4; b++) {
        if (!xfb_addr[b] || !xfb_size[b]) continue;
        if (!xm_lo) {  // placed around the first session's buffers (the arena is a few MB)
            uint64_t lo = (xfb_addr[b] & ~0xFFFFFull) - (16ull << 20);
            xm_lo = lo < gwin_base ? gwin_base : lo;
            LOG("[vk] transform feedback mirror at %llx (+%llu MB)\n", (unsigned long long)xm_lo, (unsigned long long)(XM_SIZE >> 20));
        }
        if ((xfb_addr[b] & 3) || !xm_inside(xfb_addr[b], xfb_size[b])) return false;
        if (!GM_IN(xfb_addr[b], xfb_size[b])) {  // (also with the whole heap imported: the mirror may reach past its end)
            static int nl;
            if (nl++ < 8) LOG("[gmem] transform feedback buffer %llx is outside the import window\n", (unsigned long long)xfb_addr[b]);
            return false;
        }
    }
    for (int b = 0; b < 4; b++) {
        if (!xfb_addr[b] || !xfb_size[b]) continue;
        uint64_t o = xfb_addr[b] - xm_lo;
        uint32_t now = (uint32_t)vk_frame_counter() + 1;
        for (uint64_t c = o / XM_CHUNK; c <= (o + xfb_size[b] - 1) / XM_CHUNK; c++) xm_written[c] = now;
        int i = 0;
        while (i < xm_back_n && !(xm_back[i].srcOffset == o && xm_back[i].size == xfb_size[b])) i++;
        if (i == xm_back_n) {
            if (xm_back_n == (int)(sizeof xm_back / sizeof *xm_back)) {  // (full: one range over them all)
                uint64_t lo = xm_back[0].srcOffset, hi = lo + xm_back[0].size;
                for (int k = 1; k < xm_back_n; k++) {
                    if (xm_back[k].srcOffset < lo) lo = xm_back[k].srcOffset;
                    if (xm_back[k].srcOffset + xm_back[k].size > hi) hi = xm_back[k].srcOffset + xm_back[k].size;
                }
                xm_back[0] = (VkBufferCopy){lo, xm_lo - gwin_base - gmem_lo + lo, hi - lo};
                xm_back_n = 1;
            }
            xm_back[xm_back_n++] = (VkBufferCopy){o, xm_lo - gwin_base - gmem_lo + o, xfb_size[b]};
        }
    }
    return true;
}

// a vertex stream inside the mirror's transform feedback output: read there
static bool xm_lookup(uint64_t a, uint64_t n, VkBuffer *buf, VkDeviceSize *off) {
    if (!xm_buf || !xm_all_written(a, n)) return false;
    *buf = xm_buf;
    *off = a - xm_lo;
    return true;
}

// the submission's end (outside any pass): what transform feedback wrote, to the heap
static void xm_copy_first(VkCommandBuffer cb, int n) {
    if (n && xm_buf && gmem_buf) {
        vk_full_barrier(cb);
        rec_CmdCopyBuffer(cb, xm_buf, gmem_buf, (uint32_t)n, xm_back);
        vk_full_barrier(cb);
        stat_xfb_copies++;
    }
    memmove(xm_back, xm_back + n, (size_t)(xm_back_n - n) * sizeof xm_back[0]);
    xm_back_n -= n;
    xm_nread = 0, xm_open = false, xm_before = 0, xm_wild = false;
}
static void xm_copy_back(VkCommandBuffer cb) { xm_copy_first(cb, xm_back_n); }

// Sessions that follow each other share a pass. Each used to end the pass and copy its output to the heap between two
// full barriers, ~36 times a frame in Pokémon Z-A's streets, where nothing comes between two characters' sessions but
// state. So the pass stays open from one to the next (xm_open), and one copy between one pair of barriers follows before
// the first command that is something else (xm_keeps). In a shared pass nothing orders one session against another:
// a session goes on in it only when
// - it writes nothing an earlier one of the pass wrote, or read from the mirror (xm_clash; what they read from the heap
//   is only written after the pass);
// - it reads nothing an earlier one wrote, as far as its bindings say what it reads (xm_reads).
// LARECOMP_XFB_BATCH=0: a pass and a copy each, as before.
static bool xm_batch_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = ENV("LARECOMP_XFB_BATCH"); on = !(e && !atoi(e)); }
    return on;
}
static bool xm_keeps(const CmdRec *r) {
    switch (r->op) {
    case CMD_DRAW_ARRAYS: case CMD_DRAW_ELEMENTS: return xfb_on;
    case CMD_BARRIER: return !r->x[0];  // (a list's first record: cmdbuf.c)
    case CMD_END: case CMD_JUMP: case CMD_CALL: case CMD_BEGIN_XFB: case CMD_END_XFB: case CMD_BIND_XFB_BUFFER:
    case CMD_BIND_XFB_BUFFERS: case CMD_SET_RASTERIZER_DISCARD: case CMD_BIND_PROGRAM: case CMD_BIND_BLEND:
    case CMD_BIND_CHANNEL_MASK: case CMD_BIND_COLOR: case CMD_BIND_DEPTH_STENCIL: case CMD_BIND_MULTISAMPLE:
    case CMD_BIND_POLYGON: case CMD_BIND_VERTEX_ATTRIB: case CMD_BIND_VERTEX_STREAM: case CMD_BIND_VERTEX_BUFFERS:
    case CMD_BIND_UNIFORM_BUFFERS: case CMD_BIND_STORAGE_BUFFERS: case CMD_BIND_TEXTURES: case CMD_BIND_IMAGES:
    case CMD_SET_TEXTURE_POOL: case CMD_SET_SAMPLER_POOL: case CMD_SET_VIEWPORTS: case CMD_SET_SCISSORS:
    case CMD_SET_DEPTH_RANGES: case CMD_SET_BLEND_COLOR: case CMD_SET_STENCIL: case CMD_SET_PRIMITIVE_RESTART:
    case CMD_SET_ALPHA_REF: case CMD_SET_DEPTH_BOUNDS: case CMD_SET_POLYGON_OFFSET: case CMD_SET_LINE_WIDTH:
    case CMD_SET_POINT_SIZE: case CMD_SET_SAMPLE_MASK: case CMD_SET_DEPTH_CLAMP: return true;
    default: return false;
    }
}
static bool xm_wrote(uint64_t a, uint64_t n) {  // an earlier session of the pass, any of it
    if (!a || !n || a + n <= xm_lo) return false;
    for (int i = 0; i < xm_before; i++) {
        uint64_t o = xm_lo + xm_back[i].srcOffset;
        if (a < o + xm_back[i].size && o < a + n) return true;
    }
    return false;
}
static bool xm_clash(void) {
    if (xm_wild || xm_back_n > (int)(sizeof xm_back / sizeof *xm_back) - 8 || xm_nread > (int)(sizeof xm_read / sizeof *xm_read) - 16) return true;
    for (int b = 0; b < 4; b++) {
        if (xm_wrote(xfb_addr[b], xfb_size[b])) return true;
        for (int i = 0; i < xm_nread && xfb_size[b]; i++)
            if (xfb_addr[b] < xm_read[i].hi && xm_read[i].lo < xfb_addr[b] + xfb_size[b]) return true;
    }
    return false;
}
static void xm_end_shared(int n) { vk_end_pass(); xm_copy_first(vk_cmd(), n); }
// Before a session's draw: whether it reads what an earlier one of the pass wrote. A shader that reads memory through
// anything but its uniform, storage, vertex and index buffers (or a texture, or that has a fragment stage at work too) isn't
// followed: it doesn't share a pass.
static bool xm_reads(const ShaderInfo *vi, uint64_t index, uint64_t index_n) {
    bool hit = !raster_discard || vi->ntex || vi->gmem_unknown || xm_wrote(index, index_n);
    for (int i = 0; i < 15 && !hit; i++)  // (c3 and up)
        if (vi->cbuf_mask >> (i + 3) & 1) hit = xm_wrote(st.ubuf[0][i].addr, st.ubuf[0][i].size);
    for (int i = 0; i < 16 && !hit; i++)
        if (vi->ssbo_read >> i & 1) hit = xm_wrote(st.sbuf[0][i].addr, st.sbuf[0][i].size);
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.vbuf[i].addr, n = st.vbuf[i].size;
        if (!a || !n) continue;
        hit |= xm_wrote(a, n);
        if (xm_nread < (int)(sizeof xm_read / sizeof *xm_read)) xm_read[xm_nread].lo = a, xm_read[xm_nread++].hi = a + n;
    }
    return hit;
}
static void xm_follow(const ShaderInfo *vi, uint64_t index, uint64_t index_n) {
    if (!xm_batch_on()) return;
    if (xm_reads(vi, index, index_n) && xm_before) {
        xm_end_shared(xm_before);
        xm_reads(vi, 0, 0);  // (the vertex buffers of the first draw in the new pass)
    }
    if (!raster_discard || vi->gmem_unknown) xm_wild = true;
}

// The storage slots whose address the dispatch's shader reads (si->ssbo_read; dispatch_compute): only those are
// copied in and back. Every bound slot was before, other dispatches' bindings too: in Lumiose three crowd dispatches
// (which read no slot address at all) each copied ~6 MB both ways (~0.9 ms of GPU each, 2.5 ms a frame). Addresses
// outside the copied ranges read and write the heap, as they always could. LARECOMP_GFAST_ALL=1: every bound slot.
static uint32_t gfast_mask = 0xFFFF;
static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    // (on an integrated GPU the heap import is not across PCIe: the copy and the table search only cost, 234 -> 97 ms on a Steam Deck)
    if (on < 0) { const char *e = ENV("LARECOMP_VK_GMEM_FAST"); on = e ? atoi(e) != 0 : g_vk.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    if (!gc_lazy) gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || (!gmem_buf && !gc_lazy) || gmem_lo) return;  // (gmem_lo: a windowed import - its offsets are not the heap's)
    struct { uint64_t lo, hi; } r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {  // window offsets of the bound storage buffers, 256-aligned
        if (!((gfast_mask >> i) & 1)) continue;
        uint64_t a = sbufs(5)[i].addr, sz = sbufs(5)[i].size;  // (overlap: a snapshotted range's copy is what gets copied)
        if (!a || !sz || a < gwin_base || !gmem_covers(a - gwin_base, sz)) continue;
        uint64_t lo = (a - gwin_base) & ~255ull, hi = (a - gwin_base + sz + 255) & ~255ull, top = gc_lazy ? gmem_heap_size() : gmem_size;
        if (hi > top) hi = top;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    if (ENV("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(ENV("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + gwin_base), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    gmem_copy(cb, gfast_buf, cp, m, false);
    vk_full_barrier(cb);
    if (gfast_stores && gmerge_init()) {  // (the twin: see gfast_back)
        VkBufferCopy tw[16];
        for (int i = 0; i < m; i++) tw[i] = (VkBufferCopy){cp[i].dstOffset, cp[i].dstOffset, cp[i].size};
        rec_CmdCopyBuffer(cb, gfast_buf, gorig_buf, (uint32_t)m, tw);
        vk_full_barrier(cb);
    }
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
    gfast_back_n = 0;
    for (int i = 0; i < 16; i++) {  // each bound buffer's exact bytes, from wherever its merged range sits
        if (!((gfast_mask >> i) & 1)) continue;
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < gwin_base || a - gwin_base + sz > gmem_size) continue;
        uint64_t h = a - gwin_base;
        for (int j = 0; j < m; j++)
            if (h >= cp[j].srcOffset && h + sz <= cp[j].srcOffset + cp[j].size) {
                gfast_back[gfast_back_n++] = (VkBufferCopy){cp[j].dstOffset + (h - cp[j].srcOffset), h, sz};
                break;
            }
    }
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
    if (!gfast_n) return;
    if (gfast_back_n) atomic_store(&store_seq, submit_seq + 1);  // (the pending submission: renderer_wait_seq)
    for (int i = 0; i < gfast_back_n; i++)
        gw_note("compute copy back", gwin_base + gfast_back[i].dstOffset, gfast_back[i].size, st.program ? st.program->stages[5].code_addr : 0);
    vk_full_barrier(cb);
    bool merged = false;
    if (!gc_lazy && gfast_back_n && gmerge_init()) {  // (chunks: the plain copy, gmem_copy)
        merged = true;
        for (int i = 0; i < gfast_back_n; i++)
            if ((gfast_back[i].srcOffset | gfast_back[i].dstOffset | gfast_back[i].size) & 3 || gfast_back[i].dstOffset / 4 > 0xFFFFFFFFull)
                merged = false;  // (not word-aligned: the plain copy)
    }
    if (merged) {
        VkDescriptorSet set = vk_alloc_set(gmerge_set_layout);
        VkDescriptorBufferInfo bi[3] = {gmem_info(), {gfast_buf, 0, GFAST_SIZE}, {gorig_buf, 0, GFAST_SIZE}};
        VkWriteDescriptorSet w[3];  // (one descriptor a write: record.c)
        for (uint32_t k = 0; k < 3; k++)
            w[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = k,
                                          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[k]};
        rec_UpdateDescriptorSets(3, w);
        rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, gmerge_pipe);
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, gmerge_layout, 0, 1, &set, 0, NULL);
        for (int i = 0; i < gfast_back_n; i++) {
            static int cpu_wins = -1;  // (gfast_merge.comp: a word both rewrote keeps the CPU's; LARECOMP_VK_GFAST_CPU_WINS=0: the dispatch's)
            if (cpu_wins < 0) cpu_wins = !ENV("LARECOMP_VK_GFAST_CPU_WINS") || atoi(ENV("LARECOMP_VK_GFAST_CPU_WINS")) != 0;
            uint32_t pc[4] = {(uint32_t)(gfast_back[i].srcOffset / 4), (uint32_t)(gfast_back[i].dstOffset / 4), (uint32_t)(gfast_back[i].size / 4),
                              (uint32_t)cpu_wins};
            rec_CmdPushConstants(cb, gmerge_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
            rec_CmdDispatch(cb, (pc[2] + 255) / 256, 1, 1);
        }
    } else if (gfast_back_n) {
        // (overlapping bound buffers copy the same bytes twice - identical data, harmless)
        gmem_copy(cb, gfast_buf, gfast_back, gfast_back_n, true);
    }
    vk_full_barrier(cb);
    gfast_n = 0;
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch, gpu_until; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint32_t *vc_page_gpu;  // per heap page: the frame the GPU last wrote it (+1; 0: never)
// per heap page: which of its 64-byte lines the GPU wrote while its mark lasts (vc_page_gpu). The game packs the
// characters' transform feedback output and storage next to other meshes: after walking away from an area and back,
// the meshes drawn there shared pages with it, and whole bindings were read across PCIe for a few written lines
// (Lumiose: up to ~10 GB per 2 s, 7.6% of their pages GPU-written; ~54 fps where a fresh load ran 60). A binding
// is read in place only when its own bytes meet written lines. LARECOMP_VC_PAGES=1: any written page, as before.
static uint64_t *vc_page_lines;
// A page the GPU hasn't written for this many frames is cached again (copied whole first): the game reuses its
// memory, and pages a compute dispatch or transform feedback wrote once stayed read in place for the rest of the
// session - the vertices read across PCIe grew to ~10 GB per 2 s after half an hour (GPU time +25%, 60 fps lost)
#define VC_GPU_HOLD 120u
static bool vc_gpu_expired;  // (an entry turned cacheable again: vc_flush orders its copy after the GPU's writes)
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq + VK_DEAD_MARGIN;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(gwin_base, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gpu);
    vc_page_lines = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_lines);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    gmir_dirty(0);
    return true;
}

// Pages outside the window: Pokémon Z-A's textures sit in the alias region (0x74..., its SDK's address regions), not in
// the physical memory window - every check of theirs was "unknown" and sampled 4096 scattered bytes (~5500 a second
// at 50 fps, 12 % of the render thread). The OS tracks writes over the whole guest space, so those pages get
// generations too: a sparse table over [GUEST_LO, GUEST_HI), 2 MB pieces made on first use. (No GPU-written flag:
// shader stores reach the window only, the gmem import.)
#define PG_PIECE 512  // pages a piece
static uint32_t *pg_dir[(GUEST_HI - GUEST_LO) / (PG_PIECE * VC_PAGE)];
static uint32_t *pg_gen(uint64_t page_addr) {
    uint64_t p = (page_addr - GUEST_LO) / VC_PAGE;
    uint32_t **d = &pg_dir[p / PG_PIECE];
    if (!*d) *d = calloc(PG_PIECE, sizeof **d);
    return &(*d)[p % PG_PIECE];
}

static int pages_changed_outside(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (addr < GUEST_LO || addr + size > GUEST_HI) return -1;
    uint64_t lo = addr & ~(VC_PAGE - 1), hi = (addr + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(lo, hi - lo, pages, 4096, &pg);
    if (n < 0 || pg != VC_PAGE) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t a = lo; a < hi; a += VC_PAGE) *pg_gen(a) = g;
    else for (int k = 0; k < n; k++) *pg_gen(pages[k]) = g;
    *now = g;
    for (uint64_t a = lo; a < hi; a += VC_PAGE)
        if (*pg_gen(a) > since) return 1;
    return 0;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, < 0: unknown - -1 no tracking, -2 pages the GPU writes (gpu_unknown: the upload
// checks; the storage write watch asks about the CPU alone). *now: the generation to pass next time.
static int pages_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now, bool gpu_unknown) {
    if (!size || !pt_init()) return -1;
    if (addr < gwin_base || addr - gwin_base + size > gwin_max) {
        static int outside = -1;  // LARECOMP_VK_PAGES_OUTSIDE=0: unknown there, as before (F1 > Compatibility)
        if (outside < 0) gpu_compat_note(GPU_PAGES_OUTSIDE, outside = gpu_feature_on(GPU_PAGES_OUTSIDE, "LARECOMP_VK_PAGES_OUTSIDE"));
        int r = outside ? pages_changed_outside(addr, size, since, now) : -1;
        static int nlog;  // LARECOMP_LOG_PAGES=1 (debug): the first ranges outside the tracked window
        if (r < 0 && ENV("LARECOMP_LOG_PAGES") && nlog++ < 12)
            LOG("[pages] %llx+%llx outside the window %llx+%llx: untracked\n", (unsigned long long)addr,
                (unsigned long long)size, (unsigned long long)gwin_base, (unsigned long long)gwin_max);
        return r;
    }
    uint64_t lo = (addr - gwin_base) & ~(VC_PAGE - 1), hi = (addr - gwin_base + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(gwin_base + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g, gmir_dirty(p);
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - gwin_base) / VC_PAGE] = g, gmir_dirty((pages[k] - gwin_base) / VC_PAGE);
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (gpu_unknown && vc_page_gpu[p]) return -2;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) { return pages_written(addr, size, since, now, true); }
// The storage write watch (watch_check): CPU writes only; the GPU's own writes to the range (DMA) don't count
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) { return pages_written(addr, size, since, now, false); }

// The 64-byte lines of heap page p that [lo, hi) (offsets) covers
static uint64_t vc_line_mask(uint64_t p, uint64_t lo, uint64_t hi) {
    uint64_t ps = p * VC_PAGE, a = lo > ps ? lo - ps : 0, b = hi < ps + VC_PAGE ? hi - ps : VC_PAGE;
    if (b <= a) return 0;
    unsigned f = (unsigned)(a / 64), l = (unsigned)((b - 1) / 64);
    return (l == 63 ? ~0ull : (1ull << (l + 1)) - 1) & ~((1ull << f) - 1);
}
// Whether the GPU wrote (within its mark) any of the bytes [lo, hi) (offsets)
static bool vc_range_gpu(uint64_t lo, uint64_t hi, uint32_t now) {
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE; p++)
        if (vc_page_gpu[p] && now < vc_page_gpu[p] + VC_GPU_HOLD && (vc_page_lines[p] & vc_line_mask(p, lo, hi))) return true;
    return false;
}
// Heap bytes [lo, hi) (offsets) written by the GPU: not served from the cache while their mark lasts
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    gmir_back_add(lo, hi);  // (the copy in video memory: these go back to guest memory at the submission's end)
    if (!pt_init()) return;
    uint32_t now = (uint32_t)vk_frame_counter() + 1;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < gwin_max / VC_PAGE; p++) {
        if (!vc_page_gpu[p] || now >= vc_page_gpu[p] + VC_GPU_HOLD) vc_page_lines[p] = 0;  // (a lapsed mark starts again)
        vc_page_lines[p] |= vc_line_mask(p, lo, hi);
        vc_page_gpu[p] = now;
    }
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: the copy, where the shader wrote)
        if (a >= gwin_base && sz && a - gwin_base < gwin_max) vc_mark_gpu(a - gwin_base, a - gwin_base + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = ENV("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        // integrated GPU with a userptr heap (only with LARECOMP_WRITE_TRACKING=1: tracking is off there otherwise): the
        // heap already is the GPU's memory, no bus to save - the copies would only cost. LARECOMP_VK_VCACHE=1: on.
        if (vc_on && !e && gmem_userptr && g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            LOG("[vk] vertex cache off: integrated GPU\n");
            vc_on = 0;
        }
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || (!gmem_buf && !gc_lazy) || gmem_lo || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - gwin_base) & ~(VC_PAGE - 1), hi = (addr - gwin_base + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (!gmem_covers(lo, hi - lo)) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    uint32_t now = (uint32_t)vk_frame_counter() + 1;
    if (e->epoch != vc_epoch || (e->gpu && now >= e->gpu_until)) {  // (pages turned GPU-written since, or their marks expired)
        bool was = e->gpu;
        uint32_t last = 0;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) if (vc_page_gpu[p] > last) last = vc_page_gpu[p];
        e->gpu = last && now < last + VC_GPU_HOLD;
        e->gpu_until = last + VC_GPU_HOLD;
        e->epoch = vc_epoch;
        if (was && !e->gpu) { e->gen = 0; vc_gpu_expired = true; }  // (the GPU's writes aren't tracked: copied whole)
    }
    // (e->gpu: some page of the entry is GPU-written; this binding is read in place only if its own bytes are)
    static int coarse = -1;
    if (coarse < 0) coarse = getenv("LARECOMP_VC_PAGES") != NULL;
    if (e->gpu && (coarse || vc_range_gpu(addr - gwin_base, addr - gwin_base + size, now))) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - gwin_base - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(gwin_base + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g, gmir_dirty(p);  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - gwin_base) / VC_PAGE] = g, gmir_dirty((pages[k] - gwin_base) / VC_PAGE);
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    if (vc_gpu_expired) { vk_full_barrier(cb); vc_gpu_expired = false; }  // (after the earlier submissions' writes)
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc) {
            gmem_copy(cb, e->buf, cp, nc, false);
            for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; LARECOMP_VK_COPY_VERTICES=1
// forces copies.

// index: an index buffer. Never read from the transform feedback mirror: transform feedback writes vertex data only, the mirror has no INDEX_BUFFER usage (the validation
// layer: vkCmdBindIndexBuffer on it, 423 times in 15 s), and index data the game wrote into the arena's memory after a session (chunks count as written by 256-byte
// chunk) was read from stale mirror bytes: invisible walls and empty text boxes.
static bool guest_direct(int kind, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {  // kind: 0 vertex, 1 index (bind_note)
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
    if (copy || addr < gwin_base) return false;
    bind_note(kind, addr, size);
    if (gc_lazy) {
        uint64_t o = addr - HEAP_BASE;
        if (!size || o + size > HEAP_MAX) return false;
        int k = (int)(o >> gc_shift);
        if ((int)((o + size - 1) >> gc_shift) != k || !gmem_covers(o, size)) return false;  // (crossing chunks: copied)
        if (vcache_lookup(addr, size, buf, off)) return true;
        *buf = gc[k].buf;
        *off = o - ((uint64_t)k << gc_shift);
        return true;
    }
    if (addr + size > gwin_base + gmem_lo + gmem_size && gwin_want() != gmem_tried) { gmem_tried = gwin_want(); gmem_info(); }
    // (the mirror needs no import) Vertex streams only, as below: a windowed import (gmem_lo: LARECOMP_VK_GMEM_WINDOW,
    // a Steam Deck) reached this first and served index buffers from stale mirror bytes - with the mirror forced on
    // there (LARECOMP_VK_XFB_MIRROR=1, off by default on AMD), characters' triangles stretched into spikes (2026-10-30)
    if (gmem_lo && kind == 0 && xm_lookup(addr, size, buf, off)) { stat_vtx_cached += size; return true; }
    if (!GM_IN(addr, size)) return false;
    if (vcache_lookup(addr, size, buf, off)) { stat_vtx_cached += size; return true; }
    if (kind == 0 && xm_lookup(addr, size, buf, off)) { stat_vtx_cached += size; return true; }
    stat_vtx_host += size;
    *buf = gmem_buf;
    *off = GM_OFF(addr);
    return true;
}

static KvTab cs_kv, cs_content_kv;  // (compute programs by code address / by content: compute_program below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
void vk_exec_reset(void) {
    kv_clear(&prog_kv);
    if (own_progs) memset(own_progs, 0, own_progs_cap * sizeof *own_progs), own_progs_n = 0;
    own_new_n = 0;
    kv_clear(&pipe_kv);
    key_gen++;  // (the key memo: the tables' answers are gone)
    ds_gen++;   // (set reuse: the heap import below is destroyed at once)
    kv_clear(&cs_kv);
    kv_clear(&cs_content_kv);  // (their translations hold the old guest window)
    gcopy_gen++;
    if (gmem_buf) {
#ifdef __linux__
        bool placed = gmem_placed;
        heap_unmap_placed();
#endif
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
#ifdef __linux__
        if (placed && !plat_reset_guest(HEAP_BASE, HEAP_BASE + HEAP_MAX)) FATAL("cannot restore the guest heap mapping\n");
        gmem_dmabuf = false;  // (the next boot decides again)
#endif
    }
    gmem_size = gmem_tried = 0;
    gmem_lo = 0;
    xm_lo = 0, xm_back_n = 0, xm_moves++;  // (the transform feedback mirror: placed again, nothing written yet)
    memset(xm_written, 0, sizeof xm_written);
    for (int k = 0; k < gc_n; k++) {  // (lazy chunks: their pages are replaced too)
        if (gc[k].buf) { vkDestroyBuffer(g_vk.dev, gc[k].buf, NULL); vkFreeMemory(g_vk.dev, gc[k].mem, NULL); }
        memset(&gc[k], 0, sizeof gc[k]);
    }
    gc_imported = 0; gc_scanned = 0; gc_imported_bytes = 0; gc_gen++;  // (gc_remembered stays: the same heap layout next boot)
    gc_remembered_heap = 0;  // (imported again at the next boot's first chunk set)
    if (gc_miss) { memset(gc_miss, 0, sizeof(uint32_t) * GC_MAX); memset(gc_miss + GC_MAX, 0xFF, sizeof(uint32_t) * GC_MAX); }
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, gwin_max / VC_PAGE * sizeof *vc_page_gpu);
    vc_epoch++;
    snap_reset();  // (overlap: the storage copies' ring follows the heap, decided again once it is set up)
    st_defaults();
}

// Shadow (sampler*Shadow) slots need a depth view whose format can be compared (VUID-vkCmdDrawIndexed-None-06479):
// the colour dummy or a colour texture there is replaced by a 1x1 depth dummy at 1.0 (lit, textures.c). Each cause is
// logged once (LARECOMP_SHADOW_SLOT_LOG=1: every change of cause / handle, up to 200 lines), with the texture's
// address, size and format, so a run shows why the slot had nothing usable.
static void shadow_slot_check(int stage, const ShaderTexture *st_, int i, uint64_t h, uint32_t tic, const NvnTexEntry *e,
                              NvnTexture *t, VkImageView *view) {
    VkImageView dummy = vk_dummy_view(st_->type);
    if (*view && *view != dummy && t && vk_tex_depth_compare(t)) return;
    enum { HANDLE0, NO_ENTRY, FINALIZED, UNREGISTERED, MULTISAMPLE, FEEDBACK_ARRAY, VIEW_FAILED, TYPE_MISMATCH,
           DEPTH_NO_COMPARE, COLOUR, NCAUSE };
    static const char *names[NCAUSE] = {"handle 0 (nothing bound)", "handle past the texture pool", "texture finalized",
                                        "pool slot not registered", "multisample texture", "feedback snapshot as array",
                                        "view creation failed", "type mismatch", "depth format without compare support",
                                        "colour format"};
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    int why;
    if (!h) why = HANDLE0;
    else if (!e) why = NO_ENTRY;
    else if (!t) why = e->dead_format ? FINALIZED : UNREGISTERED;
    else if (*view == dummy || !*view) {
        bool fb = false;
        for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == e->tex;
        why = b && b->samples > 1 ? MULTISAMPLE : fb && st_->type == TEXTYPE_2D_ARRAY ? FEEDBACK_ARRAY : !*view ? VIEW_FAILED : TYPE_MISMATCH;
    } else why = b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? DEPTH_NO_COMPARE : COLOUR;
    static int verbose = -1, nverbose;
    static bool logged[NCAUSE];
    static int last_why = -1;
    static uint64_t last_h;
    if (verbose < 0) verbose = getenv("LARECOMP_SHADOW_SLOT_LOG") != NULL;
    bool log = !logged[why] || (verbose && nverbose < 200 && (why != last_why || h != last_h));
    if (log) {
        logged[why] = true;
        if (verbose) nverbose++;
        last_why = why; last_h = h;
        if (t)
            LOG("[vk] shadow slot t%d (stage %d, type %d) f%llu fs %016llx: %s - handle %#llx tic %u, texture %#llx %ux%ux%u "
                "target %u nvn fmt %#x vk fmt %d aspect %#x samples %u: 1x1 depth dummy instead%s\n",
                i, stage, st_->type, (unsigned long long)vk_frame_counter(), (unsigned long long)g_cur_fs_hash, names[why],
                (unsigned long long)h, tic, (unsigned long long)t->addr, t->width, t->height, t->depth, t->target, t->format,
                b ? b->format : 0, b ? b->aspect : 0, b ? b->samples : 0, verbose ? "" : " (once per cause)");
        else
            LOG("[vk] shadow slot t%d (stage %d, type %d) f%llu fs %016llx: %s - handle %#llx tic %u (finalized nvn fmt %#x): "
                "1x1 depth dummy instead%s\n", i, stage, st_->type, (unsigned long long)vk_frame_counter(),
                (unsigned long long)g_cur_fs_hash, names[why], (unsigned long long)h, tic, e && e->dead_format ? e->dead_format - 1 : 0,
                verbose ? "" : " (once per cause)");
    }
    *view = vk_dummy_depth_view(st_->type);
}

// F1 > Shadow sharpness for a shadow map drawn bigger: how many times narrower than the game's its blur is (1 to the
// map's own scale)
static float shadow_narrow(const TexBackend *b) {
    static int env = -2;
    if (env == -2) { const char *v = ENV("LARECOMP_SHADOW_SHARP"); env = v ? atoi(v) : -1; }
    int s = env >= 0 ? env : g_settings.shadow_sharp;
    return s <= 1 ? 1 : (float)s < b->shadow_k ? (float)s : b->shadow_k;
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2], float fr[2]) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    fr[0] = fr[1] = 1;
    NvnTexEntry *ent = NULL;  // (shadow slots: what the view came from)
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = ent = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (e->tex) {
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = ENV("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo[1024];
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0, frame = vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)e->tex >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && memo[ms].tex == e->tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
            } else {
                view = vk_view(naliases ? alias_read(e->tex) : e->tex, &e->view, e->has_view, false, st_->type);
                memo[ms].tex = e->tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(e->tex, &sc[0], &sc[1]);
            renderer_texture_fraction(e->tex, &fr[0], &fr[1]);
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            {   // A shadow map drawn bigger (textures.c tex_shadow_scale) still reports the game's size to the shaders'
                // size queries, and Pokemon Z-A spreads its 16 filter taps by (1 / that size) x a radius: the same
                // blur in the map's coordinates at any size. F1 > Shadow sharpness (shadow_sharpness in the ini;
                // LARECOMP_SHADOW_SHARP=<s> overrides it), up to the map's own scale: the depth map's size queries
                // report s times the game's size, so the taps sit s times closer - s times less blur, as many texels
                // wide as at the game's size. Applies at once. Only the queries see it: the reads use normalized
                // coordinates (uvs() takes the fraction, not this scale).
                TexBackend *sb = (TexBackend *)e->tex->backend;
                if (sb && sb->shadow_k > 1 && (sb->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                    float d = shadow_narrow(sb);
                    sc[0] /= d; sc[1] /= d;
                } else if (sb && sb->shadow_k > 1) {
                    // The 8-bit object-id map drawn beside it (Z-A's self-shadowing guard: a tap on the same object at
                    // about the same depth counts as lit) is read with texelFetch at trunc(its queried size x the
                    // tap's uv): at the game's size that is the 4x4 block's centre, up to 2 texels from where the depth
                    // tap is: the id doesn't belong to the depth's texel and the guard fails along a character's inner
                    // edges (dark streaks across a shirt, a Pokémon's belly; worst with the taps narrowed, sharpness
                    // 3-4). Its real size and no scale instead: the id is read at the depth tap's own texel.
                    sc[0] = sc[1] = 1;
                }
            }
            bool whole = false;  // (the view is a snapshot of the first level)
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = st_->stencil && feedback_sten[k] ? feedback_sten[k] : feedback_view[k];
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                    whole = true;
                }
            if (stage == 1 && i < 64 && (fr[0] != 1 || fr[1] != 1)) {
                // the size of the view's first level (an alias has the same). Whoever binds another image to the slot later sets
                // it again: slot_image
                const TexBackend *b = (const TexBackend *)e->tex->backend;
                uint32_t lv = !whole && e->has_view && (e->view.setmask & 1) ? e->view.base_level : 0;
                if (lv >= b->levels) lv = b->levels - 1;
                tex_im[i][0] = b->width >> lv, tex_im[i][1] = b->height >> lv;
                tex_part = true;
            }
        } else if (e->dead_format) {
            nvn_dead_slot_sampled(e, tic);
        }
    }
    if (h && st.spool && tsc < (uint32_t)st.spool->count) {
        NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
        smp = st_->stencil || st_->sint ? vk_sampler_nearest(sd) : vk_sampler(sd);  // (integer texels: unfiltered)
    }
    {   // (debug) LARECOMP_CS_DUMMY_TEX=<compute code hex>: that compute shader samples 1x1 black textures
        static uint64_t dummy_cs = ~0ull;
        if (dummy_cs == ~0ull) dummy_cs = ENV("LARECOMP_CS_DUMMY_TEX") ? strtoull(ENV("LARECOMP_CS_DUMMY_TEX"), NULL, 16) : 0;
        if (stage == 5 && dummy_cs && st.program && (dummy_cs == 1 || st.program->stages[5].code_addr == dummy_cs))
            view = VK_NULL_HANDLE;  // (1: every compute shader - code addresses change between runs)
    }
    {   // A compute shader reading a scaled depth target with a mip chain: Pokémon Z-A's GPU occlusion culling reading its
        // depth pyramid (the scene depth's own mip levels). Scaled, each level's texels cover less of the screen than the
        // game's (a 2x level: a quarter), so the farthest depth it takes over an object's area is taken over too small an
        // area, and visible things were culled as hidden: low grass at mid range at 2x, more at 3x and 4x (#412).
        // At 2x / 4x it reads the levels from log2(scale) on, unscaled - the game's sizes, texel for texel
        // (vk_view_pyramid). At other scales (1.5x, 3x, Match display, Dynamic, the shares) the levels don't keep the
        // ratio (1.5x: 135 -> 202, 33 -> 50, 16 -> 25): a 1x1 dummy, no occluder, nothing culled for being hidden (lamp
        // posts, hedges, parts of buildings vanished as the player walked). The game's frustum and distance culling
        // still run. LARECOMP_SCALED_OCCLUSION=1: the scaled pyramid as it is (the old way, for comparison).
        static int keep = -1;
        if (keep < 0) keep = ENV("LARECOMP_SCALED_OCCLUSION") && atoi(ENV("LARECOMP_SCALED_OCCLUSION"));
        TexBackend *pb = stage == 5 && view && !keep && ent && ent->tex ? (TexBackend *)ent->tex->backend : NULL;
        if (pb && pb->scalable && pb->levels > 1 && (pb->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && (pb->sx != 1 || pb->sy != 1)) {
            VkImageView pv = vk_view_pyramid(ent->tex, &ent->view, ent->has_view, st_->type);
            static int nlog;
            if (nlog++ < 3) LOG("[vk] scale %.2f: occlusion culling's depth pyramid (%ux%u, %u levels) %s\n", pb->sx,
                                ent->tex->width, ent->tex->height, pb->levels,
                                pv ? "read from the level that has the game's size" : "off for this compute shader");
            view = pv;
            sc[0] = sc[1] = 1;
            fr[0] = fr[1] = 1;
        }
    }
    if (st_->shadow)
        shadow_slot_check(stage, st_, i, h, tic, ent, ent && ent->tex ? (naliases ? alias_read(ent->tex) : ent->tex) : NULL, &view);
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(!st_->stencil && !st_->sint);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

// (set reuse) what a set holds, one entry per descriptor written, in stage_set's order (fixed per program)
typedef struct { uint32_t binding, type; uint64_t a, b, c; } SetEnt;
typedef struct SetCache { uint64_t seq; uint32_t view_gen, ds_gen; int n; VkDescriptorSet set; SetEnt e[MAX_BIND]; } SetCache;

// dyn / ndyn: the set's dynamic offsets are appended at dyn[*ndyn] (binding order, as vkCmdBindDescriptorSets takes
// them); NULL for programs without dynamic buffers (compute).
static VkImageView contact_view;  // (contact_before_lighting: this lighting's contact shadows, or none)
// What the lighting's twin reads besides the game's textures (lit_twin): the contact shadows, GTAO's image, how sure the
// screen's reflections are, the half-size depths; and a row of numbers for each (lit_inputs), in the scale table's rows
// after those of the game's textures
enum { TWIN_NONE, TWIN_LIGHT, TWIN_SUN };
#define LIT_TEX 4
static VkImageView lit_view[LIT_TEX];
static float lit_row[LIT_TEX][4];
static float soft_row[4];  // (the sun shadow mask's twin: its row, after the game's textures' - soft_glsl)

static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[RECOLOUR_TINT_FLOATS], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, uint32_t *ndyn) {
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    uint32_t dbind[MAX_BIND], doff[MAX_BIND];
    int n = 0, nd = 0;
    int sg = stage == 1 ? 1 : 0;
    bool lean = cbuf_lean();
    // ([65]: mirror mode, renderer.m; [66..69]: vertex transform feedback buffers; [RSCALE_LIMIT..]: a fragment shader's
    // limits) (lean: only rows 0, 1..ntex, 65 and those limits are set and read - not with transform feedback, whose rows
    // the lean copy leaves out)
    float rs[RSCALE_ROWS][4];
    bool xfb_rows = stage == 0 && xfb_on;
    if (!lean || xfb_rows) memset(rs, 0, sizeof rs);
    rs[0][0] = rs[0][1] = 1; rs[0][2] = rs[0][3] = 0;
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w; rs[65][1] = rs[65][2] = rs[65][3] = 0;
    if (stage == 0 && xfb_on)
        for (int b = 0; b < 4; b++) {
            uint64_t a = xfb_addr[b];
            if (!a || a < gwin_base || a - gwin_base + xfb_size[b] > gwin_max || (a & 3)) continue;
            uint64_t base = xm_draw ? xm_lo : gwin_base + gmem_lo;  // (the transform feedback mirror's offsets, or the import's)
            if (a < base) continue;
            uint32_t u[4] = {(uint32_t)((a - base) >> 2), (uint32_t)(xfb_size[b] >> 2), 1, 0};  // (offset, size in words)
            memcpy(rs[66 + b], u, 16);
        }
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2], fr[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) {
                ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1];
                fr[0] = tex_fr[sg][ti][0]; fr[1] = tex_fr[sg][ti][1];
            }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh, fr);
            // (past the shader's own textures: only the lighting's twin has any - lit_twin)
            else {
                VkImageView v = p->twin_kind == TWIN_LIGHT && ti - si->ntex < LIT_TEX ? lit_view[ti - si->ntex] : VK_NULL_HANDLE;
                ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), v ? v : vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
                sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; fr[0] = fr[1] = 1;
            }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
                tex_fr[sg][ti][0] = fr[0]; tex_fr[sg][ti][1] = fr[1];
            }
            w[n].pImageInfo = &ii[n];
        } else if (is_ubo(b->type) && b->binding < 17) {
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? stage == 5 && mr_cs ? mr_info() : gfast_info()
                  : b->binding == XFB_BUFFER_INDEX && xm_draw ? (VkDescriptorBufferInfo){xm_buf, 0, XM_SIZE} : gmem_info();
            w[n].pBufferInfo = &bi[n];
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        n++;
    }
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set || !is_ubo(b->type) || (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX)) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            if (sg && tex_part) rs[65][1] = (float)rscale_limits(rs + RSCALE_LIMIT, (const float (*)[2])tex_fr[1], (const uint32_t (*)[2])tex_im,
                                                                 si->ntex < RSCALE_LIMITS ? si->ntex : RSCALE_LIMITS);
            for (int t = 0; t < si->ntex && t < 64; t++) {  // scale x, y, content part x, y
                rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; rs[1 + t][2] = tex_fr[sg][t][0]; rs[1 + t][3] = tex_fr[sg][t][1];
            }
            int nr = si->ntex < 64 ? si->ntex : 64;
            if (stage == 1 && p->twin_kind == TWIN_LIGHT) memcpy(rs[1 + nr], lit_row, sizeof lit_row), nr += LIT_TEX;  // (lit_twin: ntex < 60)
            if (stage == 1 && p->twin_kind == TWIN_SUN) memcpy(rs[1 + nr], soft_row, sizeof soft_row), nr++;
            if (lean && !xfb_rows) bi[n] = ubo_span(rscale_dedupe(sg, (const float (*)[4])rs, nr), 66 * 16);
            else bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
            if (sg) bi[n].range = RSCALE_ROWS * 16;  // (with the limits)
        } else {
            float zero[RECOLOUR_TINT_FLOATS] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, sizeof zero, 256), sizeof zero);
        }
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    // dynamic buffers: the offset moves to the bind (the descriptor keeps buffer and range)
    for (int i = 0; i < n; i++)
        if (w[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            int j = nd++;  // (insertion by binding: the order vkCmdBindDescriptorSets takes the offsets in)
            while (j > 0 && dbind[j - 1] > w[i].dstBinding) { dbind[j] = dbind[j - 1]; doff[j] = doff[j - 1]; j--; }
            dbind[j] = w[i].dstBinding;
            doff[j] = (uint32_t)bi[i].offset;
            bi[i].offset = 0;
        }
    if (nd) {
        if (!dyn || !ndyn) FATAL("stage_set: dynamic buffers without an offset array\n");
        memcpy(dyn + *ndyn, doff, (size_t)nd * sizeof doff[0]);
        *ndyn += (uint32_t)nd;
    }
    extern uint32_t vk_view_gen;
    SetCache *c = NULL;
    SetEnt e[MAX_BIND];
    if (p->reuse && set < 2) {  // the same contents as this program's last set of this index: bind that one again
        if (!p->scache[set]) p->scache[set] = calloc(1, sizeof *p->scache[set]);
        c = p->scache[set];
        memset(e, 0, (size_t)n * sizeof e[0]);  // (padding: compared with memcmp)
        for (int i = 0; i < n; i++) {
            e[i].binding = w[i].dstBinding;
            e[i].type = (uint32_t)w[i].descriptorType;
            if (w[i].pImageInfo) {
                e[i].a = (uint64_t)(uintptr_t)ii[i].sampler; e[i].b = (uint64_t)(uintptr_t)ii[i].imageView; e[i].c = (uint64_t)ii[i].imageLayout;
            } else {
                e[i].a = (uint64_t)(uintptr_t)bi[i].buffer; e[i].b = bi[i].offset; e[i].c = bi[i].range;
            }
        }
        if (c->set && c->seq == vk_pending_seq() && c->view_gen == vk_view_gen && c->ds_gen == ds_gen && c->n == n &&
            !memcmp(c->e, e, (size_t)n * sizeof e[0])) {
            prof_sets_reused++;
            return c->set;
        }
    }
    VkDescriptorSet ds = vk_alloc_set(layout);
    for (int i = 0; i < n; i++) w[i].dstSet = ds;
    if (n) rec_UpdateDescriptorSets((uint32_t)n, w);
    prof_sets_new++;
    if (c) {
        c->set = ds; c->seq = vk_pending_seq(); c->view_gen = vk_view_gen; c->ds_gen = ds_gen; c->n = n;
        memcpy(c->e, e, (size_t)n * sizeof e[0]);
    }
    return ds;
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3], shared; uint64_t code, gh, hash; _Atomic int used; int variant; bool wide; uint64_t records; } CsProg;  // (variant: the compute sweep's)  // (gh: the GLSL's hash, first_use)

// Compute programs run in 32-lane subgroups, as Maxwell's warps do. The game's compute shaders use ballot / shuffle / vote on a 32-lane warp (Pokémon Z-A's GPU culling
// counts the visible instances of a batch with ballot + a leader's atomicAdd); AMD drivers run compute in 64-lane waves by default (RADV), where those counts are wrong:
// whole parts of a scene (walls, arches, lamps, their shadows) were culled, and the translated shader could hang the GPU. Vulkan 1.3 requires the subgroup size control;
// where the device cannot run 32 lanes (min > 32) nothing changes. LARECOMP_VK_CS_SUBGROUP=0: the driver's choice.
static bool cs_subgroup32(void) {
    static int ok = -1;
    if (ok < 0) {
        const char *e = ENV("LARECOMP_VK_CS_SUBGROUP");
        ok = 0;
        if (g_vkc.api >= VK_API_VERSION_1_3 && !(e && !strcmp(e, "0"))) {
            VkPhysicalDeviceSubgroupSizeControlProperties sgp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
            VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sgp};
            vkGetPhysicalDeviceProperties2(g_vk.phys, &pp);
            ok = sgp.minSubgroupSize <= 32 && sgp.maxSubgroupSize >= 32 && (sgp.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT);
            LOG("[vk] compute subgroup sizes %u..%u: %s\n", sgp.minSubgroupSize, sgp.maxSubgroupSize, ok ? "compute programs run in 32 lanes" : "left to the driver");
        }
    }
    return ok;
}

static void build_compute(void *arg) {
    CsProg *cp = arg;
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("pipeline cs", cp->code, 0);
    size_t n = 0;
    extern __thread int vk_spirv_opt_perf;
    vk_spirv_opt_perf = 0;  // (the compute sweep tried the SPIR-V optimizer: 10-30x slower on an RX 580)
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    vk_spirv_opt_perf = 0;
    if (!spv) { atomic_store(&cp->p.state, 2); build_end(bs); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    if (!m) {
        LOG("[compute] cs %llx: shader module creation failed\n", (unsigned long long)cp->code);
        atomic_store(&cp->p.state, 2);
        build_end(bs);
        return;
    }
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo req32 = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                                                                 .requiredSubgroupSize = 32};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = cs_subgroup32() ? &req32 : NULL,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    if (cp->wide && !g_vk.dozen) ci.flags |= VK_PIPELINE_CREATE_DISPATCH_BASE_BIT;  // (cull_wide_dispatch)
    SLOW_FEEDBACK(ci);
    extern bool g_vk_no_opt;
    if (g_vk_no_opt) ci.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    // A driver's compiler can crash on one compute shader too (DirectX 12: deep in vulkan_dzn during the startup
    // preparation): marked like the graphics builds (t_build_*: device.c vk_compile_crash_recover - this worker is
    // given up, the game goes on, cache/gpu_bad_shaders), by its GLSL's hash and "cs" in place of a fragment shader
    const uint64_t cs_mark = 0x6373;
    uint64_t gh = 1469598103934665603ull;
    for (const char *q = cp->si->msl; *q; q++) gh = (gh ^ (uint8_t)*q) * 1099511628211ull;
    extern bool vk_shader_bad(uint64_t vs, uint64_t fs);
    if (vk_shader_bad(gh, cs_mark)) {
        LOG("[compute] cs %llx: skipped (the driver's compiler crashed on it before)\n", (unsigned long long)cp->code);
        vkDestroyShaderModule(g_vk.dev, m, NULL);
        atomic_store(&cp->p.state, 2);
        build_end(bs);
        return;
    }
    extern __thread uint64_t t_build_vs, t_build_fs;
    t_build_vs = gh, t_build_fs = cs_mark;
    cp->gh = gh;
    t_build_state = &cp->p.state, t_build_slot = bs;
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &cp->pipe);
    t_build_vs = t_build_fs = 0;
    t_build_state = NULL;
    SLOW_FEEDBACK_HIT();
    atomic_fetch_add(&stat_compiles, 1);
    atomic_fetch_add(&builds_done, 1);
    atomic_store(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    build_end(bs);
    if (r != VK_SUCCESS) LOG("[compute] cs %llx: pipeline failed: %d\n", (unsigned long long)cp->code, r);
    slow_build(t0, "pipeline cs", cp->code, 0);
}


static uint64_t cs_content_key(uint64_t code_hash, const uint32_t local[3], uint32_t shared) {
    uint64_t h = code_hash;
    for (int i = 0; i < 3; i++) { h ^= local[i]; h *= 0x100000001B3ull; }
    return (h ^ shared) * 0x100000001B3ull;
}

// The storage slots of a compute shader whose ranges are copied to video memory for it (gfast_prepare).
// LARECOMP_GFAST_ALL=1: every bound slot, =0 / unset: the slots the shader reads (si->ssbo_read). (#315: a compute shader's
// slots sit at 0x310 in its driver constants, which ssbo_read doesn't count, so compute dispatches get none copied.
// Copying all of them on AMD was tried (8a2f62a8): an RX 580's crowd dispatches stayed at 33-40 ms - the heap across PCIe
// wasn't what made them slow - so it's off again.)
static uint32_t gfast_slots(const ShaderInfo *si) {
    static _Atomic int all = -1;
    if (all < 0) { const char *e = getenv("LARECOMP_GFAST_ALL"); all = e && atoi(e) != 0; }
    return all ? 0xFFFF : si->ssbo_read;
}
// ---- the culling's large batches side by side (Pokémon Z-A)
// Its three culling shaders (shadow maps, camera, hidden behind something) take one work group per batch - a mesh that
// stands around many times: fences, plants, lamps - and one invocation per copy, 64 of them. A batch with more copies
// goes round a loop, 64 at a time, and in every turn some 20 reads wait for each other, each of them across PCIe: a
// street's one batch of 680 copies made the first two shaders 0.25 ms each at any resolution, the GPU idle otherwise.
// (The third only looks at the copies the second left, 98 of a batch at most there: it stays as it is, more groups
// cost it more than they save.)
// The turns don't need each other - what they share are counters raised with atomics, and the invocation that brings
// a batch's to its size finishes the batch - so they run as more work groups: a dispatch of (batches, n) groups, whose
// y is the turn a group begins with and n the turns it moves on by. n = 1 is the game's own loop, any n gives the same
// lists but for the order within one, which depends on the invocations' timing as it is.
// Where copies are blended their order shows, and it must not change from frame to frame: a batch of more than 64 that
// a draw blends gets one group and the game's loop, in a dispatch of its own ahead of the others' (cull_wide_dispatch;
// up to 64 nothing changes). So does a new one in its first frames, until its draws have been seen (cull_wide_draw). One
// such batch of 104 copies used to take all of them back to the game's loop: the three shaders 1.9 ms a frame in a busy
// street, 1.5 without that (Steam Deck).
// LARECOMP_CULL_WIDE=0: the game's loop, =<n>: always n groups a batch (default: by the largest batch, CW_MAX at most).
#define CW_MAX 16u
#define CW_ARGS 8192u                // the draws' parameters, 32 bytes each (storage 3)
static uint64_t cw_args;             // where they are
// What is known of them, for each of the two cullings: the shadow maps' draws tell nothing of the camera's. The frame each was
// last drawn in with blending, and without (+1; 0: never)
static uint32_t cw_blend[2][CW_ARGS], cw_plain[2][CW_ARGS];
static uint32_t cw_mesh[CW_ARGS];    // whose they were: with another mesh in the place nothing is known yet
static uint32_t cw_since[CW_ARGS];   // (a batch's first draw) the frame its mesh came to the place
static int cw_last;                  // the culling whose draws come now
enum { CW_PLAIN, CW_NEW, CW_BLENDED };
#define CW_FRESH 8  // frames
// b: the batch, n: how many draws it has. A mesh has two records, side by side, for even and odd frames; its first object's
// number (word 1) tells it from the next one to get them. New: some draws of a mesh that has just come weren't seen yet. Only for
// CW_FRESH frames: the game leaves out the draws of a detail level no copy has now, and all of a mesh out of sight, so waiting for
// every draw kept such batches (680 copies in a busy street) in one group each for good, the camera's culling twice as long on an
// RTX 4070. A blended draw that shows later is in the game's order from its second frame on.
// Blended: until it has been drawn without for 600 frames, however long it was out of sight.
// (The shadow maps' culling knows no new ones: in a picture of depth alone no order shows)
static int cw_state(int culling, const uint32_t *b, uint32_t n, uint32_t frame) {
    const uint32_t mesh = (b[0] / 2 + 1) | b[1] << 11, first = b[2];
    if (first >= CW_ARGS || n > CW_ARGS - first) return CW_NEW;
    bool known = true, blended = false;
    for (uint32_t i = first; i < first + n; i++) {
        if (cw_mesh[i] != mesh) {
            cw_mesh[i] = mesh, cw_since[i] = frame;
            for (int c = 0; c < 2; c++) cw_blend[c][i] = cw_plain[c][i] = 0;
        }
        known &= cw_plain[culling][i] != 0;
        blended |= cw_blend[culling][i] && (int32_t)(cw_plain[culling][i] - cw_blend[culling][i]) < 600;
    }
    if (blended) return CW_BLENDED;
    return culling && !known && frame - cw_since[first] < CW_FRESH ? CW_NEW : CW_PLAIN;
}
int g_cull_wide = -2;  // (-1: by the largest batch)
static int cull_wide(void) {
    if (g_cull_wide == -2) { const char *e = ENV("LARECOMP_CULL_WIDE"); g_cull_wide = e ? atoi(e) : -1; }
    return g_cull_wide;
}
// The invocation that brings a batch's counter to its size reads the visible counts the others raised. In the game's loop
// they are all of one group; here they are of several, and on GPUs whose compute units each have a cache of their own
// (AMD) a plain load may return what this one's cache saw before. So the counts are read with atomics, and memory
// barriers stand on both sides of the counter: what went before it is there for who sees it full. (Not a coherent
// buffer: every load then goes across PCIe, 0.09 -> 0.32 ms on an RTX 4070.)
// The guest memory is one buffer, or windows of it behind functions (AMD, Intel: gmem_chunk_decide), which take every
// word by itself - loads, stores and atomics by the same rule, so nothing lies across two. Two forms of atomics:
// t: the shader's text (freed). NULL: the counter isn't found as expected (t is kept).
static char *cull_wide_order(char *t) {
    const bool win = !strstr(t, "atomicAdd(gmem_.w[uint(ga >> 2)]");
    const char *add = win ? "old = GMA_ADD(uint(ga >> 2), " : "old = atomicAdd(gmem_.w[uint(ga >> 2)], ";
    static const char zero[] = "GMW(uint(ga >> 2) + 0u, 0u);", lead[] = "  if (p0) {\n";
    static const char mb[] = "    memoryBarrierBuffer();\n";
    enum { ED = 6 };
    struct { size_t at; int cut; char put[64]; } ed[ED];  // (edits, in text order)
    int ne = 0, found = 0;
    for (const char *a = t; (a = strstr(a, add)); a++) {
        const char *w = strstr(a, "GMW(uint(ga >> 2)"), *next = strstr(a + 1, add);
        if (!w || strncmp(w, zero, sizeof zero - 1) || (next && next < w)) continue;  // (a full counter is set back to 0)
        const char *l = a;
        while (l > t && l[-1] != '\n') l--;
        if (l == t) return NULL;
        const char *g = l - 1;
        while (g > t && g[-1] != '\n') g--;
        const char *off = strstr(g, "+ uint64_t(0)) - ");
        if (!off || off > l) continue;  // (the statistics' counters, further into their buffer)
        bool led = (size_t)(g - t) >= sizeof lead - 1 && !strncmp(g - (sizeof lead - 1), lead, sizeof lead - 1);  // (one a subgroup adds for all)
        const char *end = led ? "    }\n  }\n" : "    }\n", *e = strstr(a, end);
        if (!e || ne + 6 > ED) return NULL;
        e += strlen(end);
        ed[ne].at = (size_t)((led ? g - (sizeof lead - 1) : g) - t), ed[ne].cut = 0, strcpy(ed[ne++].put, mb);
        ed[ne].at = (size_t)(e - t), ed[ne].cut = 0, strcpy(ed[ne++].put, mb);
        const char *c = strstr(e, "+ 0x00000060u);");  // (record + 96: the counts, four a detail level)
        for (int i = 0; i < 4; i++) {
            char x[40];
            int k = snprintf(x, sizeof x, "GMR(uint(ga >> 2) + %du)", i);
            if (!c || !(c = strstr(c, x))) return NULL;
            ed[ne].at = (size_t)(c - t), ed[ne].cut = k;
            snprintf(ed[ne++].put, sizeof ed[0].put, win ? "GMA_ADD(uint(ga >> 2) + %du, 0u)" : "atomicAdd(gmem_.w[uint(ga >> 2) + %du], 0u)", i);
        }
        found++;
    }
    if (found != 1) return NULL;
    char *o = malloc(strlen(t) + (size_t)ne * sizeof ed[0].put + 1), *w = o;
    size_t from = 0;
    for (int i = 0; i < ne; i++) {
        if (ed[i].at < from) { free(o); return NULL; }
        memcpy(w, t + from, ed[i].at - from), w += ed[i].at - from;
        w += sprintf(w, "%s", ed[i].put);
        from = ed[i].at + (size_t)ed[i].cut;
    }
    strcpy(w, t + from);
    free(t);
    return o;
}
// The two shaders by content (NvnShaderStage's hash) take part, and only if their text has the loop as expected:
// one register that starts as the invocation's number and moves on by 64.
static bool cull_wide_patch(CsProg *cp) {
    if (cp->hash != 0x4c5d6d7796545cefull && cp->hash != 0x9a12db944c6b4c38ull) return false;
    if (cp->local[0] != 64 || cp->local[1] != 1 || cp->local[2] != 1 || !cp->si->msl) return false;
    static const char lid[] = " = gl_LocalInvocationID.x;", lid2[] = " = gl_LocalInvocationID.x + gl_WorkGroupID.y * 64u;";
    static const char step2[] = "uint64_t(gl_NumWorkGroups.y * 64u)";
    const char *t = cp->si->msl, *a = strstr(t, lid);
    const char *why = NULL;
    char reg[8] = "", step[80];
    if (a) {
        const char *b = a;
        while (b > t && b[-1] != ' ' && b[-1] != '\n') b--;
        if (a - b < (int)sizeof reg) memcpy(reg, b, (size_t)(a - b)), reg[a - b] = 0;
    }
    int k = snprintf(step, sizeof step, "uint64_t sum = uint64_t(%s) + uint64_t(0x00000040u);", reg);
    const char *s = strstr(t, step);
    int nlid = 0;
    for (const char *q = t; (q = strstr(q, "gl_LocalInvocationID")); q++) nlid++;
    int nsame = 0;  // (every read of the invocation's number goes to the loop's register)
    for (const char *q = t; (q = strstr(q, lid)); q++) nsame += (size_t)(q - t) > strlen(reg) && !strncmp(q - strlen(reg), reg, strlen(reg));
    if (!reg[0] || !s || strstr(s + 1, step) || nsame != nlid) why = "the loop isn't where it was";
    else if (strstr(t, "gl_WorkGroupID.y") || strstr(t, "gl_WorkGroupID.z") || strstr(t, "gl_NumWorkGroups")) why = "it reads its group's y";
    else if (strstr(t, "barrier()") || strstr(t, "\nshared ")) why = "its invocations wait for each other";
    if (why) {
        LOG("[compute] culling shader %016llx: %s, large batches one turn after the other\n", (unsigned long long)cp->hash, why);
        return false;
    }
    char *o = malloc(strlen(t) + (size_t)nlid * sizeof lid2 + sizeof step2 + 1), *w = o;
    for (const char *q = t; *q;) {
        if (!strncmp(q, lid, sizeof lid - 1)) { memcpy(w, lid2, sizeof lid2 - 1), w += sizeof lid2 - 1, q += sizeof lid - 1; continue; }
        if (q == s) {
            size_t head = (size_t)k - strlen("uint64_t(0x00000040u);");
            memcpy(w, q, head), w += head;
            memcpy(w, step2, sizeof step2 - 1), w += sizeof step2 - 1;
            *w++ = ';', q += k;
            continue;
        }
        *w++ = *q++;
    }
    *w = 0;
    char *c = cull_wide_order(o);
    if (!c) {
        LOG("[compute] culling shader %016llx: its counters aren't where they were, large batches one turn after the other\n", (unsigned long long)cp->hash);
        free(o);
        return false;
    }
    free((void *)cp->si->msl);
    cp->si->msl = c;
    LOG("[compute] culling shader %016llx: large batches side by side, up to %u groups (LARECOMP_CULL_WIDE=0: off)\n", (unsigned long long)cp->hash,
        cull_wide() > 0 && (uint32_t)cull_wide() < CW_MAX ? (uint32_t)cull_wide() : CW_MAX);
    return true;
}
// The mesh records' copy in video memory (mr_vram_can): all three culling shaders look at every address, and what lies in
// the copy's place in the ring they read, write and count in the buffer at GFAST_BUFFER_INDEX, which these shaders don't
// use otherwise. Other addresses go on as before, so records in place (no overlap) work with the same text.
static void cull_records_patch(CsProg *cp) {  // (cp->records: the place in the ring its text knows, 0: none)
    if (cp->hash != 0x4c5d6d7796545cefull && cp->hash != 0x9a12db944c6b4c38ull && cp->hash != 0x826ecaa3e76a5962ull) return;
    if (!mr_on() || !snap_base || !mr_vram_can()) return;
    uint64_t own = snap_base + 2 * SNAP_HALF, lo, len;
    gmem_window_get(&lo, &len);
    static const char add1[] = "atomicAdd(gmem_.w[", addw[] = "GMA_ADD(";
    const char *t = cp->si->msl, *m = strstr(t, "void main() {");
    const bool win = m && !strstr(m, add1);
    // (in main only plain loads, stores and additions, one word each)
    if (!m || own < lo || strstr(t, "gfast_") || strstr(m, "GMAND(") || strstr(m, "GMOR(") || strstr(m, "GMCAS(") || (win && strstr(m, "gmem_.")) || !strstr(m, "GMR(")) {
        LOG("[compute] culling shader %016llx: its text isn't as expected, the mesh records stay in the ring\n", (unsigned long long)cp->hash);
        return;
    }
    char *o = malloc(strlen(t) + 1024), *w = o;
    memcpy(w, t, (size_t)(m - t)), w += m - t;
    w += sprintf(w, "layout(std430, set = 0, binding = %d) buffer MRec { uint w[]; } mrec_;\n"
                    "uint mr_r(uint i) { uint o = i - %lluu; return o < %uu ? mrec_.w[o] : GMR(i); }\n"
                    "void mr_w(uint i, uint v) { uint o = i - %lluu; if (o < %uu) mrec_.w[o] = v; else GMW(i, v); }\n"
                    "uint mr_a(uint i, uint v) { uint o = i - %lluu; if (o < %uu) return atomicAdd(mrec_.w[o], v); return %s; }\n",
                 GFAST_BUFFER_INDEX, (unsigned long long)(own - lo) / 4, MR_SIZE / 4, (unsigned long long)(own - lo) / 4, MR_SIZE / 4,
                 (unsigned long long)(own - lo) / 4, MR_SIZE / 4, win ? "GMA_ADD(i, v)" : "atomicAdd(gmem_.w[i], v)");
    bool ok = true;
    for (const char *q = m; *q;) {
        if (!strncmp(q, "GMR(", 4)) { memcpy(w, "mr_r", 4), w += 4, q += 3; continue; }
        if (!strncmp(q, "GMW(", 4)) { memcpy(w, "mr_w", 4), w += 4, q += 3; continue; }
        if (win && !strncmp(q, addw, sizeof addw - 1)) { memcpy(w, "mr_a", 4), w += 4, q += sizeof addw - 2; continue; }
        if (!win && !strncmp(q, add1, sizeof add1 - 1)) {  // atomicAdd(gmem_.w[<word>], <value>)
            q += sizeof add1 - 1;
            const char *e = strchr(q, ']');
            if (!e || memchr(q, '\n', (size_t)(e - q))) { ok = false; break; }
            memcpy(w, "mr_a(", 5), w += 5;
            memcpy(w, q, (size_t)(e - q)), w += e - q;
            q = e + 1;
            continue;
        }
        *w++ = *q++;
    }
    *w = 0;
    if (!ok || (!win && strstr(strstr(o, "void main() {"), "gmem_."))) {
        LOG("[compute] culling shader %016llx: an access to memory isn't as expected, the mesh records stay in the ring\n", (unsigned long long)cp->hash);
        free(o);
        return;
    }
    free((void *)cp->si->msl);
    cp->si->msl = o;
    cp->records = own;
}
// (an indirect draw, its parameters at pa) one of the culled batches: with blending or without?
static void cull_wide_draw(uint64_t pa) {
    if (!cw_args || pa < cw_args || pa - cw_args >= CW_ARGS * 32) return;
    extern uint64_t renderer_exec_frame(void);
    (st.color_state[0] & 0xFF ? cw_blend : cw_plain)[cw_last][(pa - cw_args) / 32] = (uint32_t)renderer_exec_frame() + 1;
}
// (a dispatch) How many groups a batch gets: enough for the largest one's turns, only the speed depends on it - a group's
// loop goes on where the groups' turns end. cw_own: the batches of more than 64 that are blended or new, which get one group.
// Which batch that is has to be what the GPU will find: true under the overlap, where the list (storage 0) is a copy of ours
// and mr_cpu has the records (storage 1) as this dispatch gets them. The game's own memory may be a frame ahead: there one group
// for all if a batch is blended (a new one counts as not blended: it would keep them all back), as on Direct3D 12, where
// vkCmdDispatchBase isn't tried.
#define CW_OWN 64
static uint32_t cw_own[CW_OWN], cw_nown;  // (in the list's order)
static uint32_t cull_wide_look(const CsProg *cp, uint32_t gx) {
    // (word 1 of a record: which of the cullings the mesh takes part in. The shaders leave the others at once)
    const int culling = cp->hash == 0x4c5d6d7796545cefull ? 0 : 1;  // (shadow maps, camera)
    const uint32_t part = culling ? 0x1800 : 0x400;
    cw_last = culling, cw_nown = 0;
    int set = cull_wide();
    if (set >= 0) return set < 1 ? 1 : (uint32_t)set > CW_MAX ? CW_MAX : (uint32_t)set;
    extern uint64_t renderer_exec_frame(void);
    const Range *l = &sbufs(5)[0], *m = &st.sbuf[5][1];
    const uint32_t f = (uint32_t)renderer_exec_frame();
    if (st.sbuf[5][3].addr != cw_args) cw_args = st.sbuf[5][3].addr, memset(cw_mesh, 0, sizeof cw_mesh);
    if (!l->addr || l->size < 64 || !m->addr || m->size < 128) return 1;
    const bool exact = mr_due && l->addr != st.sbuf[5][0].addr && !g_vk.dozen;
    const uint32_t *list = (const uint32_t *)(uintptr_t)l->addr, *rec = mr_due ? mr_cpu : (const uint32_t *)(uintptr_t)m->addr;
    uint32_t n = list[0], most = 0, nl = (uint32_t)(l->size / 32) - 1, nm = (uint32_t)(m->size / 128);
    if (n > gx) n = gx;
    if (n > nl) n = nl;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t *b = list + 8 + 8 * i, *r = b[0] < nm ? rec + b[0] * 32 : NULL;
        if (!r) continue;
        const int state = cw_state(culling, b, r[3], f);  // (small ones too: whose places they are)
        if (r[2] <= 64 || !(r[1] & part)) continue;
        if (state == CW_BLENDED || (state == CW_NEW && exact)) {
            static bool logged, logged_all;
            const bool all = !exact || cw_nown == CW_OWN;
            if (state == CW_BLENDED && !logged) { logged = true; LOG("[compute] culling: a batch of %u copies is blended, in the game's own order\n", r[2]); }
            if (all && !logged_all) { logged_all = true; LOG("[compute] culling: all batches in the game's own order for now (%s)\n", exact ? "too many blended or new ones" : "one is blended, no copy of the records"); }
            if (all) { cw_nown = 0; return 1; }
            cw_own[cw_nown++] = i;
        } else if (r[2] > most) most = r[2];
    }
    uint32_t groups = most / 64 + (most % 64 != 0);
    if (groups > CW_MAX) groups = CW_MAX;
    if (groups < 1) groups = 1;
    static uint32_t top = 1;
    if (groups > top) top = groups, LOG("[compute] culling: %u groups a batch now, the largest has %u copies\n", groups, most);
    return groups;
}
// The dispatch: every batch once. Those of their own first: they take the longest, and the rest runs beside them. What the
// parts share are the counters they raise with atomics, as the groups of one dispatch do: no barrier between them.
static void cull_wide_dispatch(VkCommandBuffer cb, const CsProg *cp, uint32_t gx) {
    const uint32_t groups = cull_wide_look(cp, gx);
    if (groups == 1 || !cw_nown) { rec_CmdDispatch(cb, gx, groups, 1); return; }
    for (uint32_t i = 0; i < cw_nown; i++) rec_CmdDispatchBase(cb, cw_own[i], 0, 0, 1, 1, 1);
    for (uint32_t i = 0, at = 0; i <= cw_nown; i++) {
        const uint32_t end = i < cw_nown ? cw_own[i] : gx;
        if (end > at) rec_CmdDispatchBase(cb, at, 0, 0, end - at, groups, 1);
        at = end + 1;
    }
}

static bool translate_compute(CsProg *cp, const uint8_t *code, size_t max, uint64_t addr) {
    ShaderKey k = {0};
    k.glsl = 1;
    pthread_mutex_lock(&translate_lock);  // (the globals too: the render thread translates as well - run_queued_now)
    translate_globals_set();
    // (unknown: a record from before the size was kept - the most the hardware has, 48 KB, or what this GPU allows)
    uint32_t smax = g_vk.props.limits.maxComputeSharedMemorySize;
    maxwell_shared_bytes = cp->shared ? cp->shared : smax < 0xC000 ? smax : 0xC000;
    extern bool maxwell_cs_no_gfast;
    extern bool maxwell_cs_uniform_pc;
    maxwell_cs_no_gfast = cp->variant & 1;  // (the compute sweep: heap only)
    maxwell_cs_uniform_pc = (cp->variant & 2) != 0;  // (... and one pc a turn)
    cp->si = maxwell_translate(code, max, STAGE_COMPUTE, &k);
    // Nothing of its buffers is ever copied to video memory (gfast_slots): built again without the search for a copy at
    // every access. Pokemon Z-A's three culling shaders in a street: 0.83 -> 0.70 ms a frame, 129 -> 131 fps (RTX, 4K DLSS).
    if (cp->si->uses_gmem_map && !maxwell_cs_no_gfast && !gfast_slots(cp->si)) {
        maxwell_free(cp->si);
        maxwell_cs_no_gfast = true;
        cp->si = maxwell_translate(code, max, STAGE_COMPUTE, &k);
    }
    maxwell_cs_no_gfast = maxwell_cs_uniform_pc = false;
    if (cp->si->msl && cull_wide() != 0) cp->wide = cull_wide_patch(cp);
    if (cp->si->msl && cull_records() != 0) cull_records_patch(cp);
    if (ENV("LARECOMP_DUMP_GLSL")) {  // (debug) build/glsl/<code address>.comp
        mkdir("build/glsl", 0755);
        char path[96];
        if (cp->variant) snprintf(path, sizeof path, "build/glsl/%llx_v%d.comp", (unsigned long long)addr, cp->variant);  // (a sweep variant)
        else snprintf(path, sizeof path, "build/glsl/%llx.comp", (unsigned long long)addr);
        FILE *f = fopen(path, "wb");
        if (f) { fputs(cp->si->msl ? cp->si->msl : cp->si->error, f); fclose(f); }
    }
    pthread_mutex_unlock(&translate_lock);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)addr);
        atomic_store(&cp->p.state, 2);
        return false;
    }
    return true;
}

// ---- compute sweep (#315): an RX 580's [gpuprof] rows put Lumiose's three crowd dispatches at 23 + 16 + 9 ms a
// frame (0.3-0.7 ms on an RTX 4060 Ti), and the first guess - their storage slots in video memory - changed nothing.
// Rather than a test build per guess, the game times the guesses itself: when a slow frame's profile has compute
// dispatches over CSW_MS, each such shader (by content, up to CSW_T) gets variants built beside it - 1: loads, stores
// and atomics on the heap only (no gfast copy / gfind table search per access), 2: its switch (pc) state machine one
// pc a turn for the subgroup (translate.c maxwell_cs_uniform_pc), 3: both - and
// each variant in turn replaces it (only once built: the original runs meanwhile), for a profiled frame every
// CSW_WAIT. The log gets a [cs-sweep] table; a variant at least 30% faster than the original stays in use. Once a
// session. The variants compute the same thing as the original. LARECOMP_CS_SWEEP=1: on (off by default), LARECOMP_CS_SWEEP_MS: the bar.
#define CSW_T 3
#define CSW_N 4
#define CSW_MS (ENV("LARECOMP_CS_SWEEP_MS") ? atof(ENV("LARECOMP_CS_SWEEP_MS")) : 3.0)  // (tests: a lower bar)
#define CSW_WAIT 6000000000ull
static uint64_t csw_hash[CSW_T];      // the shaders swept (content hash)
static int csw_nt;                    // (csw_state: 0 not yet, 1 sweeping, 2 done; csw_variant: the one in use, 0 the original)
static int csw_pick[CSW_T];           // after the sweep: each shader's variant
static double csw_ms[CSW_T][CSW_N];   // GPU ms a frame, by variant (0: not measured)
static uint64_t csw_since;            // when this variant went in, or its last sample (ns)
#define CSW_SAMPLES 3
static CsProg *csw_prog[CSW_T][CSW_N];
// (dispatch) the program to run for cp: a variant of a swept shader when it's built, else cp
static CsProg *csw_choose(CsProg *cp, NvnShaderStage *ss, uint64_t *hash_out) {
    uint64_t h = shader_stage_hash(ss);
    *hash_out = h;
    if (!csw_state || !h) return cp;
    int t = 0;
    while (t < csw_nt && csw_hash[t] != h) t++;
    if (t == csw_nt) return cp;
    // (every variant built at once, at the shader's first dispatch in the sweep: AMD's compiler took 23-45 s for each
    // optimized one of these on an RX 580, and one after the other ran past the wait. The SPIR-V optimizer variants
    // timed 10-30x slower there: replaced by the uniform pc ones.)
    for (int k = 1; csw_state == 1 && k < CSW_N; k++) {
        if (csw_prog[t][k]) continue;
        CsProg *w = csw_prog[t][k] = calloc(1, sizeof *w);
        memcpy(w->local, cp->local, sizeof w->local);
        w->shared = cp->shared, w->code = cp->code, w->hash = cp->hash, w->variant = k;
        if (translate_compute(w, (const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000, ss->code_addr))
            run_job(build_compute, w, &w->p.state);
    }
    int v = csw_state == 2 ? csw_pick[t] : csw_variant;
    CsProg *w = v ? csw_prog[t][v] : NULL;
    return w && atomic_load(&w->p.state) == 1 ? w : cp;
}
static void csw_start(const double *ms, const uint64_t *cs, int n) {  // (a slow frame's rows)
    static int off = -1;
    // (off by default since a157c605 fixed #315 at its cause: the sweep builds three variants of a shader mid-game,
    // 23-45 s each on AMD - a diagnostic for a log, LARECOMP_CS_SWEEP=1)
    if (off < 0) off = !ENV("LARECOMP_CS_SWEEP") || !atoi(ENV("LARECOMP_CS_SWEEP"));
    if (off || csw_state) return;
    for (int i = 0; i < n && csw_nt < CSW_T; i++) {
        if (!cs[i] || ms[i] < CSW_MS) continue;
        int t = 0;
        while (t < csw_nt && csw_hash[t] != cs[i]) t++;
        if (t == csw_nt) csw_hash[csw_nt++] = cs[i];
    }
    if (!csw_nt) return;
    csw_state = 1, csw_variant = 0, csw_samples = 0, csw_since = plat_now_ns() - CSW_WAIT;  // (v0, the original, first)
    LOG("[cs-sweep] %d slow compute shader%s: timing the original (v0) and variants 1-%d (1 heap only, 2 "
        "one pc a turn, 3 both), %d frames each (LARECOMP_CS_SWEEP=1)\n", csw_nt, csw_nt == 1 ? "" : "s", CSW_N - 1,
        CSW_SAMPLES);
}
static void csw_end(void) {
    csw_state = 2, csw_variant = 0;
    for (int t = 0; t < csw_nt; t++) {
        char b[200];
        int n = snprintf(b, sizeof b, "[cs-sweep] cs %016llx:", (unsigned long long)csw_hash[t]);
        int best = 0;
        for (int v = 0; v < CSW_N; v++) {
            if (csw_ms[t][v] > 0) n += snprintf(b + n, sizeof b - n, " v%d %.2f ms", v, csw_ms[t][v]);
            else n += snprintf(b + n, sizeof b - n, " v%d -", v);
            if (v && csw_ms[t][v] > 0 && csw_ms[t][v] < csw_ms[t][best]) best = v;
        }
        csw_pick[t] = best && csw_ms[t][best] < 0.7 * csw_ms[t][0] ? best : 0;
        if (ENV("LARECOMP_CS_VARIANT")) csw_pick[t] = atoi(ENV("LARECOMP_CS_VARIANT")) & 3;  // (tests: this one, whatever the times)
        LOG("%s -> v%d in use\n", b, csw_pick[t]);
    }
}
// (vk_gpuprof_take_request) the sweep's next profile, when the variant has been in long enough and is built
static bool csw_tick(void) {
    if (csw_state != 1 || plat_now_ns() - csw_since < (csw_samples ? 1000000000ull : CSW_WAIT)) return false;
    bool built = true, failed = false;
    for (int t = 0; t < csw_nt && csw_variant; t++) {
        int s = csw_prog[t][csw_variant] ? atomic_load(&csw_prog[t][csw_variant]->p.state) : 0;
        if (s != 1) built = false;
        if (s == 2) failed = true;
    }
    // (not built yet: waited up to 2 minutes - a failed build or a shader no longer dispatched is skipped)
    if (!built && !failed && plat_now_ns() - csw_since < 120000000000ull) return false;
    if (!built) {
        LOG("[cs-sweep] variant %d: %s, skipped\n", csw_variant, failed ? "its build failed" : "not built in 2 minutes");
        if (++csw_variant == CSW_N) csw_end();
        csw_since = plat_now_ns();
        return false;
    }
    gp_sweep = true;
    return true;
}
// (vk_gpuprof_report) the sweep's profile: this variant's GPU time per shader
static void csw_measured(const double *ms, const uint64_t *cs, int n) {
    for (int t = 0; t < csw_nt; t++) {
        double sum = 0;
        for (int i = 0; i < n; i++) if (cs[i] == csw_hash[t]) sum += ms[i];
        csw_ms[t][csw_variant] += sum / CSW_SAMPLES;
    }
    csw_since = plat_now_ns();
    if (++csw_samples < CSW_SAMPLES) return;
    csw_samples = 0;
    if (++csw_variant == CSW_N) csw_end();
}

// Compute programs by code address and fingerprint (cs_kv), and by content - code hash and workgroup size
// (cs_content_kv). The address table was 256 fixed entries, and Z-A loads the same few compute shaders at new
// addresses as areas stream in (12 programs, over 256 addresses in a 24-minute session): once full, a new address
// was never kept, so each of its dispatches made a new program, translated it and built another pipeline (skipped
// while building, never freed) - "compile 228, 228 skipped" a second, ~1 GB more process memory a minute, the game
// hitching then slowing down after an hour or so (#70: 7.5 -> 26 GB). Now the tables grow, and a known shader at a
// new address takes the program it already has (a failed one too: not translated again). (Render thread only.)
static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    // The workgroup size is a specialization constant of the pipeline, read from the control section, not the code:
    // it is part of the address cache's fingerprint (the same code with another local size got the first one's
    // pipeline - a dispatch of the wrong number of invocations)
    uint32_t local[3];
    for (int i = 0; i < 3; i++) {
        local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!local[i]) local[i] = 1;
    }
    uint32_t shared = ss->control ? *(const uint32_t *)(ss->control + 0x754) : 0;  // (shared memory bytes: LDS / STS)
    uint64_t fp = code_fp(ss);
    fp ^= ((uint64_t)local[0] | (uint64_t)local[1] << 21 | (uint64_t)local[2] << 42) * 0x9E3779B97F4A7C15ull;
    fp ^= (uint64_t)shared * 0xC2B2AE3D27D4EB4Full;
    uint64_t ak = (ss->code_addr * 0xff51afd7ed558ccdull) ^ fp;
    if (!ak) ak = 1;
    KvEnt *ae = kv_find(&cs_kv, ak);
    if (ae->key) return ae->val;
    static bool logged;  // (what the old 256-entry table could not hold)
    if (cs_kv.n >= 256 && !logged) {
        logged = true;
        LOG("[compute] 256 code addresses for %u compute programs (the same shaders loaded again elsewhere)\n", cs_content_kv.n);
    }
    if (shader_rec_recording()) {
        ShaderRec rec = {.kind = 'C', .vs = shader_stage_hash(ss), .local = {local[0], local[1], local[2]}, .shared = shared};
        shader_rec_note(&rec);
        shader_seen_code(rec.vs, ss);  // (its code for the next start's preparation: shader_prep.h)
    }
    uint64_t ch = shader_stage_hash(ss);
    uint64_t ck = ch ? cs_content_key(ch, local, shared) : 0;
    KvEnt *ce = ck ? kv_find(&cs_content_kv, ck) : NULL;
    CsProg *cp = ce && ce->key ? ce->val : NULL;  // (this shader, already met at another address)
    if (!cp && ch && prep_cs_n) cp = PREP_GET(prep_cs, ck);  // prepared before the game
    if (cp) {
        if (ce && !ce->key) kv_set(&cs_content_kv, ce, ck, cp);
        kv_set(&cs_kv, kv_find(&cs_kv, ak), ak, cp);  // (found again: the set above may have moved the table)
        shader_fp_check(&cp->p.fp[0], ss, "cs");
        return cp;
    }
    shader_first_visit("compute", ch, 0, ck);
    cp = calloc(1, sizeof *cp);
    shader_fp_check(&cp->p.fp[0], ss, "cs");  // (takes the fingerprint)
    cp->code = ss->code_addr;  // (for the build logs)
    note_code(ss, fp, "cs");
    kv_set(&cs_kv, ae, ak, cp);
    if (ck) kv_set(&cs_content_kv, kv_find(&cs_content_kv, ck), ck, cp);
    memcpy(cp->local, local, sizeof local);
    cp->shared = shared, cp->hash = ch;
    if (!translate_compute(cp, (const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000, ss->code_addr))
        return cp;
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    run_job(build_compute, cp, &cp->p.state);
    return cp;
}

// ================================================================== shader preparation (shader_prep.h)
// Each record: translated (graphics: prep_translate; compute here), compiled and built on the worker threads (run_job),
// kept in the prep_* tables for the game.
typedef struct { void (*fn)(void *); void *arg; } PrepJob;
static void prep_job_run(void *a) {
    PrepJob *j = a;
    t_prep_job = true;
    j->fn(j->arg);
    t_prep_job = false;
    free(j);
    prep_pending--;
}
static void prep_job(void (*fn)(void *), void *arg) {
    PrepJob *j = malloc(sizeof *j);
    j->fn = fn, j->arg = arg;
    prep_pending++;
    run_job(prep_job_run, j, NULL);
}

static _Atomic int prep_pipe_dups;  // records whose pipeline another record already made
static _Atomic int prep_tr_failed;  // programs whose translation failed (prep_translate)
// (Pokémon Z-A: only once the game has set up its physical memory window - the translations bake its base and size
// in, and before that it's Link's Awakening's heap: the start screen's preparation would have made every program with
// the wrong one. Z-A's runs at its start instead, shader_prep.c shader_prep_boot)
bool game_files_are_la(const char *game_dir);  // (runtime/game_addresses.c)
bool renderer_prepare_begin(void) { return g_vk.dev != VK_NULL_HANDLE && (gwin()->phys || game_files_are_la("extracted")); }
int renderer_prepare_pending(void) { return prep_pending; }
static void gpl_probe(void);
static void gpl_probe_note(Pipe *pp);
static bool prep_release_on(void);
static void prep_release(void);
void renderer_prepare_all_cores(bool on) { run_job_all_cores(on); }
void renderer_prepare_end(void) {
    vk_pipeline_cache_save();  // (otherwise only kept at exit)
    static bool logged;        // (the counts: once per process, the background preparation runs once)
    if (!logged) {
        logged = true;
        pthread_mutex_lock(&prep_lock);
        size_t n = prep_pipes_n;
        pthread_mutex_unlock(&prep_lock);
        LOG("[vk] prepared %zu pipelines (%d records shared one, vertex input %s; %d programs failed to translate)\n", n,
            atomic_load(&prep_pipe_dups), g_vk.vids ? "dynamic" : "in each pipeline", atomic_load(&prep_tr_failed));
        if (g_vk.gpl_probe) gpl_probe();
    }
    if (prep_release_on()) prep_release();
}

// Under 24 GB of RAM the prepared programs and pipelines are let go once built (#222: an 8 GB laptop, the game at
// 9.1 GB, Windows paging it out - stalls of 1-7 s in battles; #415: a 16 GB laptop, 8781 pipelines kept, the process at
// 11.7 GB right after them and 14 GB in play, the GPU's submissions waiting 100-400 ms each for 16 ms of work and the
// frame rate sinking from 60 to 4 over half an hour). Kept, they cost ~2.3 GB of process memory (4261 pipelines
// from 4404 programs, most of it the driver's: Lumiose walk, RTX 2080 Ti, 9.7 -> 7.4 GB) for the ~240 one area uses.
// Their builds stay in the pipeline cache (saved just before) and the driver's own: the game makes what it uses again
// at first use, a cache hit each (entering Lumiose: 314 in about a second, one 98 ms frame). Graphics only - the few
// compute programs stay. Only while no game runs (the preparation's own rule, shader_prep.h): nothing has taken one yet.
// LARECOMP_SHADER_PREP_KEEP=1 keeps them, =0 lets them go on any PC; F1 > Compatibility > Prepare shaders at start: On
// keeps them too.
static bool prep_release_on(void) {
    const char *e = ENV("LARECOMP_SHADER_PREP_KEEP");
    if (e && *e) return atoi(e) == 0;
    return g_settings.gpu_compat[GPU_SHADER_PREP] != GPU_ON && SDL_GetSystemRAM() < 24 * 1024;
}
static void prep_release(void) {
    pthread_mutex_lock(&prep_lock);
    size_t np = 0, ng = 0;
    for (size_t i = 0; i < prep_pipes_cap; i++) {
        Pipe *p = prep_pipes[i].obj;
        if (!prep_pipes[i].key || !p) continue;
        if (p->pipe) vkDestroyPipeline(g_vk.dev, p->pipe, NULL);
        free(p), np++;
    }
    for (size_t i = 0; i < prep_progs_cap; i++) {
        Prog *p = prep_progs[i].obj;
        if (!prep_progs[i].key || !p) continue;
        VkShaderModule m[3] = {p->vs, p->fs, p->fs_late};
        for (int j = 0; j < 3; j++) if (m[j]) vkDestroyShaderModule(g_vk.dev, m[j], NULL);
        if (p->layout) vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
        for (int j = 0; j < 2; j++)  // ([2]: the shared heap chunk set's, gmem_chunk_layout)
            if (p->set_layout[j]) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[j], NULL);
        maxwell_free(p->vi);
        maxwell_free(p->fi);
        free(p), ng++;
    }
    free(prep_pipes), free(prep_progs);
    prep_pipes = prep_progs = NULL;
    prep_pipes_cap = prep_progs_cap = prep_pipes_n = prep_progs_n = 0;
    pthread_mutex_unlock(&prep_lock);
    LOG("[vk] prepared shaders let go (%d MB RAM%s): %zu pipelines, %zu programs - the game builds what it uses from the "
        "warm caches\n", SDL_GetSystemRAM(), ENV("LARECOMP_SHADER_PREP_KEEP") ? ", LARECOMP_SHADER_PREP_KEEP=0" : ", under 24 GB",
        np, ng);
}

typedef struct PrepPipe { Pipe *pp; ShaderRec r; struct PrepPipe *next; } PrepPipe;
static void prep_pipeline(void *arg) {
    PrepPipe *a = arg;
    Prog *pr = a->pp->k.prog;
    if (atomic_load(&pr->state) != 1) { free(a->pp); free(a); return; }  // (its program failed: queued only once built)
    const ShaderRec *r = &a->r;
    // the pass's attachment formats as begin_pass makes them for these targets
    VkFormat color[8] = {0}, depth = VK_FORMAT_UNDEFINED, stencil = VK_FORMAT_UNDEFINED;
    uint32_t ncolor = r->ncolor;
    for (uint32_t i = 0; i < ncolor && i < 8; i++) {
        if (!r->color[i]) continue;
        VkFormat b = vk_image_format(r->color[i], NULL);
        color[i] = r->cview[i] && vk_format(r->color[i]) == b ? vk_format(r->cview[i]) : b;
    }
    while (ncolor && !r->color[ncolor - 1]) ncolor--;
    if (r->depth && renderer_format_is_depth(r->depth)) {
        VkImageAspectFlags asp;
        VkFormat b = vk_image_format(r->depth, &asp);
        if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) depth = b;
        if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) stencil = b;
    }
    const PipeIn in = {r->attrib, r->nattrib, r->stream, r->nstream, r->color, r->channel_mask, r->blend_on, r->blend,
                       r->a2c, r->topo, r->poly_fill};
    pipe_key_fill(&a->pp->k, pr, &in, color, ncolor, depth, stencil, r->samples ? r->samples : 1, NULL);
    uint64_t ph = hash_words(0xcbf29ce484222325ull, &a->pp->k, sizeof a->pp->k);
    if (!ph) ph = 1;
    // Another record makes the same pipeline (with dynamic vertex input: every record differing only in its vertex
    // layout): built once. Claimed before the build, so records on other worker threads at the same time see it too
    // (the game skips a draw whose prepared pipeline is still building or failed, as with one it builds itself).
    pthread_mutex_lock(&prep_lock);
    bool dup = prep_get(prep_pipes, prep_pipes_cap, ph) != NULL;
    if (!dup) prep_put(&prep_pipes, &prep_pipes_cap, &prep_pipes_n, ph, a->pp);
    pthread_mutex_unlock(&prep_lock);
    if (dup) { atomic_fetch_add(&prep_pipe_dups, 1); free(a->pp); free(a); return; }
    build_pipeline(a->pp);
    if (g_vk.gpl_probe) gpl_probe_note(a->pp);
    free(a);
}

// A prepared program just translated whose record names integer textures its shaders don't sample (key_slots_mask; the
// lists from before that hold most programs twice): the draws ask for it by the key without them. Another program has
// that key: true, p isn't built and its records' pipelines are that one's. None has: p takes it, and an empty program
// that points to p takes p's old key (every program is in the table once: prep_release). No draw can hold p yet: the
// game waits for the preparation (shader_prep_boot).
static bool prep_same_prog(Prog *p) {
    const uint64_t was = prog_content_key(p->prep_vh, p->prep_fh, &p->vkey, &p->fkey);
    if (!key_slots_mask(&p->fkey, p->prep_fh)) return false;
    const uint64_t is = prog_content_key(p->prep_vh, p->prep_fh, &p->vkey, &p->fkey);
    Prog *stub = calloc(1, sizeof *stub);
    pthread_mutex_lock(&prep_lock);
    Prog *q = prep_get(prep_progs, prep_progs_cap, is);
    PrepPipe *w = NULL;
    if (q) {
        p->prep_same = q;
        w = p->prep_wait, p->prep_wait = NULL;
        if (atomic_load(&q->state) == 0)  // (q's own turn queues them)
            for (PrepPipe *n; w; w = n) n = w->next, w->pp->k.prog = q, w->next = q->prep_wait, q->prep_wait = w;
        atomic_store(&p->state, 1);
    } else {
        stub->prep_same = p, stub->prep_vh = p->prep_vh, stub->prep_fh = p->prep_fh;
        atomic_store(&stub->state, 1);
        prep_put(&prep_progs, &prep_progs_cap, &prep_progs_n, was, stub);
        prep_put(&prep_progs, &prep_progs_cap, &prep_progs_n, is, p);
        stub = NULL;
    }
    pthread_mutex_unlock(&prep_lock);
    free(stub);
    for (PrepPipe *n; w; w = n) n = w->next, w->pp->k.prog = q, prep_job(prep_pipeline, w);
    return q != NULL;
}

// A prepared program translated and compiled on a worker - on the preparing thread alone, a first start after a
// translator update took 100-124 s behind the logos (#297 #298; 18.0 -> 7.1 s on an i7-9700K). Its records' pipelines
// wait on it (prep_wait) and are queued once it is built: a worker waiting for it held up the translations.
static void prep_translate(void *arg) {
    Prog *p = arg;
    bool ok = translate_program_now(p);
    free((void *)(uintptr_t)p->code[0]), free((void *)(uintptr_t)p->code[1]);
    p->code[0] = p->code[1] = 0;
    if (ok && prep_same_prog(p)) return;
    if (ok) compile_program(p);
    else atomic_fetch_add(&prep_tr_failed, 1);
    pthread_mutex_lock(&prep_lock);  // (its state is set: renderer_prepare queues later records itself)
    PrepPipe *w = p->prep_wait;
    p->prep_wait = NULL;
    pthread_mutex_unlock(&prep_lock);
    for (PrepPipe *n; w; w = n) n = w->next, prep_job(prep_pipeline, w);  // (a failed program's: freed there)
}

bool renderer_prepare(const ShaderRec *r, const ShaderBlob *vsb, const ShaderBlob *fsb) {
    if (r->kind == 'C') {
        uint64_t ck = cs_content_key(r->vs, r->local, r->shared);
        if (PREP_GET(prep_cs, ck)) return true;
        CsProg *cp = calloc(1, sizeof *cp);
        cp->code = r->vs;  // (prepared: its content hash, for the build logs)
        memcpy(cp->local, r->local, sizeof cp->local);
        cp->shared = r->shared, cp->hash = r->vs;
        if (!translate_compute(cp, vsb->code, vsb->const_offset ? vsb->const_offset : 0x10000, 0)) return false;
        PREP_PUT(prep_cs, ck, cp);
        prep_job(build_compute, cp);
        return true;
    }
    // the keys the draw path makes for this state (draw_)
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = (r->flags & SR_FLIP_Y) != 0;
    vkey.depth_minus_one = (r->flags & SR_DEPTH_MINUS_ONE) != 0;
    vkey.flip_x = fkey.flip_x = (r->flags & SR_FLIP_X) != 0;
    for (int i = 0; i < r->nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(r->attrib[i] & 0xFF);
    for (int i = 0; i < r->ncolor && i < 8; i++) if (r->color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(r->color[i]);
    fkey.stencil_slots = r->fstencil, fkey.sint_slots = r->fsint;
    uint64_t ck = prog_content_key(r->vs, r->fs, &vkey, &fkey);
    Prog *p = PREP_GET(prep_progs, ck);
    if (!p) {
        p = calloc(1, sizeof *p);
        p->cmax[0] = vsb->const_offset ? vsb->const_offset : 0x10000;
        p->cmax[1] = fsb->const_offset ? fsb->const_offset : 0x10000;
        p->vkey = vkey;
        p->fkey = fkey;
        p->prep_vh = r->vs, p->prep_fh = r->fs;
        p->hash[0] = r->vs, p->hash[1] = r->fs;
        // (the game files' copies are gone after this call: the job gets its own, with blob_read's zero padding)
        for (int s = 0; s < 2; s++) {
            const ShaderBlob *b = s ? fsb : vsb;
            void *d = b->code ? malloc(b->size + 0x100) : NULL;
            if (d) p->code[s] = (uintptr_t)memcpy(d, b->code, b->size + 0x100);
        }
        pthread_mutex_lock(&prep_lock);  // (a worker may have given another program this key since: prep_same_prog)
        Prog *q = prep_get(prep_progs, prep_progs_cap, ck);
        if (!q) prep_put(&prep_progs, &prep_progs_cap, &prep_progs_n, ck, p);  // (failed ones too: the game then skips them as it would its own)
        pthread_mutex_unlock(&prep_lock);
        if (q) free((void *)(uintptr_t)p->code[0]), free((void *)(uintptr_t)p->code[1]), free(p), p = q;
        else prep_job(prep_translate, p);
    }
    // (a translation that fails later counts as prepared here: renderer_prepare_end logs those)
    if (atomic_load(&p->state) == 2) return false;
    PrepPipe *a = calloc(1, sizeof *a);
    a->pp = calloc(1, sizeof *a->pp);
    a->r = *r;
    pthread_mutex_lock(&prep_lock);
    if (p->prep_same) p = p->prep_same;  // (prep_same_prog)
    a->pp->k.prog = p;
    bool wait = atomic_load(&p->state) == 0;  // (still translating or compiling: prep_translate queues it)
    if (wait) a->next = p->prep_wait, p->prep_wait = a;
    pthread_mutex_unlock(&prep_lock);
    if (!wait) prep_job(prep_pipeline, a);
    return true;
}

// ================================================================== graphics pipeline library probe (measurement only)
// LARECOMP_VK_GPL_PROBE=1 (or =<N>): after shader preparation, the first N prepared pipelines (20; in the order the
// list's records built them) are built again three ways and timed, on the preparing thread, one at a time:
//   full:      one vkCreateGraphicsPipelines, as the game builds them;
//   libraries: the four VK_EXT_graphics_pipeline_library parts (vertex input, pre-rasterization with the vertex shader,
//              fragment shader, fragment output) plus a fast link (no link-time optimization);
//   optimized: the same parts linked again with link-time optimization (what would replace a fast-linked pipeline).
// Every build is cold: no pipeline cache, and a specialization constant no shader reads (a new value per build and
// run) makes each one new to the driver's own caches. The results are destroyed; only [gpl] log lines remain.
// Nothing else uses the extension: the device enables it only with this variable set (device.c).
#ifdef VK_EXT_graphics_pipeline_library
#define GPL_PROBE_MAX 256
static Pipe *gpl_sample[GPL_PROBE_MAX];
static int gpl_nsample;
static void gpl_probe_note(Pipe *pp) {
    if (atomic_load(&pp->state) != 1) return;
    pthread_mutex_lock(&prep_lock);
    if (gpl_nsample < GPL_PROBE_MAX) gpl_sample[gpl_nsample++] = pp;
    pthread_mutex_unlock(&prep_lock);
}

static double gpl_ms_since(uint64_t t0) { return (double)(SDL_GetTicksNS() - t0) / 1e6; }

// One pipeline: [0] full, [1] vertex input, [2] pre-rasterization, [3] fragment shader, [4] fragment output, [5] fast
// link, [6] optimized link (ms). false: a build failed (logged).
static bool gpl_probe_one(const PipeKey *k, uint32_t nonce, double t[7]) {
    PipeCI c;
    pipe_ci_fill(&c, k);
    VkSpecializationMapEntry me = {0x7fff, 0, 4};  // (no shader declares this id: it only makes the build unique)
    VkSpecializationInfo spec = {1, &me, 4, &nonce};
    c.stages[0].pSpecializationInfo = c.stages[1].pSpecializationInfo = &spec;
    VkPipeline full = VK_NULL_HANDLE, lib[4] = {0}, fast = VK_NULL_HANDLE, opt = VK_NULL_HANDLE;
    const char *fail = NULL;
    VkResult r;
    uint64_t t0 = SDL_GetTicksNS();
    r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &c.pi, NULL, &full);
    t[0] = gpl_ms_since(t0);
    if (r != VK_SUCCESS) { fail = "full"; goto out; }
    nonce ^= 0x80000000u;  // (the libraries: new to the caches too, not the full pipeline's shaders again)
    static const VkGraphicsPipelineLibraryFlagsEXT part[4] = {
        VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
    static const char *part_name[4] = {"vertex input", "pre-rasterization", "fragment shader", "fragment output"};
    for (int i = 0; i < 4; i++) {
        VkGraphicsPipelineLibraryCreateInfoEXT li = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                     .pNext = &c.ri, .flags = part[i]};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li,
            .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT,
            .pDynamicState = &c.dy, .layout = c.pi.layout};
        switch (i) {
        case 0: pi.pVertexInputState = c.pi.pVertexInputState; pi.pInputAssemblyState = &c.ia; break;
        case 1: pi.stageCount = 1; pi.pStages = &c.stages[0]; pi.pViewportState = &c.vs; pi.pRasterizationState = &c.rs; break;
        case 2: pi.stageCount = 1; pi.pStages = &c.stages[1]; pi.pDepthStencilState = &c.ds; pi.pMultisampleState = &c.ms; break;
        case 3: pi.pColorBlendState = &c.cb; pi.pMultisampleState = &c.ms; break;
        }
        t0 = SDL_GetTicksNS();
        r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &lib[i]);
        t[1 + i] = gpl_ms_since(t0);
        if (r != VK_SUCCESS) { fail = part_name[i]; goto out; }
    }
    for (int o = 0; o < 2; o++) {
        VkPipelineLibraryCreateInfoKHR li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4,
                                             .pLibraries = lib};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li,
            .flags = o ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0, .layout = c.pi.layout};
        t0 = SDL_GetTicksNS();
        r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, o ? &opt : &fast);
        t[5 + o] = gpl_ms_since(t0);
        if (r != VK_SUCCESS) { fail = o ? "optimized link" : "fast link"; goto out; }
    }
out:
    if (fail) LOG("[gpl] probe: %s build failed (%d)\n", fail, r);
    VkPipeline all[7] = {full, lib[0], lib[1], lib[2], lib[3], fast, opt};
    for (int i = 0; i < 7; i++) if (all[i]) vkDestroyPipeline(g_vk.dev, all[i], NULL);
    return !fail;
}

static void gpl_probe(void) {
    const char *e = getenv("LARECOMP_VK_GPL_PROBE");
    int want = e && atoi(e) > 1 ? atoi(e) : 20;
    if (want > GPL_PROBE_MAX) want = GPL_PROBE_MAX;
    pthread_mutex_lock(&prep_lock);
    int n = gpl_nsample < want ? gpl_nsample : want;
    pthread_mutex_unlock(&prep_lock);
    if (!n) { LOG("[gpl] probe: no prepared pipelines to measure\n"); return; }
    LOG("[gpl] probe: building %d prepared pipelines three ways (cold, one at a time; vertex input %s)\n", n,
        g_vk.vids ? "dynamic" : "in each pipeline");
    double sum[7] = {0}, mx[7] = {0};
    int ok = 0;
    uint32_t nonce = (uint32_t)SDL_GetTicksNS() & 0x7fffffffu;
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < n; i++) {
        const PipeKey *k = &gpl_sample[i]->k;
        double t[7] = {0};
        if (!gpl_probe_one(k, nonce + (uint32_t)i, t)) continue;
        ok++;
        for (int j = 0; j < 7; j++) { sum[j] += t[j]; if (t[j] > mx[j]) mx[j] = t[j]; }
        LOG("[gpl] %2d vs/fs %016llx %016llx: full %.1f ms; libraries %.1f + %.1f + %.1f + %.1f ms, fast link %.2f ms; "
            "optimized link %.1f ms\n", i, (unsigned long long)k->prog->prep_vh, (unsigned long long)k->prog->prep_fh,
            t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
    }
    if (!ok) { LOG("[gpl] probe: every build failed\n"); return; }
    double libs = sum[1] + sum[2] + sum[3] + sum[4];
    LOG("[gpl] probe summary, %d pipelines (%.0f ms in all): full %.0f ms (avg %.1f, max %.1f); "
        "libraries %.0f ms (vertex input %.1f, pre-rasterization %.0f, fragment shader %.0f, fragment output %.1f) "
        "+ fast link %.1f ms (avg %.2f, max %.2f); optimized link %.0f ms (avg %.1f, max %.1f)\n",
        ok, gpl_ms_since(t0), sum[0], sum[0] / ok, mx[0], libs, sum[1], sum[2], sum[3], sum[4], sum[5], sum[5] / ok, mx[5],
        sum[6], sum[6] / ok, mx[6]);
}
#else
static void gpl_probe_note(Pipe *pp) { (void)pp; }
static void gpl_probe(void) {}
#endif

// (debug) LARECOMP_ARGS_TRACE=<frame>:<hex lo>:<hex len>: from that presented frame on, after every operation that can
// write guest memory on the GPU's side (dispatches, buffer copies) and before every submission (the CPU's writes in
// between), the range is compared with its last copy, and 32-byte slots whose first or third word (an indirect draw's
// index count / first index) changed are logged with the operation ("[argstrace]"). Waits for the GPU each time.
static void args_trace(const char *what, uint64_t code) {
    static int init;
    static long from;
    static uint64_t lo, len;
    static uint8_t *copy;
    if (!init) {
        init = 1;
        const char *e = ENV("LARECOMP_ARGS_TRACE");
        unsigned long long l = 0, n = 0;
        if (e && sscanf(e, "%ld:%llx:%llx", &from, &l, &n) == 3 && n && n <= (64u << 20)) { lo = l; len = n & ~31ull; }
    }
    if (!len || (long)renderer_present_count() < from) return;
    static int nowait = -1;  // LARECOMP_ARGS_TRACE_NOWAIT=1: only at submissions, without waiting (keeps the timing)
    if (nowait < 0) nowait = ENV("LARECOMP_ARGS_TRACE_NOWAIT") ? 1 : 0;
    if (nowait && strncmp(what, "cpu", 3)) return;
    if (!nowait) renderer_flush();
    const uint8_t *now = (const uint8_t *)(uintptr_t)lo;
    if (!copy) { copy = malloc(len); memcpy(copy, now, len); LOG("[argstrace] watching %llx+%llx\n", (unsigned long long)lo, (unsigned long long)len); return; }
    static int nlog;
    for (uint64_t o = 0; o < len; o += 32) {
        if (!memcmp(copy + o, now + o, 32)) continue;
        uint32_t a[8], b[8];
        memcpy(a, copy + o, 32), memcpy(b, now + o, 32);
        if ((a[0] != b[0] || a[2] != b[2]) && b[0] < (1u << 22) && !a[3] && !b[3] && nlog++ < 20000)
            LOG("[argstrace] frame %llu %s %llx: %llx %u %u %u %d %u -> %u %u %u %d %u\n", (unsigned long long)renderer_present_count(),
                what, (unsigned long long)code, (unsigned long long)(lo + o), a[0], a[1], a[2], (int)a[3], a[4], b[0], b[1], b[2], (int)b[3], b[4]);
        memcpy(copy + o, now + o, 32);
    }
}

// After a storing dispatch: its writes into storage snapshots, back to the originals. A range the CPU keeps rewriting
// is bound to compute as a copy (snap_storage), and the GPU's writes stayed in the copy - but draws read vertex streams
// from the original, in place (Pokémon Z-A's rain: the particle update moves each drop in buffers the CPU also writes
// new drops into, and the drops were drawn where they were spawned, a sheet hanging ~10 m up). snap_merge.comp writes
// back the words the dispatch changed (copy vs pristine image) where the CPU hasn't rewritten the original since, the
// rule rs_copy_make's remake follows. The original's pages are then the GPU's (vc_mark_gpu: draws read them in place).
// LARECOMP_VK_SNAP_MERGE=0: off (the writes stay in the copy, as before).
static VkPipeline smerge_pipe;
static VkPipelineLayout smerge_layout;
static VkDescriptorSetLayout smerge_set_layout;
static bool smerge_init(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_VK_SNAP_MERGE") || atoi(ENV("LARECOMP_VK_SNAP_MERGE")) != 0;
    if (!on || smerge_pipe) return on && smerge_pipe;
    VkDescriptorSetLayoutBinding b = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
                                      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &smerge_set_layout));
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &smerge_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &pi, NULL, &smerge_layout));
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = smerge_layout,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                .module = vk_builtin_shader("snap_merge.comp"), .pName = "main"}};
    VK_CHECK(vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, NULL, &smerge_pipe));
    return true;
}
static void snap_merge_back(VkCommandBuffer cb) {
    if (!sb_eff_on || gc_lazy || gmem_lo || !gmem_buf) return;  // (the import's offsets must be the window's)
    VkDescriptorSet set = VK_NULL_HANDLE;
    for (int i = 0; i < 16; i++) {
        const Range *o = &st.sbuf[5][i];
        uint64_t c = sb_eff[5][i].addr;
        if (!o->addr || !o->size || c == o->addr) continue;
        const RangeState *e = NULL;
        for (int k = 0; k < nrs && !e; k++) if (rs_tab[k].addr == o->addr && rs_tab[k].size == o->size) e = &rs_tab[k];
        if (!e || e->copy != c || !e->pristine) continue;  // (a copy without an image: not a compute slot's)
        uint64_t lo = o->addr - gwin_base;
        if ((o->addr | c | e->pristine | o->size) & 3 || o->addr < gwin_base || lo + o->size > gmem_size ||
            c < gwin_base || e->pristine - gwin_base + o->size > gmem_size)
            continue;
        if (!set) {
            if (!smerge_init()) return;
            vk_full_barrier(cb);
            set = vk_alloc_set(smerge_set_layout);
            VkDescriptorBufferInfo bi = gmem_info();
            VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi};
            rec_UpdateDescriptorSets(1, &w);
            rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, smerge_pipe);
            rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, smerge_layout, 0, 1, &set, 0, NULL);
        }
        uint32_t pc[4] = {(uint32_t)((c - gwin_base) / 4), (uint32_t)((e->pristine - gwin_base) / 4), (uint32_t)(lo / 4),
                          (uint32_t)(o->size / 4)};
        rec_CmdPushConstants(cb, smerge_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        rec_CmdDispatch(cb, (pc[3] + 255) / 256, 1, 1);
        vc_mark_gpu(lo, lo + o->size);
    }
    if (set) vk_full_barrier(cb);
}

// (snap_apply) a dispatch with these records bound: its storage 1 is the copy from here on. (Not over chunks of the window: the overlap
// is off there by itself, as they have no page write tracking.)
static void mr_bind(void) {
    mr_due = false;
    Range *b = sb_eff[5];
    if (b[1].size != MR_SIZE || b[4].size != 0x100000 || b[3].size != 0x40000 || b[0].size != 0x10020 || !mr_on()) return;
    uint64_t own = gwin_base + snap_base + 2 * SNAP_HALF;
    if (b[1].addr < gwin_base || b[1].addr + MR_SIZE > gwin_base + snap_base || !GM_IN(own, MR_SIZE)) return;
    b[1].addr = own;
    mr_due = true;
}
static VkDescriptorBufferInfo mr_info(void) {  // (records in place, no copy in use: no address of theirs leads here)
    return mr_vram || !mr_due ? (VkDescriptorBufferInfo){mr_vbuf, 0, MR_SIZE} : (VkDescriptorBufferInfo){gmem_buf, GM_OFF(sbufs(5)[1].addr), MR_SIZE};
}
// (after the dispatch's first barrier: every earlier dispatch is done with the copy) the CPU's changes up to this item.
// knows: the dispatch's shader finds the copy in video memory
static void mr_apply(VkCommandBuffer cb, bool knows) {
    if (!mr_due) return;
    if (!knows && mr_vram) mr_novram = true, LOG("[vk] a culling shader reads the mesh records in the ring: their copy goes back there\n");
    bool vram = knows && !mr_novram && cull_records() > 0;
    if (vram != mr_vram) {
        VkBufferCopy all = {vram ? GM_OFF(sbufs(5)[1].addr) : 0, vram ? 0 : GM_OFF(sbufs(5)[1].addr), MR_SIZE};
        rec_CmdCopyBuffer(cb, vram ? gmem_buf : mr_vbuf, vram ? mr_vbuf : gmem_buf, 1, &all);
        vk_full_barrier(cb);
        mr_vram = vram;
        static bool logged;
        if (vram && !logged) logged = true, LOG("[vk] the culling's mesh records: the GPU's copy is in video memory, %u KB (LARECOMP_CULL_RECORDS=0: in the ring)\n", MR_SIZE >> 10);
    }
    const VkBuffer to = mr_vram ? mr_vbuf : gmem_buf;
    const uint64_t at = mr_vram ? 0 : GM_OFF(sbufs(5)[1].addr);
    extern uint64_t rq_current_item(void);
    uint64_t game = st.sbuf[5][1].addr, own = sbufs(5)[1].addr, q = rq_current_item();
    static VkBufferCopy rg[1024];
    uint32_t n = 0;
    if (game != mr_addr || !atomic_load(&mr_gen) || atomic_load(&mr_lost)) {  // the whole of them: a new area, or too many changes
        if (!mr_q && !(mr_q = malloc(MR_Q * sizeof *mr_q))) FATAL("out of memory for the mesh records\n");
        static uint8_t *base[4];  // (the game's thread may still be reading the one before)
        static uint32_t gen;
        uint8_t **b = &base[++gen & 3];
        if (!*b && !(*b = malloc(MR_SIZE))) FATAL("out of memory for the mesh records\n");
        memcpy(*b, (const void *)(uintptr_t)game, MR_SIZE);
        memcpy(mr_cpu, *b, MR_SIZE);
        VkSpan sp = vk_transient_copy(*b, MR_SIZE, 16);
        rg[n++] = (VkBufferCopy){sp.off, at, MR_SIZE};
        rec_CmdCopyBuffer(cb, sp.buf, to, n, rg);
        atomic_store(&mr_tail, atomic_load(&mr_head));
        mr_base = *b, mr_addr = game;
        atomic_store(&mr_lost, false);
        atomic_store_explicit(&mr_gen, gen, memory_order_release);
        extern void (*rq_presubmit_hook)(uint64_t queued);
        rq_presubmit_hook = mr_scan;
        if (!stat_mr_starts++) LOG("[vk] the culling's mesh records: %llx+%u, the GPU's own copy at %llx (LARECOMP_MESH_RECORDS=0: in place)\n",
                                   (unsigned long long)game, MR_SIZE, (unsigned long long)own);
    } else {
        if (!q) mr_scan(0);  // (no render thread: this is the submission)
        uint32_t t = atomic_load_explicit(&mr_tail, memory_order_relaxed), h = atomic_load_explicit(&mr_head, memory_order_acquire);
        uint32_t gen = atomic_load(&mr_gen);
        static uint32_t val[MR_N][MR_REC / 4], mask[MR_N], recs[MR_N];  // (one record may have changed for several items: each word once, the last)
        uint32_t nrec = 0;
        for (; t != h; t++) {
            const MrChange *c = &mr_q[t & (MR_Q - 1)];
            if (q && c->after >= q) break;  // (a later item's)
            if (c->gen != gen) continue;
            if (!mask[c->rec] && c->mask) recs[nrec++] = c->rec;
            for (uint32_t w = 0; w < MR_REC / 4; w++) if (c->mask >> w & 1) val[c->rec][w] = c->w[w];
            mask[c->rec] |= c->mask;
        }
        atomic_store_explicit(&mr_tail, t, memory_order_release);
        if (!nrec) return;
        VkSpan sp = vk_transient((uint64_t)nrec * MR_REC, 16);
        for (uint32_t i = 0; i < nrec; i++) {
            uint32_t m = recs[i], bits = mask[m];
            memcpy((uint8_t *)sp.ptr + i * MR_REC, val[m], MR_REC);
            mask[m] = 0;
            for (uint32_t w = 0; w < MR_REC / 4;) {  // (only the words that changed: the others may be the GPU's)
                if (!(bits >> w & 1)) { w++; continue; }
                uint32_t e = w + 1;
                while (e < MR_REC / 4 && (bits >> e & 1)) e++;
                memcpy(mr_cpu + m * (MR_REC / 4) + w, val[m] + w, (e - w) * 4);
                if (n == 1024) rec_CmdCopyBuffer(cb, sp.buf, to, n, rg), n = 0;
                rg[n++] = (VkBufferCopy){sp.off + i * MR_REC + w * 4, at + m * MR_REC + w * 4, (e - w) * 4};
                w = e;
            }
        }
        stat_mr_recs += nrec;
        rec_CmdCopyBuffer(cb, sp.buf, to, n, rg);
    }
    vk_full_barrier(cb);
}
static void dispatch_compute_(uint32_t gx, uint32_t gy, uint32_t gz);
static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    dispatch_compute_(gx, gy, gz);
    args_trace("dispatch", st.program ? st.program->stages[5].code_addr : 0);
}
static void dispatch_compute_(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (pw_init() && st.program)
        for (int i = 0; i < 16; i++) {
            char w[96];
            snprintf(w, sizeof w, "compute %llx storage %d", (unsigned long long)st.program->stages[5].code_addr, i);
            pw_op(w, st.sbuf[5][i].addr, st.sbuf[5][i].size);
        }
    if (!st.program || !gx || !gy || !gz) return;
    CsProg *cp = compute_program(st.program);
    if (!cp || atomic_load(&cp->p.state) != 1) { SKIP_CS(!cp ? SK_NO_STAGES : atomic_load(&cp->p.state) == 2 ? SK_CS_FAILED : SK_CS_BUILDING); return; }
    uint64_t cs_hash = 0;
    if (g_gpuprof_frame || csw_state) cp = csw_choose(cp, &st.program->stages[5], &cs_hash);  // (#315: the compute sweep)
    {   // LARECOMP_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("LARECOMP_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) { SKIP_CS(SK_DEBUG_SKIP); return; }
    }
    if (g_debug_frame && g_fullcap) fullcap_dispatch(false, gx, gy, gz);
    if (cp->si->uses_gmem && ENV("LARECOMP_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    snap_apply(5, 0xFFFF);  // (overlap) every bound slot: the probe / copy decision per range, before gfast and the sets read the table
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    mr_cs = cp->records != 0;
    mr_apply(cb, cp->records && gwin_base + cp->records == sbufs(5)[1].addr);  // (Z-A's culling under the overlap: what the CPU changed in its mesh records)
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d%s", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem, cp->variant ? " (sweep variant)" : "");
    if (g_gpuprof_frame && gp_n) gp_cs[gp_n - 1] = cs_hash ? cs_hash : shader_stage_hash(&st.program->stages[5]);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    if (dl_on > 0) vk_checkpoint(cb, dl_n);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (ENV("LARECOMP_LOG_CS_TEX")) {  // (debug) each compute shader's textures, once
        static uint64_t seen[64];
        static int nseen;
        uint64_t code = st.program->stages[5].code_addr;
        bool have = false;
        for (int i = 0; i < nseen; i++) have |= seen[i] == code;
        if (!have && nseen < 64) {
            seen[nseen++] = code;
            for (int i = 0; i < cp->si->ntex; i++) {
                NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
                LOG("[cs-tex] %llx tex%d: %p %ux%u fmt %#x levels %u target %u addr %llx\n", (unsigned long long)code, i, (void *)t,
                    t ? t->width : 0, t ? t->height : 0, t ? t->format : 0, t ? t->levels : 0, t ? t->target : 0,
                    (unsigned long long)(t ? t->addr : 0));
            }
        }
    }
    gfast_stores = cp->si->uses_gmem_store;
    gfast_mask = gfast_slots(cp->si);
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL, NULL);
    if (!atomic_load_explicit(&cp->used, memory_order_relaxed)) first_use(&cp->used, cp->gh, 0x6373);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    if (gc_shift && cp->si->uses_gmem) gmem_chunk_bind(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, GMEM_CHUNK_SET(STAGE_COMPUTE), 1u << STAGE_COMPUTE);
    if (cp->wide && gy == 1 && gz == 1) cull_wide_dispatch(cb, cp, gx);
    else rec_CmdDispatch(cb, gx, gy, gz);
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) gfast_finish(cb);
    if (cp->si->uses_gmem_store) snap_merge_back(cb), vc_mark_sbufs(5);
    stat_dispatches++;
    subr_now.dispatches++, subr_now.cs = cp->code;
    if (g_debug_frame && g_fullcap) fullcap_dispatch(true, gx, gy, gz);  // (after: gfast's copy back included)
    ia_refresh(cb);  // (the instance counts it may have written, into the private records; under the overlap only)
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

// Texture handle slots of a stage bound in NVN depth/stencil mode STENCIL or with an unsigned integer format
// (ShaderKey.stencil_slots: usamplers), and with a signed integer format (*sint: isamplers). Maxwell's fetches give
// those formats' bits; a float sampler on them is invalid in Vulkan (VUID-vkCmdDraw-format-07753) - NVIDIA returned the
// bits anyway, other drivers needn't.
// Each entry's answer (0 neither, 1 usampler, 2 isampler) is kept per texture pool entry for one submitted command list
// (exec_gen: the game rewrites its pool between submissions, not within one): every draw went through all 32 slots of
// its stages, reading each bound texture's NvnTexture and backend - two cache misses a slot, 5.5 % of the render
// thread at 60 fps. LARECOMP_VK_NO_SLOT_MEMO=1: computed each time.
static uint32_t exec_gen;  // (backend_execute: one per submitted command list)
static int slot_kind(const NvnTexEntry *e) {
    if (!renderer_format_has_stencil(e->tex->format)) return vk_view_int_kind(e->tex, &e->view, e->has_view);
    return (e->has_view && (e->view.setmask & 16) ? e->view.ds_mode : e->tex->ds_mode) == 1;
}
// And only the slots bound since the last draw (tex_dirty) are looked at again: the masks of the others stand while the
// pool and the submission are the same.
static uint32_t tex_dirty[6];  // (exec_list, CMD_BIND_TEXTURES; a new submission looks at all of them)
static uint32_t stencil_slots(int stage, uint32_t *sint) {
    static struct { const NvnDescPool *pool; uint32_t gen, m, sint; } last[6];
    *sint = 0;
    if (!st.tpool) return 0;
    static int nomemo = -1;
    if (nomemo < 0) nomemo = ENV("LARECOMP_VK_NO_SLOT_MEMO") != NULL;
    static struct { const NvnDescPool *pool; uint32_t tic, gen; int kind; } memo[4096];
    __typeof__(last[0]) *l = &last[stage];
    if (nomemo || l->pool != st.tpool || l->gen != exec_gen) *l = (__typeof__(*l)){st.tpool, exec_gen, 0, 0}, tex_dirty[stage] = ~0u;
    uint32_t m = l->m & ~tex_dirty[stage], si = l->sint & ~tex_dirty[stage];
    for (uint32_t d = tex_dirty[stage]; d; d &= d - 1) {
        int s = __builtin_ctz(d);
        uint64_t h = st.tex[stage][s];
        uint32_t tic = h & 0xFFFFF;
        if (!h || tic >= (uint32_t)st.tpool->count) continue;
        int k;
        __typeof__(memo[0]) *c = &memo[tic & 4095];
        if (!nomemo && c->pool == st.tpool && c->tic == tic && c->gen == exec_gen) k = c->kind;
        else {
            NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
            k = e->tex ? slot_kind(e) : 0;
            *c = (__typeof__(*c)){st.tpool, tic, exec_gen, k};
        }
        if (k == 1) m |= 1u << s;
        if (k == 2) si |= 1u << s;
    }
    tex_dirty[stage] = 0;
    *sint = l->sint = si;
    return l->m = m;
}


// (investigation) the programs drawn with transform feedback on: their control sections to build/xfb_<vs code>.bin
static void xfb_note(void) {
    static uint64_t seen[64];
    static int nseen;
    if (!st.program || nseen >= 64) return;
    uint64_t vs = st.program->stages[0].code_addr;
    for (int i = 0; i < nseen; i++) if (seen[i] == vs) return;
    seen[nseen++] = vs;
    LOG("[xfb] program vs %llx fs %llx discard %d buffers %llx+%llx %llx+%llx %llx+%llx %llx+%llx\n", (unsigned long long)vs,
        (unsigned long long)st.program->stages[1].code_addr, raster_discard, (unsigned long long)xfb_addr[0],
        (unsigned long long)xfb_size[0], (unsigned long long)xfb_addr[1], (unsigned long long)xfb_size[1],
        (unsigned long long)xfb_addr[2], (unsigned long long)xfb_size[2], (unsigned long long)xfb_addr[3],
        (unsigned long long)xfb_size[3]);
    if (ENV("LARECOMP_DUMP_XFB") && st.program->stages[0].control) {
        char path[96];
        snprintf(path, sizeof path, "build/xfb_%llx.bin", (unsigned long long)vs);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(st.program->stages[0].control, 1, 0x800, f); fclose(f); }
    }
}

// The draw's state as a variant record (shader_prep.h; as renderer.m: both backends record the same lines)
static void rec_from_state(ShaderRec *r, bool flip_x, uint32_t mode) {
    memset(r, 0, sizeof *r);
    r->kind = 'G';
    r->vs = shader_stage_hash(&st.program->stages[0]);
    r->fs = shader_stage_hash(&st.program->stages[1]);
    r->fstencil = stencil_slots(1, &r->fsint);
    const uint32_t sampled = slots_sampled(r->fs);  // (known: a pipeline is asked for once its program is built)
    r->fstencil &= sampled, r->fsint &= sampled;
    r->flags = (nvn_window_origin() == 0 ? SR_FLIP_Y : 0) | (nvn_depth_mode() == 0 ? SR_DEPTH_MINUS_ONE : 0) | (flip_x ? SR_FLIP_X : 0);
    r->nattrib = (uint8_t)(st.nattrib < 16 ? st.nattrib : 16);
    memcpy(r->attrib, st.attrib, sizeof r->attrib[0] * r->nattrib);
    r->nstream = (uint8_t)(st.nstream < 16 ? st.nstream : 16);
    memcpy(r->stream, st.stream, sizeof r->stream[0] * r->nstream);
    r->ncolor = (uint8_t)(st.rt.ncolor < 8 ? st.rt.ncolor : 8);
    r->samples = 1;
    for (int i = 0; i < r->ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        r->color[i] = t->format;
        if (st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4)) r->cview[i] = st.rt.cview[i].format;
        if (t->samples > 1) r->samples = t->samples;
        r->channel_mask |= st.channel_mask & (0xFu << (i * 4));
        if (((st.color_state[0] >> i) & 1) && !rt_kind(t->format)) {
            r->blend_on |= (uint8_t)(1u << i);
            memcpy(r->blend[i], st.blend[i], 8);
        }
    }
    if (st.rt.depth) {
        r->depth = st.rt.depth->format;
        if (!r->ncolor && st.rt.depth->samples > 1) r->samples = st.rt.depth->samples;
    }
    r->a2c = st.ms[0xC] != 0;
    r->topo = shader_topo_class(mode);
    r->poly_fill = st.poly[2] != 1;
}

// LARECOMP_PREP_CHECK=1 (diagnostics): a pipeline the game builds although its shaders were prepared - logs the
// fields its key differs in from the closest prepared pipeline of the same shaders (and the draw's variant record)
static bool prep_check_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_PREP_CHECK") && atoi(getenv("LARECOMP_PREP_CHECK"));
    return v;
}

// Fields of two pipeline keys that differ: their number, and (out) "field: prepared / draw" for each
static int pk_diff(const PipeKey *a, const PipeKey *b, char *out, size_t n) {
    int d = 0;
    size_t o = 0;
    if (out && n) out[0] = 0;
#define PKD(cond, ...) do { if (cond) { d++; if (out && o < n) o += (size_t)snprintf(out + o, n - o, __VA_ARGS__); } } while (0)
    PKD(a->prog != b->prog, " program %p/%p (ready %d/%d);", (void *)a->prog, (void *)b->prog, a->prog ? (int)a->prog->state : -1,
        b->prog ? (int)b->prog->state : -1);
    PKD(a->ncolor != b->ncolor, " ncolor %u/%u;", a->ncolor, b->ncolor);
    for (int i = 0; i < 8; i++) PKD(a->color[i] != b->color[i], " color%d %d/%d;", i, a->color[i], b->color[i]);
    PKD(a->depth != b->depth, " depth %d/%d;", a->depth, b->depth);
    PKD(a->stencil != b->stencil, " stencil %d/%d;", a->stencil, b->stencil);
    PKD(a->samples != b->samples, " samples %u/%u;", a->samples, b->samples);
    PKD(a->attr_mask != b->attr_mask, " attr_mask %#x/%#x;", a->attr_mask, b->attr_mask);
    for (int i = 0; i < 32; i++) {
        PKD(a->attr_fmt[i] != b->attr_fmt[i], " attr%d fmt %u/%u;", i, a->attr_fmt[i], b->attr_fmt[i]);
        PKD(a->attr_off[i] != b->attr_off[i], " attr%d off %u/%u;", i, a->attr_off[i], b->attr_off[i]);
        PKD(a->attr_bind[i] != b->attr_bind[i], " attr%d bind %u/%u;", i, a->attr_bind[i], b->attr_bind[i]);
    }
    PKD(a->used_streams != b->used_streams, " streams %#x/%#x;", a->used_streams, b->used_streams);
    for (int s = 0; s < 17; s++) {
        PKD(a->stride[s] != b->stride[s], " stride%d %u/%u;", s, a->stride[s], b->stride[s]);
        PKD(a->divisor[s] != b->divisor[s], " divisor%d %u/%u;", s, a->divisor[s], b->divisor[s]);
    }
    for (int i = 0; i < 8; i++) {
        PKD(memcmp(a->blend[i], b->blend[i], 8), " blend%d differs;", i);
        PKD(a->write_mask[i] != b->write_mask[i], " write_mask%d %#x/%#x;", i, a->write_mask[i], b->write_mask[i]);
    }
    PKD(a->blend_on != b->blend_on, " blend_on %#x/%#x;", a->blend_on, b->blend_on);
    PKD(a->a2c != b->a2c, " a2c %u/%u;", a->a2c, b->a2c);
    PKD(a->topo_class != b->topo_class, " topo %u/%u;", a->topo_class, b->topo_class);
    PKD(a->poly_fill != b->poly_fill, " fill %u/%u;", a->poly_fill, b->poly_fill);
    if (!d && memcmp(a, b, sizeof *a)) {  // (no field differs: other bytes - padding)
        const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
        for (size_t i = 0; i < sizeof *a; i++) PKD(x[i] != y[i], " byte %zu %02x/%02x;", i, x[i], y[i]);
    }
#undef PKD
    return d;
}

static void prep_check(const PipeKey *k, uint64_t vh, uint64_t fh, const ShaderRec *rec) {
    char line[2048], diff[2048] = "";
    shader_rec_format(rec, line, sizeof line);
    int nprep = 0, best_d = 1 << 30, progs = 0;
    pthread_mutex_lock(&prep_lock);
    for (size_t i = 0; i < prep_progs_cap; i++) {
        Prog *q = prep_progs[i].obj;
        if (prep_progs[i].key && q && q->prep_vh == vh && q->prep_fh == fh) progs++;
    }
    const Pipe *best = NULL;
    for (size_t i = 0; i < prep_pipes_cap; i++) {
        const Pipe *p = prep_pipes[i].obj;
        if (!prep_pipes[i].key || !p || p->k.prog->prep_vh != vh || p->k.prog->prep_fh != fh) continue;
        nprep++;
        int d = pk_diff(&p->k, k, NULL, 0);
        if (d < best_d) best_d = d, best = p;
    }
    if (best) pk_diff(&best->k, k, diff, sizeof diff);
    pthread_mutex_unlock(&prep_lock);
    LOG("[prepcheck] %016llx %016llx: program %s (%d prepared with these shaders), %d prepared pipelines, closest "
        "differs (prepared/draw) in:%s\n[prepcheck]   draw: %s\n", (unsigned long long)vh, (unsigned long long)fh,
        k->prog->prep_vh ? "prepared" : "not prepared", progs, nprep, best ? diff : " (none)", line);
}

// ---- What the draws read in place ([vread]; LARECOMP_VK_READ_CHECK=0 off). The AMD device faults (#146 #147 #148
// #150 #151) read a page some 960-980 MB below the guest window import's start, where nothing of ours ever was. A
// vertex stream read in place starts at its binding plus (vertex offset, or first vertex) x stride: a negative offset
// large enough reads below the buffer - which AMD's driver faults on, and NVIDIA's may read quietly (other memory lies
// there). So each draw's in-place streams are kept (the last RD_N draws) and checked: a draw's own parameters at once,
// an indirect draw's - GPU-filled, read in place - from its guest block once its submission is done (the values the
// GPU used, unless later work wrote them again). Logged: the first 40. At a device fault, vk_read_explain (device.c)
// names the kept draws whose reads cover the address: in the import by its device address (LARECOMP_VK_GMEM_ADDR, on by
// default on AMD), in other buffers - the vertex cache's, copies - by theirs in the address binding report.
enum { RD_N = 8192, RD_STREAMS = 4 };
typedef struct { uint64_t buf, off, size; uint32_t stride; uint8_t stream, gmem; } RdStream;  // (gmem: in the guest window import)
typedef struct {
    uint64_t vs, fs, frame, seq, ind_pa;  // (seq: its submission; ind_pa: an indirect draw's guest parameters, else 0)
    int64_t vo;                           // the vertex offset (indexed) or first vertex it was recorded with
    uint32_t count;                       // indices / vertices
    uint8_t indexed, n;
    RdStream s[RD_STREAMS];               // (the per-vertex streams read in place: instance streams start at 0 or more)
} RdRec;
static RdRec rd_ring[RD_N];
static unsigned rd_n, rd_live;  // (rd_live: the next record the check reads)
static uint64_t rd_frame = ~0ull;
static int rd_logged;
static bool rd_enabled(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_VK_READ_CHECK") || atoi(ENV("LARECOMP_VK_READ_CHECK")) != 0;
    return on;
}
static int64_t rd_vo(const RdRec *r) {  // (an indirect draw's from its guest block now: guest = host memory)
    if (!r->ind_pa) return r->vo;
    const uint32_t *q = (const uint32_t *)(uintptr_t)r->ind_pa;
    return r->indexed ? (int64_t)(int32_t)q[3] : (int64_t)q[2];
}
static int64_t rd_lo(const RdRec *r, int i, int64_t vo) { return (int64_t)r->s[i].off + vo * (int64_t)r->s[i].stride; }
static void rd_log(const RdRec *r, int i, int64_t vo, const char *what, uint64_t base) {  // (base: the buffer's device address, 0 unknown)
    int64_t lo = rd_lo(r, i, vo);
    char va[64] = "";
    if (base) snprintf(va, sizeof va, ", device address %#llx", (unsigned long long)(base + (uint64_t)lo));
    LOG("[vread] %s: frame %llu %s%s draw (vs %llx fs %llx) stream %u: binding at %s+%llu KB, stride %u, %s %lld -> "
        "reads from %s%lld KB%s\n", what, (unsigned long long)r->frame, r->ind_pa ? "indirect " : "", r->indexed ? "indexed" : "",
        (unsigned long long)r->vs, (unsigned long long)r->fs, r->s[i].stream, r->s[i].gmem ? "the guest window import " : "its buffer ",
        (unsigned long long)(r->s[i].off >> 10), r->s[i].stride, r->indexed ? "vertex offset" : "first vertex", (long long)vo,
        lo < 0 ? "-" : "+", (long long)((lo < 0 ? -lo : lo) >> 10), va);
}
static void rd_check(const RdRec *r) {
    if (rd_logged >= 40) return;
    int64_t vo = rd_vo(r);
    for (int i = 0; i < r->n; i++)
        if (rd_lo(r, i, vo) < 0) {
            extern uint64_t g_gmem_va;
            rd_logged++;
            rd_log(r, i, vo, "below its buffer's start", r->s[i].gmem ? g_gmem_va : 0);
            return;
        }
}
// The indirect draws whose submissions are done since the last call: their GPU-filled parameters checked
static void rd_scan(void) {
    if (rd_n - rd_live > RD_N) rd_live = rd_n - RD_N;
    if (rd_live == rd_n) return;
    uint64_t done = vk_completed_seq();
    for (; rd_live != rd_n; rd_live++) {
        const RdRec *r = &rd_ring[rd_live & (RD_N - 1)];
        if (r->seq > done) break;
        if (r->ind_pa) rd_check(r);
    }
}
static void rd_add(const RdRec *r) {
    uint64_t f = renderer_present_count();
    if (f != rd_frame) rd_frame = f, rd_scan();  // (once a frame)
    RdRec *d = &rd_ring[rd_n++ & (RD_N - 1)];
    *d = *r;
    d->frame = f, d->seq = submit_seq + 1;
    if (!d->ind_pa) rd_check(d);
}
// At a device fault (device.c): the kept draws whose in-place reads cover addr - from their lowest read (offset 0 or
// the vertex offset) to the binding's end - else the nearest below it. Reads the ring without a lock: the render thread
// may still be writing a record (a diagnostic, as the device-lost trace).
void vk_read_explain(uint64_t addr) {
    extern uint64_t g_gmem_va, vk_ab_buffer_base(uint64_t handle);
    if (!rd_enabled()) return;
    enum { NB = 1024 };  // (the buffers' device addresses, each looked up once: the report has up to 139 k events)
    static uint64_t bh[NB], bb[NB];
    int nb = 0;
    unsigned n = rd_n < RD_N ? rd_n : RD_N, covers = 0, below = 0, unknown = 0;
    const RdRec *near = NULL;
    int near_i = 0;
    uint64_t near_d = ~0ull, near_base = 0;
    for (unsigned k = 0; k < n; k++) {
        const RdRec *r = &rd_ring[(rd_n - 1 - k) & (RD_N - 1)];
        int64_t vo = rd_vo(r);
        for (int i = 0; i < r->n; i++) {
            uint64_t base = r->s[i].gmem ? g_gmem_va : 0;
            if (!r->s[i].gmem) {
                int j = 0;
                while (j < nb && bh[j] != r->s[i].buf) j++;
                if (j == nb && nb < NB) bh[nb] = r->s[i].buf, bb[nb] = vk_ab_buffer_base(r->s[i].buf), nb++;
                base = j < nb ? bb[j] : 0;
            }
            int64_t lo = rd_lo(r, i, vo);
            if (lo < 0) below++;
            if (!base) { unknown++; continue; }
            uint64_t a = base + (uint64_t)lo, end = base + r->s[i].off + r->s[i].size + (vo > 0 ? (uint64_t)vo * r->s[i].stride : 0);
            if (addr >= a && addr < end) {
                if (covers++ < 8) rd_log(r, i, vo, "covers the fault", base);
            } else if (a > addr && a - addr < near_d) near_d = a - addr, near = r, near_i = i, near_base = base;
        }
    }
    LOG("[vread] the last %u draws: %u streams read the fault's address, %u read below their buffer's start, %u in buffers "
        "of unknown address\n", n, covers, below, unknown);
    if (!covers && near) rd_log(near, near_i, rd_vo(near), "nearest above the fault", near_base);
}

static void draw_(CmdRec *r, bool indexed);
static void gtao_before_lighting(Prog *pr);
static void contact_before_lighting(Prog *pr);
static bool lit_inputs(Prog *pr);
static Pipe *twin_pipe(Pipe *pp, Prog *twin);
static Prog *lit_twin(Prog *pr);
static Prog *sun_draw(Prog *pr);
static void sun_mark(Prog *pr);
static bool scene_jitter(float *u, float *v);
static void gtao_mark(NvnTexture *target);
static bool gtao_is_lighting(Prog *pr);
#define GTAO_LIGHTING 0xfe18220311c32b2eull

// The draw's depth / stencil test and rasterizer state as Vulkan values (draw_ sets them as dynamic state, or they go
// into the pipeline key: FixedState)
static void fixed_state(FixedState *f, bool flip_x, bool flip_y, bool native, VkPrimitiveTopology topo) {
    memset(f, 0, sizeof *f);
    static int nodt = -1;
    if (nodt < 0) nodt = ENV("LARECOMP_NO_DEPTH_TEST") != NULL;
    f->dt = st.ds[0] && !nodt && pass_depth;
    f->dw = f->dt && st.ds[1];
    VkCompareOp dop = f->dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). LARECOMP_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = ENV("LARECOMP_VK_EQUAL_TOL") != NULL;
    f->equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (f->equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    f->dop = (uint8_t)dop;
    f->sten = st.ds[3] && pass_stencil;
    uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
    for (int s = 0; s < 2; s++) {
        uint32_t o = s ? ops >> 12 : ops;
        if (!f->sten) { f->sop[s][0] = f->sop[s][1] = f->sop[s][2] = VK_STENCIL_OP_KEEP; f->sop[s][3] = VK_COMPARE_OP_ALWAYS; continue; }
        f->sop[s][0] = (uint8_t)stencil_op(o & 0xF), f->sop[s][1] = (uint8_t)stencil_op((o >> 8) & 0xF);
        f->sop[s][2] = (uint8_t)stencil_op((o >> 4) & 0xF), f->sop[s][3] = (uint8_t)compare_fn(s ? st.ds[4] >> 4 : st.ds[4] & 0xF);
    }
    uint8_t cull = flip_x ? 0 : st.poly[0];  // (mirror mode's composite: one full-screen quad, either winding)
    f->cull = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = ENV("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = ((st.poly[1] == 1) != flip_y) != (flipw != 0);
    f->ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    f->topo = (uint8_t)(native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
}

// A draw of a handful of vertices - a full-screen pass: post-processing, a menu's backdrop, the composite into the
// window image - whose shader or pipeline is still being built is waited for (a few ms, once) rather than skipped:
// skipping one of those left the whole frame black (Pokémon Z-A: a black flash as a menu opened or closed). Not an
// effect's (blended() / scene_quad(), below): it waits as a scene draw.
// Scene draws wait a little too: a pipeline already in the caches (cache/vk_pipelines.bin, the driver's, the SPIR-V
// one) is built in 1-2 ms, but skipping the draw took the object off the screen for a whole frame - every time a
// scene came into view, and at different places each run, as the builds' timing varies (trees, buildings, tables
// blinking or going black for a frame in a recorded play). Up to 4 ms a draw, 6 ms a frame
// (LARECOMP_VK_SCENE_WAIT_MS, 0: skip at once); past that it's skipped as before - shaders never built before (a
// moment's pop-in the first time instead of a hitch).
// One that isn't built within 2 s isn't waited for again (it was 2 s per frame: a black screen at 0.5 fps on a
// player's PC as a battle began), and the log says what the shader threads were doing. A full-screen draw runs its
// own build if it's still queued (run_queued_now): it waits for that build, not for every one queued before it.
static bool wait_scene(_Atomic int *state) {
    if (atomic_load(state) == 0) queued_job(state, false, NULL);  // (its build next: skipped for a frame or two, not until
                                                             // the whole queue is done; 2: failed, nothing queued)
    static double budget_ms = -1;
    if (budget_ms < 0) budget_ms = ENV("LARECOMP_VK_SCENE_WAIT_MS") ? atof(ENV("LARECOMP_VK_SCENE_WAIT_MS")) : 6;
    static uint64_t frame = ~0ull, spent_ns;
    uint64_t f = renderer_present_count();
    if (f != frame) frame = f, spent_ns = 0;
    uint64_t left = (uint64_t)(budget_ms * 1e6) > spent_ns ? (uint64_t)(budget_ms * 1e6) - spent_ns : 0;
    if (left > 4000000ull) left = 4000000ull;
    if (!left) return false;
    uint64_t t0 = SDL_GetTicksNS(), now = t0;
    while (atomic_load(state) == 0 && (now = SDL_GetTicksNS()) - t0 < left) SDL_DelayPrecise(100000);
    spent_ns += now - t0;
    stat_scene_wait_ns += now - t0;
    return atomic_load(state) == 1;
}
// Not a full-screen pass, though a handful of vertices: Z-A's move effects are such quads; waited for like a full-screen
// pass, each new one stopped the frame for its build, one after another (a battle: 200-1200 ms frames, the other
// builds' threads idle). Skipped, an effect is missing for a frame, never a black frame:
// - blended into every colour target: drawn over what is there (not with ONE / ZERO: that blend is a plain write);
// - a quad (4-6 vertices) tested against the scene's depth: in the world, behind what is in front of it (in a recorded
//   battle most of the wait: sparks, decals, masks; the full-screen ones are triangles of 3, or not depth tested).
static bool scene_quad(const CmdRec *r) {
    return r->x[2] > 3 && st.ds[0] && st.rt.depth && compare_fn(st.ds[2]) != VK_COMPARE_OP_ALWAYS;
}
static bool blended(void) {
    int n = 0;
    for (int i = 0; i < st.rt.ncolor; i++) {
        if (!st.rt.color[i]) continue;
        if (!((st.color_state[0] >> i) & 1) || rt_kind(st.rt.color[i]->format) ||
            blend_factor(st.blend[i][2]) == VK_BLEND_FACTOR_ZERO) return false;
        n++;
    }
    return n > 0;
}
static bool wait_built(_Atomic int *state, const CmdRec *r, bool indexed, bool pipe) {
    if (atomic_load(state) == 1) return true;
    static int wait_all = -1;  // LARECOMP_VK_WAIT_ALL_SMALL=1: every draw of up to 6 vertices waits, as before
    if (wait_all < 0) wait_all = ENV("LARECOMP_VK_WAIT_ALL_SMALL") != NULL;
    if (r->x[2] > 6 || (!wait_all && (blended() || scene_quad(r)))) return wait_scene(state);
    static _Atomic int *gave_up[64];
    static int ngave_up;
    for (int i = 0; i < ngave_up; i++) if (gave_up[i] == state) return false;
    uint64_t t0 = SDL_GetTicksNS();
    while (atomic_load(state) == 0 && SDL_GetTicksNS() - t0 < 2000000000ull)
        if (!run_queued_now(state)) SDL_Delay(1);  // (a program: its translation, then its compile)
    uint64_t now = SDL_GetTicksNS();
    static int n;  // (from 5 ms: the first 20 of any length were all at startup, under 2 ms)
    if (now - t0 >= 5000000ull && n++ < 60) {  // (what the draw is: which draws are worth a wait)
        const NvnTexture *t = st.rt.ncolor ? st.rt.color[0] : NULL;
        LOG("[vk] full-screen draw waited %.1f ms for its %s (%llu vertices x%u, blend %#x, depth test %d, %d targets "
            "%ux%u fmt %#x, viewport %.0fx%.0f, vs %llx fs %llx)\n", (now - t0) / 1e6, pipe ? "pipeline" : "shaders",
            (unsigned long long)r->x[2], (uint32_t)r->x[indexed ? 6 : 4], st.color_state[0], st.ds[0] && st.rt.depth,
            st.rt.ncolor, t ? t->width : 0, t ? t->height : 0, t ? t->format : 0, st.viewport[0][2], st.viewport[0][3],
            (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr);
    }
    if (atomic_load(state) == 0) {
        if (ngave_up < 64) gave_up[ngave_up++] = state;
        uint64_t tt = atomic_load(&translator_t0), longest = 0;
        int busy = 0;
        for (int i = 0; i < nworkers; i++) {
            uint64_t w = atomic_load(&worker_t0[i]);
            if (w) busy++, longest = now - w > longest ? now - w : longest;
        }
        LOG("[vk] full-screen draw (vs %llx fs %llx): its shader / pipeline isn't built after 2 s - not waited for again; "
            "translator %s %.1f s, %d of %d compile threads busy (longest %.1f s)\n",
            st.program ? (unsigned long long)st.program->stages[0].code_addr : 0ull,
            st.program ? (unsigned long long)st.program->stages[1].code_addr : 0ull, tt ? "busy for" : "idle",
            tt ? (now - tt) / 1e9 : 0.0, busy, nworkers, longest / 1e9);
    }
    return atomic_load(state) == 1;
}
static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    if (g_debug_frame && g_fullcap) fullcap_before();
    {   // LARECOMP_WATCH_ADDR=<frame>:<hex lo>:<hex hi> for Z-A (runtime/hle/warp.c arms it for LA only): from that
        // presented frame on, the host functions touching [lo, hi) are logged ("[watch]", runtime/dispatch.c)
        static long wat = -2;
        static unsigned long long wlo, whi;
        if (wat == -2) {
            wat = -1;
            const char *e = ENV("LARECOMP_WATCH_ADDR");
            if (e && sscanf(e, "%ld:%llx:%llx", &wat, &wlo, &whi) != 3) wat = -1;
        }
        if (wat >= 0 && (long)renderer_present_count() >= wat) {
            extern uint64_t g_watch_lo, g_watch_hi;
            extern void watch_arm(void);
            g_watch_lo = wlo, g_watch_hi = whi;
            watch_arm();
            LOG("[watch] armed %llx-%llx\n", wlo, whi);
            wat = -1;
        }
    }
    if (xfb_on) {
        xfb_note();
        // the transform feedback buffers are GPU-written: never served from the vertex cache's CPU-side copies (later
        // draws read them as vertex streams - Z-A's characters take their per-instance data from them; a stale copy
        // froze their animation and stretched their meshes)
        for (int b = 0; b < 4; b++) gw_note("transform feedback", xfb_addr[b], xfb_size[b], st.program ? st.program->stages[0].code_addr : 0);
        for (int b = 0; b < 4; b++)
            if (xfb_addr[b] >= gwin_base && xfb_size[b] && xfb_addr[b] - gwin_base < gwin_max)
                vc_mark_gpu(xfb_addr[b] - gwin_base, xfb_addr[b] - gwin_base + xfb_size[b]);
        if (xm_before && xm_clash()) xm_end_shared(xm_back_n);
        xm_draw = xm_prepare();
        if (!xm_draw && xm_back_n) xm_end_shared(xm_back_n);  // (this one writes to the heap itself)
        static int nlog;
        if (nlog++ < 24)
            LOG("[xfb] draw indexed %d mode %llu first %llx count %llu | buffers %llx+%llx %llx+%llx %llx+%llx\n", indexed,
                (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], (unsigned long long)xfb_addr[0],
                (unsigned long long)xfb_size[0], (unsigned long long)xfb_addr[1], (unsigned long long)xfb_size[1],
                (unsigned long long)xfb_addr[2], (unsigned long long)xfb_size[2]);
    }
    draw_(r, indexed);
    // (not after a draw without pixels: Z-A's characters are prepared by some 67 a frame, with the last frame's image still
    // bound. Each ended the pass and copied the whole image: 6.5 ms a frame at 4K)
    if ((g_vk.hdr || vk_fg_n() > 1) && !raster_discard && st.rt.color[0] && !st.color_state[0] && st.rt.color[0]->backend &&
        ((TexBackend *)st.rt.color[0]->backend)->presented)
        hdr_snapshot(st.rt.color[0]);  // (the game's picture in the image it shows, before the HUD over it)
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;
static bool fsr2_copy(Prog *pr);
// (a window not 16:9: the frame with a draw that fills it whole, and the frame whose world was drawn into the window -
// play, not a title or a load)
static uint64_t wide_frame = ~0ull, scene_frame = ~0ull;
static bool water_is_surface(Prog *pr);
static void water_before(void);
static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { SKIP(SK_NO_PROGRAM); return; }
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
    vkey.stencil_slots = stencil_slots(0, &vkey.sint_slots);
    fkey.stencil_slots = stencil_slots(1, &fkey.sint_slots);
    if (xfb_on && st.program->stages[0].control) {  // the program's transform feedback layout (its control section)
        const uint8_t *ctl = st.program->stages[0].control;
        for (int b = 0; b < 4; b++) {
            vkey.xfb_count[b] = (uint8_t)*(const uint32_t *)(ctl + 0x4DC + 0x80 * b);
            vkey.xfb_stride[b] = *(const uint16_t *)(ctl + 0x6DC + 2 * b);
        }
    }
    Prog *pr = get_program(st.program, &vkey, &fkey);
    if (!pr || !wait_built(&pr->state, r, indexed, false)) {
        SKIP(!pr ? SK_NO_STAGES : atomic_load(&pr->state) == 2 ? SK_PROG_FAILED : SK_PROG_BUILDING);
        return;
    }
    {   // Stretched-geometry guard: a vertex shader reading attributes past a one-attribute layout (position only) is
        // drawing with another draw's layout - its mesh spreads across the sky (Z-A: 36-byte vertices read as 12).
        // Skipped until the cause is found; LARECOMP_SKIP_BAD_LAYOUT=0 draws them.
        static int on = -1, fault = -1;
        if (on < 0) on = !ENV("LARECOMP_SKIP_BAD_LAYOUT") || atoi(ENV("LARECOMP_SKIP_BAD_LAYOUT")) != 0;
        // (test) LARECOMP_TEST_BAD_LAYOUT=<n>: every n-th draw of a mesh with interleaved vertices (stride >= 24) gets
        // the bug's layout (position only, stride 12) - the stretching on demand, to test this guard
        if (fault < 0) fault = ENV("LARECOMP_TEST_BAD_LAYOUT") ? atoi(ENV("LARECOMP_TEST_BAD_LAYOUT")) : 0;
        static uint64_t nfault;
        if (fault > 0 && st.nattrib > 1 && st.nstream && st.stream[0][0] >= 24 && (pr->vi->attr_mask & ~1u) &&
            (st.attrib[0] & 0xFF) == 0x22 && (st.attrib[0] >> 8 & 0x1F) == 0 && ++nfault % (uint64_t)fault == 0) {
            st.nattrib = 1;
            st.stream[0][0] = 12;
        }
        vs_hist_check(pr->vi->attr_mask, st.program->stages[0].code_addr);
        static int vcheck = -1;  // (debug) LARECOMP_VTXCHECK=1: an indexed draw whose layout reads past its vertex buffers
        if (vcheck < 0) vcheck = ENV("LARECOMP_VTXCHECK") ? atoi(ENV("LARECOMP_VTXCHECK")) : 0;
        if (vcheck && indexed && !g_ind_gpu && r->x[3] && r->x[2] && r->x[2] < (1u << 22)) {
            uint32_t it = (uint32_t)r->x[1], mx = 0;
            const void *ip = (const void *)(uintptr_t)r->x[3];
            for (uint64_t i = 0; i < r->x[2]; i++) {
                uint32_t v = it == 0 ? ((const uint8_t *)ip)[i] : it == 1 ? ((const uint16_t *)ip)[i] : ((const uint32_t *)ip)[i];
                if (v != (it == 0 ? 0xFFu : it == 1 ? 0xFFFFu : 0xFFFFFFFFu) && v > mx) mx = v;
            }
            int64_t verts = (int64_t)mx + 1 + (int64_t)(int32_t)r->x[4];
            for (int i = 0; i < st.nattrib && i < 16; i++) {
                if (!(pr->vi->attr_mask >> i & 1) || !(st.attrib[i] & 0xFF)) continue;
                uint32_t s = st.attrib[i] >> 8 & 0x1F, off = st.attrib[i] >> 13;
                if (s >= (uint32_t)st.nstream || !st.vbuf[s].size || st.stream[s][1]) continue;
                uint64_t stride = st.stream[s][0];
                if (stride && (uint64_t)(verts - 1) * stride + off + 4 > st.vbuf[s].size) {
                    static int nl;
                    if (nl++ < 40) {
                        LOG("[vtxcheck] vs %llx attrib %d: stream %u stride %llu offset %u x %lld vertices > buffer %llx+%llu (%.2f bytes per vertex there)\n",
                            (unsigned long long)st.program->stages[0].code_addr, i, s, (unsigned long long)stride, off, (long long)verts,
                            (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size, (double)st.vbuf[s].size / (double)verts);
                        for (unsigned k = vs_hist_n > 24 ? vs_hist_n - 24 : 0; k < vs_hist_n; k++) {
                            VsHist *h = &vs_hist[k & 31];
                            LOG("[vtxcheck]   %s n %u %llx %llx | %08x %08x %08x %08x (list depth %d)\n",
                                h->op == CMD_BIND_VERTEX_ATTRIB ? "attrib" : h->op == CMD_BIND_VERTEX_STREAM ? "stream" : h->op == CMD_BIND_VERTEX_BUFFERS ? "vbufs " : h->op == CMD_CALL ? "call  " : "prog  ",
                                h->n, (unsigned long long)h->a, (unsigned long long)h->b, h->w[0], h->w[1], h->w[2], h->w[3], h->depth);
                        }
                    }
                    break;
                }
            }
        }
        if (on && st.nattrib <= 1 && (pr->vi->attr_mask & ~1u)) {
            static uint64_t nskip;
            if (nskip++ < 20) LOG("[vtxstate] skipped draw: vs %llx reads attribs %#x, %d bound (vb0 %llx)\n",
                                  (unsigned long long)st.program->stages[0].code_addr, pr->vi->attr_mask, st.nattrib,
                                  (unsigned long long)st.vbuf[0].addr);
            SKIP(SK_HIDDEN);
            return;
        }
    }
    g_mirror_w = 0;
    {   // mirror mode (runtime/hle/mirror.c; as renderer.m): the scene's composite into the window image is mirrored
        extern bool mirror_draw(bool composite);
        extern bool mirror_scene_size(uint32_t sw, uint32_t sh, uint32_t w, uint32_t h);
        bool composite = false;
        if (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && !(st.color_state[0] & 1) &&
            r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height && pr->fi->ntex) {
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            composite = t0 && mirror_scene_size(t0->width, t0->height, st.rt.color[0]->width, st.rt.color[0]->height);
            extern void scene_size_log(bool composite, uint32_t sw, uint32_t sh, uint32_t w, uint32_t h);
            if (t0) scene_size_log(composite, t0->width, t0->height, st.rt.color[0]->width, st.rt.color[0]->height);
        }
        if (mirror_draw(composite)) {
            vkey.flip_x = fkey.flip_x = true;
            pr = get_program(st.program, &vkey, &fkey);
            if (!pr || atomic_load(&pr->state) != 1) { SKIP(!pr ? SK_NO_STAGES : atomic_load(&pr->state) == 2 ? SK_PROG_FAILED : SK_PROG_BUILDING); return; }
            g_mirror_w = (float)st.rt.color[0]->width;
        }
    }
    snap_apply(0, pr->vi->ssbo_read);  // (overlap) the storage slots the shaders read: a copy where the CPU rewrites the range
    snap_apply(1, pr->fi->ssbo_read);
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        // (kept with the program: hashed again at every change of shader, 1000 times a frame in a busy street, it was 5 %
        // of this thread)
        uint64_t fs = st.program->stages[1].code_addr, last_hash = 0;
        if (fs) {
            if (pr->bin_fs != fs) pr->bin_fs = fs, pr->bin_hash = hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200);
            last_hash = pr->bin_hash;
        }
        static uint64_t skip[16];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = ENV("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 16;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { SKIP(SK_DEBUG_SKIP); return; }
        extern bool pot_level_active(void);
        if (last_hash == 0xa2177dbb72197bd9ull && pot_level_active()) { SKIP(SK_HIDDEN); return; }
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) widescreen_scene_ubo((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size);
    }
    mv_note_draw(pr);
    // (FSR 2 resolved the frame in place of the game's copy; for DLSS Frame Generation alone it only takes the motion)
    if ((taa_kind() != TAA_GAME || vk_fg_wants_motion()) && fsr2_copy(pr)) {
        extern uint64_t renderer_exec_frame(void);
        wide_frame = scene_frame = renderer_exec_frame();
        return;
    }
    if (g_debug_frame) debug_draw(pr, r, indexed);
    if (ct_on()) ct_draw(pr, "draw");
    alias_draw_check();
    resolve_feedback(pr);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    if (st.rt.depth && stencil_writes()) for (int i = 0; i < 8; i++) if (snap_tex[i] == st.rt.depth) snap_sten[i] = false;
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    bool lighting = gtao_is_lighting(pr);
    bool lit_ours = false;  // (the lighting has something of ours to read)
    if (lighting) gtao_before_lighting(pr), contact_before_lighting(pr), lit_ours = lit_inputs(pr);  // (GTAO from the scene depth, before the lighting reads the G-buffer)
    Prog *const sun = lighting ? NULL : sun_draw(pr);  // (soft shadows: the sun shadow mask's own program with them)
    if (water_is_surface(pr)) water_before();  // (the depth and the lit image before the water: water_apply)
    if (xfb_on && xm_draw) xm_follow(pr->vi, indexed ? r->x[3] : 0, r->x[2] * 4);
    begin_pass();
    if (lighting) gtao_mark(st.rt.ncolor ? st.rt.color[0] : NULL);
    if (pass_deep) depth_layers_drawn();
    VkCommandBuffer cb = vk_cmd();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { SKIP(SK_TOPOLOGY); return; }

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    uint32_t rt_fmt[8] = {0};
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) rt_fmt[i] = st.rt.color[i] ? st.rt.color[i]->format : 0;
    const PipeIn in = {st.attrib, st.nattrib, (const uint32_t (*)[2])st.stream, st.nstream, rt_fmt, st.channel_mask,
                       st.color_state[0], (const uint8_t (*)[8])st.blend, st.ms[0xC] != 0, cls, st.poly[2] != 1};
    // the key's parts draw_ adds to pipe_key_fill's: the depth clamp (in depth-only passes - shadow maps: the casters past
    // the light's planes - and in passes without depth - the UI: its quads ask for it, and some lie outside the depth
    // range, the item-count window after using a candy stayed hidden; not in colour passes with depth: Vulkan's clamp
    // also turns off near clipping, and a big mesh with triangles behind the camera spread across the screen as huge
    // dark sheets; but in colour passes onto a square depth target - Pokémon Z-A's sun shadow maps, 1024x1024 x 3
    // cascades drawn with an 8-bit colour target beside: unclamped, the buildings past the nearest cascade's light planes
    // were clipped from it and their shadows cut off at a line that moved with the player, #43), primitive restart and
    // the depth / stencil state in the pipeline on Vulkan 1.2 drivers
    static int noclamp = -1, clamp_color = -1;  // LARECOMP_VK_NO_DEPTH_CLAMP=1: ignored; LARECOMP_VK_CLAMP_COLOR=1: in every pass
    if (noclamp < 0) noclamp = ENV("LARECOMP_VK_NO_DEPTH_CLAMP") != NULL, clamp_color = ENV("LARECOMP_VK_CLAMP_COLOR") != NULL;
    bool square_depth = st.rt.depth && st.rt.depth->width == st.rt.depth->height;
    uint8_t dclamp = st.depth_clamp && !noclamp && (!pass_ncolor || !pass_depth || square_depth || clamp_color);
    uint8_t restart = g_vkc.no_eds2 && st.prim_restart && native && (mode == 3 || mode == 5);  // (as SS_PRE below)
    FixedState fx;
    fixed_state(&fx, vkey.flip_x, vkey.flip_y, native, topo);
    bool memo_on = key_memo_on() && !g_vkc.no_eds1;  // (no extended dynamic state: the whole fixed state is in the key)
    if (memo_on && !pr->pmemo) pr->pmemo = calloc(1, sizeof *pr->pmemo);
    struct PipeMemo *pm = memo_on ? pr->pmemo : NULL;
    int nat = st.nattrib < 0 ? 0 : st.nattrib > 16 ? 16 : st.nattrib, nst = st.nstream < 0 ? 0 : st.nstream > 16 ? 16 : st.nstream;
    uint32_t npc = pass_ncolor < 8 ? pass_ncolor : 8;
    prof_key_draws++;
    PipeKey k;
    VtxLayout vl;  // the draw's vertex layout (on a memo hit: the memo's, made from the same inputs)
    Pipe *pp;
    if (pm && pm->pp && pm->gen == key_gen && pm->ncolor == pass_ncolor && pm->samples == pass_samples && pm->depth == pass_depth &&
        pm->stencil == pass_stencil && pm->nattrib == st.nattrib && pm->nstream == st.nstream && pm->channel_mask == in.channel_mask &&
        pm->blend_on == in.blend_on && pm->a2c == in.a2c && pm->cls == in.topo_class && pm->poly_fill == in.poly_fill &&
        pm->depth_clamp == dclamp && pm->restart == restart &&
        !memcmp(pm->color, pass_color, npc * sizeof pass_color[0]) && !memcmp(pm->rt_fmt, rt_fmt, sizeof rt_fmt) &&
        !memcmp(pm->attrib, st.attrib, (size_t)nat * 4) && !memcmp(pm->stream, st.stream, (size_t)nst * 8) &&
        !memcmp(pm->blend, st.blend, sizeof pm->blend)) {
        prof_pipe_memo++;
        pp = pm->pp;
        vl = pm->vl;  // (the key leaves the layout out with dynamic vertex input: kept with the memo)
    } else {
        pipe_key_fill(&k, pr, &in, pass_color, pass_ncolor, pass_depth, pass_stencil, pass_samples, &vl);
        k.depth_clamp = dclamp, k.restart = restart;
        if (g_vkc.no_eds1) k.fx = fx;
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
        if (!ph) ph = 1;
        KvEnt *pslot = kv_find(&pipe_kv, ph);
        pp = pslot->val;
        if (!pp) {
            if (shader_rec_recording()) {
                ShaderRec rec;
                rec_from_state(&rec, vkey.flip_x, mode);
                shader_rec_note(&rec);
                shader_seen_code(rec.vs, &st.program->stages[0]);  // (their code for the next start's preparation)
                shader_seen_code(rec.fs, &st.program->stages[1]);
            }
            pp = prep_pipes_n ? PREP_GET(prep_pipes, ph) : NULL;  // prepared before the game
            if (pp && memcmp(&pp->k, &k, sizeof k)) pp = NULL;
            if (!pp) {
                uint64_t vh = shader_stage_hash(&st.program->stages[0]), fh = shader_stage_hash(&st.program->stages[1]);
                shader_first_visit("pipeline", vh, fh, ph);
                if (prep_check_on()) {
                    ShaderRec rec;
                    rec_from_state(&rec, vkey.flip_x, mode);
                    prep_check(&k, vh, fh, &rec);
                }
                pp = calloc(1, sizeof *pp);
                pp->k = k;
                run_job(build_pipeline, pp, &pp->state);
            }
            kv_set(&pipe_kv, pslot, ph, pp);
        }
        if (pm) {
            pm->gen = key_gen; pm->ncolor = pass_ncolor; pm->samples = pass_samples; pm->depth = pass_depth; pm->stencil = pass_stencil;
            pm->nattrib = st.nattrib; pm->nstream = st.nstream; pm->channel_mask = in.channel_mask; pm->blend_on = in.blend_on;
            pm->a2c = in.a2c; pm->cls = in.topo_class; pm->poly_fill = in.poly_fill;
            pm->depth_clamp = dclamp; pm->restart = restart;
            memcpy(pm->color, pass_color, sizeof pm->color); memcpy(pm->rt_fmt, rt_fmt, sizeof pm->rt_fmt);
            memcpy(pm->attrib, st.attrib, sizeof pm->attrib); memcpy(pm->stream, st.stream, sizeof pm->stream);
            memcpy(pm->blend, st.blend, sizeof pm->blend);
            pm->pp = pp;
            pm->vl = vl;
        }
    }
    {   // a pipeline still building: the draw is skipped (as on Metal) - unless the recorder waits for it at the bind
        // (LARECOMP_VK_RECORDER_WAIT_PIPES=1, record.c: pipe_resolve), or it is about to be ready (wait_built: one in
        // the driver's cache, up to 4 ms); one that failed is always skipped
        int ps = atomic_load(&pp->state);
        if (ps == 2) { SKIP(SK_PIPE_FAILED); return; }
        if (ps != 1 && !rec_wait_pipes() && !wait_built(&pp->state, r, indexed, true)) { SKIP(SK_PIPE_BUILDING); return; }
    }
    Prog *const own_pr = pr;  // (the game's own, for planar_light: what the twin reads is the main view's, by its pixels)
    Pipe *const own_pp = pp;
    if (lit_ours) {  // (the lighting that reads them, once it is built - the game's own until then)
        Pipe *cp = twin_pipe(pp, lit_twin(pr));
        if (cp) pp = cp, pr = cp->k.prog;
    } else if (sun) {
        Pipe *cp = twin_pipe(pp, sun);
        if (cp) sun_mark(pr), pp = cp, pr = cp->k.prog;
    }
    ss_enabled();
    if (!atomic_load_explicit(&pp->used, memory_order_relaxed)) first_use(&pp->used, pp->k.prog->hash[0], pp->k.prog->hash[1]);
    if (ss_need(SS_PIPE, ss.pipe == pp)) { ss.pipe = pp; rec_CmdBindPipelineObj(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp); }
    if (g_vk.vids && ss_need(SS_VI, !memcmp(&ss.vi, &vl, sizeof vl))) { ss.vi = vl; set_vertex_input(cb, &vl); }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic; without extended dynamic state, the parts in the pipeline: fixed_state)
    VkBool32 dt = fx.dt, dw = fx.dw;
    if (ss_need(SS_DT, ss.dt == dt)) { ss.dt = dt; rec_CmdSetDepthTestEnable(cb, dt); }
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; rec_CmdSetDepthWriteEnable(cb, dw); }
    VkCompareOp dop = (VkCompareOp)fx.dop;
    bool equal_tol = fx.equal_tol;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; rec_CmdSetDepthCompareOp(cb, dop); }
    bool sten = fx.sten;
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; rec_CmdSetStencilTestEnable(cb, sten); }
    {  // (stencil off too: the pipelines take the op as dynamic state, so each command buffer must set it before its first draw)
        for (int f = 0; f < 2; f++) {
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {fx.sop[f][0], fx.sop[f][1], fx.sop[f][2], fx.sop[f][3], st.stencil_vmask[f] & 0xFF,
                             st.stencil_mask[f] & 0xFF, st.stencil_ref[f]};
            if (!sten) memcpy(v, (uint32_t[7]){VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0}, sizeof v);
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            rec_CmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            rec_CmdSetStencilCompareMask(cb, face, v[4]);
            rec_CmdSetStencilWriteMask(cb, face, v[5]);
            rec_CmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); rec_CmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer
    VkCullModeFlags cm = fx.cull;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; rec_CmdSetCullMode(cb, cm); }
    VkFrontFace ff = (VkFrontFace)fx.ff;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; rec_CmdSetFrontFace(cb, ff); }
    VkPrimitiveTopology tp = (VkPrimitiveTopology)fx.topo;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; rec_CmdSetPrimitiveTopology(cb, tp); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; rec_CmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = ENV("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; rec_CmdSetDepthBiasEnable(cb, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); rec_CmdSetDepthBias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    // The hooks below look for known textures (texpatch ids, TexBackend.tp > 0) among the fragment textures: one pass
    // finds the texture objects and whether any is known; the loops only run when one is (most draws have none).
    // LARECOMP_VK_NO_HOOK_PASS=1: every loop looks its textures up, as before.
    static int hook_pass = -1;
    if (hook_pass < 0) hook_pass = getenv("LARECOMP_VK_NO_HOOK_PASS") == NULL;
    NvnTexture *ftex[64];
    bool fknown = true;
    if (hook_pass) {
        fknown = false;
        for (int i = 0; i < pr->fi->ntex; i++) {
            ftex[i] = shader_texture_object(1, &pr->fi->tex[i]);
            const TexBackend *b = ftex[i] ? (const TexBackend *)ftex[i]->backend : NULL;
            if (b && b->tp > 0) fknown = true;
        }
        prof_hook_draws++;
        if (fknown) prof_hook_known++;
    }
#define FTEX(i) (hook_pass ? ftex[i] : shader_texture_object(1, &pr->fi->tex[i]))
    {   // the Items page's cursor brackets while the cursor is on the companion card (runtime/hle/pets.c)
        extern bool pets_hide_item_cursor(void);
        extern bool texpatch_is_item_cursor(int id);
        if (pets_hide_item_cursor() && fknown)
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = FTEX(i);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && texpatch_is_item_cursor(b->tp - 1)) { SKIP(SK_HIDDEN); return; }
            }
    }
    float tint[RECOLOUR_TINT_FLOATS] = {0};
    int recol[2] = {0, 0};  // Cosmetics recolour textures' classes (runtime/nvn/recolour.c)
    if (pr->fi->uses_tint) {
        for (int i = 0; i < pr->fi->ntex && fknown; i++) {
            NvnTexture *t = FTEX(i);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0) recolour_add(recol, recolour_class_of(b->tp - 1));
        }
        recolour_tint_draw(recol, tint);  // (the highlights below win)
        extern bool pot_tint(const float *m, float tint[8], uint64_t mesh);
        extern bool pot_glow_active(void);
        // (uniform buffer 2 = the model matrix, hardware cbuf 5 - only when the vertex shader reads it: a binding left
        // from an earlier draw is another object's matrix)
        if (((pr->vi->cbuf_mask >> 5) & 1) && st.ubuf[0][2].addr && st.ubuf[0][2].size >= 48 && pot_glow_active())
            pot_tint((const float *)(uintptr_t)st.ubuf[0][2].addr, tint, st.vbuf[0].addr);
        // the gold Escape Bottle (runtime/hle/escape.c): draws sampling the bottle's item icon / model map
        // and the HUD hearts (heart colour, Cosmetics tab)
        extern int texpatch_bottle_kind(int id);
        extern int texpatch_heart_kind(int id);
        extern void texpatch_heart_tint(int kind, float tint[8]);
        int bottle = 0, heart = 0;
        for (int i = 0; i < pr->fi->ntex && fknown; i++) {
            NvnTexture *t = FTEX(i);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0 && !bottle) bottle = texpatch_bottle_kind(b->tp - 1);
            if (b && b->tp > 0 && !heart) heart = texpatch_heart_kind(b->tp - 1);
        }
        if (heart) texpatch_heart_tint(heart, tint);
        if (bottle) {
            extern void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]);
            int u = bottle == 3 || bottle == 6 ? 3 : 0;  // (fairy / Piece of Power models: their bone matrices - souls.c, triforce.c)
            escape_bottle_tint(bottle, (const float *)(uintptr_t)st.ubuf[0][u].addr, (uint32_t)st.ubuf[0][u].size, tint);
        }
    }
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
    uint32_t dyn[2 * MAX_BIND], ndyn = 0;  // (set reuse: the sets' dynamic offsets, vertex then fragment)
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndyn);
    uint32_t nv_dyn = ndyn;  // (the vertex set's share of the offsets: planar_capture swaps that set)
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    tex_part = false;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2], fr[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh, fr);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
        tex_fr[1][i][0] = fr[0]; tex_fr[1][i][1] = fr[1];
        // the Hint Sheet (runtime/hle/hint_sheet.c): the dungeon map's icon in place of the first bottle's
        // (tp read after texture_info: its upload check may have identified the texture just now)
        NvnTexture *t = FTEX(i);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        extern int texpatch_bottle_kind(int id);
        if (b && b->tp > 0 && texpatch_bottle_kind(b->tp - 1) == 1) {
            extern bool hint_sheet_icon_draw(const float *ui, uint32_t ui_size);
            extern NvnTexture *texpatch_hint_icon(void);
            NvnTexture *ht;
            if (hint_sheet_icon_draw((const float *)(uintptr_t)st.ubuf[0][0].addr, (uint32_t)st.ubuf[0][0].size) &&
                (ht = texpatch_hint_icon())) {
                static NvnTextureView none;
                fii[i].imageView = vk_view(ht, &none, false, false, pr->fi->tex[i].type);
            }
        }
    }
#undef FTEX
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false, scaled0 = false;  // (scaled0: the first image is one the GPU drew at another size)
        for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
            if (tex_sc[1][i][0] == 1 && tex_sc[1][i][1] == 1) continue;
            // (an HD texture is bigger than the game's too, but it is no picture of the scene: a Pokemon's icon in the
            // message for a new one filled the window's shape, squeezed at 4:3)
            NvnTexture *t = hook_pass ? ftex[i] : shader_texture_object(1, &pr->fi->tex[i]);
            if (t && t->backend && ((TexBackend *)t->backend)->hd) continue;
            if (i == 0) scaled0 = true;
            if (tex_wh[1][i][0] == st.rt.color[0]->width && tex_wh[1][i][1] == st.rt.color[0]->height) reads_scene = true;
        }
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        // (a layout pane's bounds on the 16:9 screen, -1..1: runtime/hle/widescreen.c - partial, a smaller pane: boxed UI.
        // Link's Awakening asks only for full-screen quads.)
        extern bool widescreen_ui_pane_bounds(const float *u, uint64_t size, float lo[2], float hi[2]);
        extern bool widescreen_ui_bounds_partial(const float lo[2], const float hi[2]);
        float b_lo[2] = {0, 0}, b_hi[2] = {0, 0};
        bool pane = (!g_game_is_la || fullscreen_quad) &&
                    widescreen_ui_pane_bounds((const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, b_lo, b_hi);
        bool partial = pane && widescreen_ui_bounds_partial(b_lo, b_hi), za_pane = pane && !g_game_is_la;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad && !partial;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && scaled0) reads_scene = true;
        extern uint64_t renderer_exec_frame(void);  // (the frame being translated)
        uint64_t fr = renderer_exec_frame();
        if (reads_scene) wide_frame = fr;
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        // (Pokémon Z-A: its screen fade is a layout pane the size of the screen, 1920x1080, filled from a 16x16 white
        // texture - boxed, it left the sides unfaded through a load's fade-in in the ultrawide view,
        // runtime/hle/widescreen.c. A pane that big with an image of its own, a menu's pattern, stays in the box.)
        bool screen_pane = za_pane && fullscreen_quad && pr->fi->ntex == 1 && !partial;
        if (screen_pane && tex_wh[1][0][0] <= 64 && tex_wh[1][0][1] <= 64) fade_fill = true;
        // (and its menus' backdrop, the world blurred: such a pane with a screen-sized image the GPU drew - the blur, made
        // from the wide scene, so the whole wide view squeezed into 16:9. Boxed, the sides showed what the game draws
        // under it with a menu up, its scene at 16x8 pixels, stretched: big blocks, #254. It fills the window instead.)
        static uint64_t whole_frame = ~0ull;  // (a frame with a menu's backdrop or a screen's background: laid out whole)
        if (screen_pane && tex_wh[1][0][0] == st.rt.color[0]->width && tex_wh[1][0][1] == st.rt.color[0]->height) {
            NvnTexture *t = hook_pass ? ftex[0] : shader_texture_object(1, &pr->fi->tex[0]);
            if (t && t->backend && renderer_is_gpu_owned(t)) fade_fill = true, whole_frame = fr;
        }
        if (reads_scene) scene_frame = fr;
        extern bool widescreen_effect_fills(uint64_t fs_hash);  // (the red edge when the player is hurt)
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == fr) || widescreen_effect_fills(g_cur_fs_hash);
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
            // Pokémon Z-A: a background pane reaches the window's edges, not the 16:9 box's. Bounds in screen units
            // (the screen is -1..1, 2 wide): one 1.95-3.6 wide (about one to two screens: the title's shading, and its
            // big glows, whose bounds grow as they turn) running to or past an edge, or a plain one (no image, or a fill
            // of 64 pixels or less) at least 0.3 wide that ends exactly at the left or right edge (the loading screens'
            // band, a menu's side panel). Not the minimap's map (1.54 or 5.3 wide, run off the screen and clipped),
            // images ending at an edge (a menu's title), or small pieces near it (the party's arrow glow, -0.992).
            float a = fmaxf(b_lo[0], -1), b = fminf(b_hi[0], 1);  // (the pane's part on the 16:9 screen)
            float wide = b_hi[0] - b_lo[0];
            bool big = za_pane && wide >= 1.95f && wide <= 3.6f;
            bool plain = za_pane && (pr->fi->ntex == 0 || (tex_wh[1][0][0] <= 64 && tex_wh[1][0][1] <= 64)) && b - a >= 0.3f;
            bool at_l = (big && b_lo[0] <= -0.99f) || (plain && fabsf(b_lo[0] + 1) < 0.002f);
            bool at_r = (big && b_hi[0] >= 0.99f) || (plain && fabsf(b_hi[0] - 1) < 0.002f);
            // (the same up and down in a window taller than 16:9; y up)
            float s = fmaxf(b_lo[1], -1), t = fminf(b_hi[1], 1), high = b_hi[1] - b_lo[1];
            bool taller = pass_sx < pass_sy;
            bool tall = taller && big && high >= 1.95f;  // (the minimap's map is 2.7 or 9.4 high, but not that wide)
            bool flat = taller && za_pane && (pr->fi->ntex == 0 || (tex_wh[1][0][0] <= 64 && tex_wh[1][0][1] <= 64)) && t - s >= 0.3f;
            bool at_b = (tall && b_lo[1] <= -0.99f) || (flat && fabsf(b_lo[1] + 1) < 0.002f);
            bool at_t = (tall && b_hi[1] >= 0.99f) || (flat && fabsf(b_hi[1] - 1) < 0.002f);
            if (taller) at_l = at_r = false;
            if ((at_l || at_r) && b > a + 0.01f && vp[2] > 0) {
                // (a screen-wide one - not a panel at one edge, which play can show too - means a screen laid out whole)
                if (big || (at_l && at_r)) whole_frame = fr;
                // That side stretched out, its other edge (and the text and icons over it, other panes) where it was.
                float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
                float L = at_l ? 0 : vx + (a + 1) * 0.5f * vw, R = at_r ? (float)pw : vx + (b + 1) * 0.5f * vw;
                float nw = 2 * (R - L) / (b - a), nx = L - (a + 1) * 0.5f * nw;
                vp_sx = nw / vp[2], vp_ox = nx - vp[0] * vp_sx;
            } else if ((at_t || at_b) && t > s + 0.01f && vp[3] > 0) {  // (a taller window: up and down)
                if (tall || (at_t && at_b)) whole_frame = fr;
                float vy = vp[1] * vp_sy + vp_oy, vh = vp[3] * vp_sy;
                float T = at_t ? 0 : vy + (1 - t) * 0.5f * vh, B = at_b ? (float)ph : vy + (1 - s) * 0.5f * vh;
                float nh = 2 * (B - T) / (t - s), ny = T - (1 - t) * 0.5f * nh;
                vp_sy = nh / vp[3], vp_oy = ny - vp[1] * vp_sy;
            } else if (!g_game_is_la && g_settings.hud_width > 0 && g_settings.aspect != ASPECT_ORIGINAL &&
                       scene_frame == fr && whole_frame != fr) {
                // F1 > HUD position: over the world (not a frame laid out whole), a piece on the left / right side
                // (widescreen_ui_hud_side) moves out by that share of the extra width (vp_ox: half of it; a taller window: up and down), never
                // stretched: the minimap, the party, the battle panels reach the corners (and markers over the world there).
                extern int widescreen_ui_hud_side(const float *u, uint64_t size, bool pane, const float lo[2], const float hi[2], int axis, uint64_t frame);
                float side = widescreen_ui_hud_side((const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, za_pane, b_lo,
                                                    b_hi, taller, fr) * (float)g_settings.hud_width / 100.0f;
                if (taller) vp_oy -= side * vp_oy;
                else vp_ox += side * vp_ox;
            }
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        float vy = vp[1] * vp_sy + vp_oy;
        fsr2_frame_jitter();
        if ((fsr2_jx != 0 || fsr2_jy != 0) && fsr2_scene_pass())  // (FSR 2: the frame's sub-pixel offset)
            vx += fsr2_jx * vw / (float)fsr2_scene_w, vy += fsr2_jy * fabsf(vp[3] * vp_sy) / (float)fsr2_scene_h;
        else if (pv_pass() && pv_note() && (fsr2_jx != 0 || fsr2_jy != 0))  // (the clothing screen's character: its own pixels)
            vx += fsr2_jx * vw / (float)st.rt.color[0]->width, vy += fsr2_jy * fabsf(vp[3] * vp_sy) / (float)st.rt.color[0]->height;
        set_viewport(vx, vy, vw, vp[3] * vp_sy, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    // The lighting works out each pixel's place in the world from the depth, for the shadows and the lights: from where the
    // scene would be without the frame's jitter (as gtao_before_lighting's camera). Without this the shadows' edges stayed
    // put while the picture moved, so DLSS / FSR had nothing to smooth them with.
    float ju, jv;
    const Range cam0 = st.ubuf[1][2];
    if (lighting && cam0.addr && cam0.size >= 22 * 16 && scene_jitter(&ju, &jv)) {
        static float cam[64 * 4];
        uint64_t n = cam0.size < sizeof cam ? cam0.size : sizeof cam;
        memcpy(cam, (const void *)(uintptr_t)cam0.addr, n);
        for (int r = 0; r < 4; r++) cam[15 * 4 + r] -= 2 * ju * cam[12 * 4 + r] - 2 * jv * cam[13 * 4 + r];
        st.ubuf[1][2].addr = (uint64_t)(uintptr_t)cam, st.ubuf[1][2].size = n;
    }
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, dyn, &ndyn);
    st.ubuf[1][2] = cam0;
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, ndyn, ndyn ? dyn : NULL);
    if (gc_shift && (pr->vi->uses_gmem || pr->fi->uses_gmem))
        gmem_chunk_bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, GMEM_CHUNK_SET(STAGE_FRAGMENT),
                        (pr->vi->uses_gmem ? 1u << STAGE_VERTEX : 0) | (pr->fi->uses_gmem ? 1u << STAGE_FRAGMENT : 0));
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    {   // A count no draw has (ind_args_bad's limit, for the draws that don't pass through it): indices are copied by count, and
        // 550 M of them, indirect parameters holding other data, ended an Intel laptop's run with "out of memory for uploads
        // (2100 MB needed)" (Reddit, i3-1115G4, UHD). LARECOMP_TEST_HUGE_DRAW=<frame>: one such draw there
        static long test_at = -1;
        if (test_at < 0) test_at = ENV("LARECOMP_TEST_HUGE_DRAW") ? atol(ENV("LARECOMP_TEST_HUGE_DRAW")) : 0;
        if (test_at && indexed && (long)renderer_present_count() >= test_at) test_at = 0, count = 550502400;
        if (count > (1u << 22) && ib_guard_on()) {
            static int nlog;
            if (nlog++ < 20)
                LOG("[ibguard] frame %llu: skipped draw: count %u, %s\n", (unsigned long long)renderer_present_count(), count,
                    indexed ? "indexed" : "not indexed");
            stat_skipped_here();
            return;
        }
    }
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    bool ind_ok = !indexed && native;  // (g_ind_gpu: the parameters can be the GPU's - first index etc. as in Vulkan)
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            ind_ok = true;
            if (iaddr % isz == 0 && guest_direct(1, iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        rec_CmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    RdRec rd = {0};  // (the streams read in place: vk_read_explain above)
    for (int s = 0; s < 17; s++) {
        if (!(vl.used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_direct(0, v.addr, v.size, &dbuf, &doff)) {
                if (rd.n < RD_STREAMS && !vl.divisor[s] && vl.stride[s])
                    rd.s[rd.n++] = (RdStream){(uint64_t)(uintptr_t)dbuf, doff, v.size, vl.stride[s], (uint8_t)s, dbuf == gmem_buf};
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = vl.stride[s], need;
            if (!stride) need = 256;
            else if (vl.divisor[s] && g_ind_gpu) need = v.size ? v.size : 1u << 20;  // (instances only the GPU knows: all)
            // (Vulkan applies the first instance outside the divisor: instance i reads element base_inst + i / divisor -
            // the copy runs from the binding's start, so up to base_inst + inst covers it, the runs below included; it
            // was (base_inst + inst) / divisor: short when both are over 1 - found by gabrielsem16-bot, #39)
            else if (vl.divisor[s]) {
                need = ((uint64_t)base_inst + inst) * stride + 256;
                // (#39: how often the old size fell short - the AMD battle faults stopped with this fix in test-amd-3;
                // LARECOMP_VK_OLD_INSTANCE_COPY=1 brings the old size back, for that A/B)
                static int old_copy = -1;
                if (old_copy < 0) old_copy = ENV("LARECOMP_VK_OLD_INSTANCE_COPY") && atoi(ENV("LARECOMP_VK_OLD_INSTANCE_COPY"));
                uint64_t old = ((uint64_t)base_inst + inst + vl.divisor[s] - 1) / vl.divisor[s] * stride + 256;
                uint64_t reads = ((uint64_t)base_inst + (inst ? inst - 1 : 0) / vl.divisor[s] + 1) * stride;
                if (old < reads) {
                    static int nlog;
                    if (nlog++ < 20)
                        LOG("[vk] instance stream %d: the old copy (%llu bytes) was short of the %llu read - first instance %u, "
                            "%u instances, divisor %u, stride %llu (frame %llu)%s\n", s, (unsigned long long)old,
                            (unsigned long long)reads, base_inst, inst, vl.divisor[s], (unsigned long long)stride,
                            (unsigned long long)renderer_present_count(), old_copy ? " - kept short (test)" : "");
                }
                if (old_copy) need = old;
            }
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            {   // No stream is this big (the game's whole mesh pool is 245 MB): the size came from indirect parameters holding
                // other data. The draw is left out, as ind_args_bad does (LARECOMP_IB_GUARD=0: copied)
                enum { STREAM_COPY_MAX = 512 << 20 };
                if (need > STREAM_COPY_MAX && ib_guard_on()) {
                    static int nlog;
                    if (nlog++ < 20)
                        LOG("[ibguard] frame %llu: skipped draw: stream %d copy of %llu MB (%llx+%llx, stride %llu, divisor %u, "
                            "max index %u, first instance %u, %u instances)\n", (unsigned long long)renderer_present_count(), s,
                            (unsigned long long)(need >> 20), (unsigned long long)v.addr, (unsigned long long)v.size,
                            (unsigned long long)stride, vl.divisor[s], max_index, base_inst, inst);
                    stat_skipped_here();
                    return;
                }
            }
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else sp = guest_copy(v.addr, need ? need : 16);
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    // model matrix in vertex storage buffer 0, indexed by instance id): drawn as runs of instances, gold runs tinted
    // (as renderer.m; gl_InstanceIndex includes the base instance, so a run [b + k, b + k + n) draws exactly those).
    // Only for a vertex shader that reads storage buffer 0 (its binding stays from the last draw that set it).
    enum { MAX_RUNS = 64 };
    uint32_t run_at[MAX_RUNS], run_n[MAX_RUNS];
    bool run_gold[MAX_RUNS];
    int nruns = 0;
    if (pr->fi->uses_tint && (pr->vi->ssbo_read & 1) && st.sbuf[0][0].addr) {
        extern bool pot_glow_active(void);
        extern bool pot_instance_gold(const float *m);
        uint64_t recs = st.sbuf[0][0].size / 64;
        if (pot_glow_active() && (uint64_t)base_inst + inst <= recs) {
            const float *m = (const float *)(uintptr_t)st.sbuf[0][0].addr;
            for (uint32_t i = 0; i < inst; i++) {
                bool g = pot_instance_gold(m + (size_t)(base_inst + i) * 16);
                if (nruns && run_gold[nruns - 1] == g) { run_n[nruns - 1]++; continue; }
                if (nruns == MAX_RUNS) { nruns = 0; break; }  // (too fragmented: draw as is)
                run_at[nruns] = i; run_n[nruns] = 1; run_gold[nruns] = g; nruns++;
            }
            if (nruns == 1 && !run_gold[0]) nruns = 0;
        }
    }
    if (!nruns) { run_at[0] = 0; run_n[0] = inst; nruns = 1; run_gold[0] = false; }
    PlDrawCall pl_dc = {.kind = g_ind_gpu && ind_ok ? 2 : use_index ? 1 : 0, .indexed = indexed};  // (planar reflections)
    if (pl_dc.kind == 2) pl_dc.buf = g_ind_buf ? g_ind_buf : gmem_buf, pl_dc.off = g_ind_off, pl_dc.a = g_ind_stride;
    else if (pl_dc.kind == 1) pl_dc.a = icount, pl_dc.b = run_n[0], pl_dc.d = base_vertex, pl_dc.e = base_inst + run_at[0];
    else pl_dc.a = count, pl_dc.b = run_n[0], pl_dc.c = first, pl_dc.e = base_inst + run_at[0];
    if (nruns == 1 && !raster_discard && planar_on())  // (the G-buffer's draws, kept to be drawn again mirrored)
        planar_capture(pr, pp, vl.used_streams, sets, ndyn, dyn, nv_dyn, gc_shift && (pr->vi->uses_gmem || pr->fi->uses_gmem), &pl_dc);
    if (nruns == 1 && !raster_discard)  // (the characters' draws, kept to be drawn again into the motion vectors)
        objmv_capture(pr, pp, vl.used_streams, sets, ndyn, dyn, nv_dyn, gc_shift && (pr->vi->uses_gmem || pr->fi->uses_gmem), &pl_dc);
    for (int ri = 0; ri < nruns; ri++) {
        if (nruns > 1 || run_gold[0]) {  // this run's tint: a fragment set of its own
            float rtint[RECOLOUR_TINT_FLOATS] = {0};
            extern void pot_gold_tint(float tint[8]);
            if (run_gold[ri]) pot_gold_tint(rtint);
            else recolour_tint_draw(recol, rtint);
            uint32_t rdyn[MAX_BIND], nrdyn = 0;
            VkDescriptorSet rset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, rtint, 0, 0, 0, fii, rdyn, &nrdyn);
            rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &rset, nrdyn, nrdyn ? rdyn : NULL);
        }
        if (raster_discard) {  // (rasterizer discard: the vertex stage runs - transform feedback - and nothing is drawn)
            VkRect2D none = {{0, 0}, {0, 0}};
            rec_CmdSetScissor(cb, 0, 1, &none);
            ss.known &= ~SS_SC;
        }
        if (g_ind_gpu && ind_ok && nruns == 1) {  // (indirect: instance count etc. written by the GPU - culling)
            rec_CmdDrawIndirect(cb, g_ind_buf ? g_ind_buf : gmem_buf, g_ind_off, 1, g_ind_stride, indexed);
        } else if (!use_index) rec_CmdDraw(cb, count, run_n[ri], first, base_inst + run_at[ri]);
        else rec_CmdDrawIndexed(cb, icount, run_n[ri], 0, base_vertex, base_inst + run_at[ri]);
    }
    if (lighting && nruns == 1 && planar_on())  // (and the lighting, onto the mirrored G-buffer)
        planar_light(own_pr, own_pp, fii, vset, dyn, nv_dyn, rs0, tint, vl.used_streams, &pl_dc);
    if (rd.n && rd_enabled()) {
        bool ind = g_ind_gpu && ind_ok;
        rd.vs = st.program->stages[0].code_addr, rd.fs = st.program->stages[1].code_addr, rd.ind_pa = ind ? g_ind_pa : 0;
        rd.indexed = ind ? indexed : use_index;
        rd.vo = use_index ? base_vertex : first, rd.count = use_index ? icount : count;
        rd_add(&rd);
    }
    dl_note("draw vs %llx fs %llx%s xfb %d", (unsigned long long)st.program->stages[0].code_addr,
            (unsigned long long)st.program->stages[1].code_addr, g_ind_gpu && ind_ok ? " indirect" : "", xfb_on);
    if (g_ind_gpu && ind_ok && dl_on > 0) {
        dl_args[(dl_n - 1) & (DL_N - 1)] = g_ind_pa;  // (the guest block, also when a private record is drawn: ia_claim)
        memcpy(dl_snap[(dl_n - 1) & (DL_N - 1)], (const void *)(uintptr_t)g_ind_pa, 20);
    }
    if (dl_on > 0) vk_checkpoint(cb, dl_n);
    if (g_debug_frame) {  // the probe (above)
        static int init;
        if (!init++ && ENV("LARECOMP_PROBE")) sscanf(ENV("LARECOMP_PROBE"), "%d,%d", &g_probe_x, &g_probe_y);
        static uint64_t last_frame = ~0ull;
        static void *seen_tb[32];
        static uint64_t seen_hash[32];
        static int nseen, ndraw, nshot;
        if (renderer_present_count() != last_frame) last_frame = renderer_present_count(), nseen = 0, ndraw = 0, nshot = 0;
        ndraw++;
        bool any = false;
        for (int ci = 0; g_probe_x >= 0 && ci < st.rt.ncolor; ci++) {
            TexBackend *tb = st.rt.color[ci] ? (TexBackend *)st.rt.color[ci]->backend : NULL;
            if (!tb || !tb->image || tb->width < 1280 || (tb->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) continue;
            int px = (int)((uint64_t)tb->width * g_probe_x / 1000) - 32, py = (int)((uint64_t)tb->height * g_probe_y / 1000) - 32;
            if (px < 0) px = 0;
            if (py < 0) py = 0;
            if (px + 64 > (int)tb->width) px = (int)tb->width - 64;
            if (py + 64 > (int)tb->height) py = (int)tb->height - 64;
            if (!any) { probe_busy = true; vk_end_pass(); any = true; }
            VkSpan out = vk_readback(64 * 64 * 16);
            memset(out.ptr, 0, 64 * 64 * 16);
            VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageOffset = {px, py, 0}, .imageExtent = {64, 64, 1}};
            VkCommandBuffer pcb = vk_cmd();
            vk_full_barrier(pcb);
            vkCmdCopyImageToBuffer(pcb, tb->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
            renderer_flush();
            uint64_t h = 1469598103934665603ull;
            const uint8_t *q = out.ptr;
            for (int i = 0; i < 64 * 64 * 16; i++) h = (h ^ q[i]) * 1099511628211ull;
            int sk = 0;
            while (sk < nseen && seen_tb[sk] != tb) sk++;
            if (sk == nseen && nseen < 32) seen_tb[nseen] = tb, seen_hash[nseen] = 0, nseen++;
            if (sk < 32 && seen_hash[sk] != h) {
                char path[128];
                snprintf(path, sizeof path, "build/probe_%llu_%02d.png", (unsigned long long)last_frame, nshot);
                LOG("[probe] %s: draw %d target %d %ux%u fmt %d: vs %llx fs %llx %s count %llu inst %u%s | vbuf0 %llx size %llu "
                    "stride %u\n", path, ndraw, ci, tb->width, tb->height, tb->format,
                    (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
                    indexed ? "indexed" : "arrays", (unsigned long long)r->x[2], inst, g_ind_gpu && ind_ok ? " (GPU parameters)" : "",
                    (unsigned long long)st.vbuf[0].addr, (unsigned long long)st.vbuf[0].size, k.stride[0]);
                if (nshot < 80) { renderer_save_texture_tex(tb, path); nshot++; }
                seen_hash[sk] = h;
            }
        }
        if (any) { probe_busy = false; begin_pass(); }  // (the pass goes on)
        static int fc_init;
        if (!fc_init++ && ENV("LARECOMP_FULLCAP")) g_fullcap = 1;
        if (g_fullcap) fullcap_draw(pr, r, indexed, inst, ndraw, g_ind_gpu && ind_ok);
    }
    stat_draws++;
    cum_draws++;
    subr_now.draws++, subr_now.vs = pr->hash[0], subr_now.fs = pr->hash[1];
    prr_note(pr->hash[0], pr->hash[1]);
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
        // LARECOMP_GPUPROF_EACH=<fragment shader hash>: a row for every draw of the passes that start with it
        static uint64_t each = 1;
        static int each_pass = -1;
        if (each == 1) each = ENV("LARECOMP_GPUPROF_EACH") ? strtoull(ENV("LARECOMP_GPUPROF_EACH"), NULL, 16) : 0;
        if (each && g_cur_fs_hash == each && strncmp(gp_label[gp_n - 1], "pass", 4) == 0) each_pass = 1;
        else if (strncmp(gp_label[gp_n - 1], "  ", 2)) each_pass = 0;
        if (each && each_pass == 1) {
            const uint32_t *a = g_ind_gpu && ind_ok ? (const uint32_t *)(uintptr_t)g_ind_pa : NULL;
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, " vs %llx fs %llx %s n %u x %u", (unsigned long long)st.program->stages[0].code_addr,
                     (unsigned long long)st.program->stages[1].code_addr, a ? "ind" : "dir", a ? a[0] : use_index ? icount : count, a ? a[1] : (uint32_t)inst);
            gp_mark(cb, "  ");
        }
    }
}

static void fc_grid(TexBackend *tb, VkImageAspectFlags aspect, uint8_t *out);
static uint8_t fc_bc[FC_GW * FC_GH * 16], fc_bd[FC_GW * FC_GH * 16];  // (the grids just before the draw: ZAFC3)
static void fullcap_before(void) {
    TexBackend *ct = st.rt.ncolor && st.rt.color[0] ? (TexBackend *)st.rt.color[0]->backend : NULL;
    TexBackend *dt = st.rt.depth ? (TexBackend *)st.rt.depth->backend : NULL;
    probe_busy = true;
    vk_end_pass();
    fc_grid(ct, VK_IMAGE_ASPECT_COLOR_BIT, fc_bc);
    fc_grid(dt, VK_IMAGE_ASPECT_DEPTH_BIT, fc_bd);
    probe_busy = false;
    begin_pass();
}
static void fc_grid(TexBackend *tb, VkImageAspectFlags aspect, uint8_t *out) {  // the raw texels of the grid
    memset(out, 0, FC_GW * FC_GH * 16);
    if (!tb || !tb->image || tb->samples > 1 || !(tb->aspect & aspect)) return;
    VkSpan rb = vk_readback(FC_GW * FC_GH * 16);
    VkBufferImageCopy c[FC_GW * FC_GH];
    for (int y = 0; y < FC_GH; y++)
        for (int x = 0; x < FC_GW; x++) {
            int i = y * FC_GW + x;
            c[i] = (VkBufferImageCopy){.bufferOffset = rb.off + (VkDeviceSize)i * 16,
                                       .imageSubresource = {aspect, 0, 0, 1},
                                       .imageOffset = {(int32_t)((2 * x + 1) * tb->width / (2 * FC_GW)), (int32_t)((2 * y + 1) * tb->height / (2 * FC_GH)), 0},
                                       .imageExtent = {1, 1, 1}};
        }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vkCmdCopyImageToBuffer(cb, tb->image, VK_IMAGE_LAYOUT_GENERAL, rb.buf, FC_GW * FC_GH, c);
    renderer_flush();
    memcpy(out, rb.ptr, FC_GW * FC_GH * 16);
}
static uint64_t fc_seen[16384][3];  // (addr, len, hash) of the blocks written in this capture (open addressing)
static void fc_reset(void) { memset(fc_seen, 0, sizeof fc_seen); }
static bool fc_once(uint64_t addr, uint64_t len, uint64_t h) {  // true the first time
    uint64_t i = (addr ^ (h * 0x9E3779B97F4A7C15ull)) & 16383;
    for (int k = 0; k < 64; k++, i = (i + 1) & 16383) {
        if (!fc_seen[i][0]) { fc_seen[i][0] = addr, fc_seen[i][1] = len, fc_seen[i][2] = h; return true; }
        if (fc_seen[i][0] == addr && fc_seen[i][1] == len && fc_seen[i][2] == h) return false;
    }
    return true;
}
static void fc_blob_mem(FILE *f, uint32_t kind, uint32_t slot, uint64_t addr, uint64_t size, const void *data, uint64_t cap, uint32_t *n) {
    if (!addr || !size || !data) return;
    uint32_t len = (uint32_t)(size < cap ? size : cap);
    uint64_t h = 1469598103934665603ull ^ len;  // (every byte: a sampled hash took different vertex layouts for one)
    const uint8_t *p = data;
    uint32_t i = 0;
    for (; i + 8 <= len; i += 8) { uint64_t w; memcpy(&w, p + i, 8); h = (h ^ w) * 0x100000001B3ull; h ^= h >> 29; }
    for (; i < len; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    h ^= (uint64_t)kind << 56;
    uint32_t wl = fc_once(addr, len, h) ? len : 0xFFFFFFFFu;
    fwrite(&kind, 4, 1, f), fwrite(&slot, 4, 1, f), fwrite(&addr, 8, 1, f), fwrite(&size, 8, 1, f), fwrite(&wl, 4, 1, f);
    fwrite(&h, 8, 1, f);  // (ZAFC2: a repeat names its block by kind, address and this)
    if (wl != 0xFFFFFFFFu) fwrite(data, 1, len, f);
    (*n)++;
}
static void fc_blob(FILE *f, uint32_t kind, uint32_t slot, uint64_t addr, uint64_t size, uint64_t cap, uint32_t *n) {
    fc_blob_mem(f, kind, slot, addr, size, (const void *)(uintptr_t)addr, cap, n);
}
typedef struct { uint32_t index, slot, tic, format; uint64_t handle, object, addr; uint32_t width, height, levels, pad; } FcTex;
static void fc_textures(FILE *f, uint32_t kind, int stage, ShaderInfo *si, uint32_t *n) {
    if (!si || !si->ntex) return;
    FcTex t[64];
    int k = 0;
    for (int i = 0; i < si->ntex && i < 64; i++) {
        int slot = ((int)si->tex[i].handle_offset - 0x20) / 8;
        uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
        NvnTexture *o = shader_texture_object(stage, &si->tex[i]);
        t[k++] = (FcTex){(uint32_t)i, (uint32_t)slot, (uint32_t)(h & 0xFFFFF), o ? o->format : 0, h, (uint64_t)(uintptr_t)o,
                         o ? o->addr : 0, o ? o->width : 0, o ? o->height : 0, o ? o->levels : 0, 0};
    }
    uint32_t slot = 0, len = (uint32_t)(k * sizeof *t);
    uint64_t addr = 0, size = len;
    fwrite(&kind, 4, 1, f), fwrite(&slot, 4, 1, f), fwrite(&addr, 8, 1, f), fwrite(&size, 8, 1, f), fwrite(&len, 4, 1, f);
    fwrite(t, 1, len, f);
    (*n)++;
}
static FILE *fc_open(void) {  // this frame's capture file (draws and dispatches)
    static FILE *f;
    static uint64_t frame = ~0ull;
    if (renderer_present_count() != frame) {
        if (f) fclose(f);
        frame = renderer_present_count();
        char path[64];
        snprintf(path, sizeof path, "build/fullcap_%llu.bin", (unsigned long long)frame);
        f = fopen(path, "wb");
        if (!f) return NULL;
        fwrite("ZAFC3\0\0\0", 1, 8, f);
        fc_reset();
        fwrite(&frame, 8, 1, f);
        LOG("[fullcap] frame %llu: recording every draw and dispatch to %s\n", (unsigned long long)frame, path);
    }
    return f;
}
// A dispatch, as two records around it: 'DISB' (before: its constant buffers, kind 22 per slot, and storage buffers,
// kind 20) and 'DISA' (after, once it ran: the storage buffers again, kind 21). Header: u32 magic, u32 bytes after,
// u64 shader code address, u32 groups x y z, u32 block count, then blocks as in a draw record.
static void fullcap_dispatch(bool after, uint32_t gx, uint32_t gy, uint32_t gz) {
    FILE *f = fc_open();
    if (!f || !st.program) return;
    probe_busy = true;
    vk_end_pass();
    renderer_flush();  // (the GPU work so far, this dispatch included when after: done, its writes in memory)
    probe_busy = false;
    long at = ftell(f);
    uint32_t head[2] = {after ? 0x41534944u /* 'DISA' */ : 0x42534944u /* 'DISB' */, 0};
    fwrite(head, 4, 2, f);
    uint64_t code = st.program->stages[5].code_addr;
    uint32_t g[3] = {gx, gy, gz};
    fwrite(&code, 8, 1, f), fwrite(g, 4, 3, f);
    long nat = ftell(f);
    uint32_t nb = 0;
    fwrite(&nb, 4, 1, f);
    if (!after)
        for (int i = 0; i < 18; i++) fc_blob(f, 22, i, st.ubuf[5][i].addr, st.ubuf[5][i].size, 65536, &nb);
    for (int i = 0; i < 16; i++) fc_blob(f, after ? 21 : 20, i, st.sbuf[5][i].addr, st.sbuf[5][i].size, 8u << 20, &nb);
    long end = ftell(f);
    fseek(f, nat, SEEK_SET), fwrite(&nb, 4, 1, f);
    head[1] = (uint32_t)(end - at - 8);
    fseek(f, at, SEEK_SET), fwrite(head, 4, 2, f);
    fseek(f, end, SEEK_SET);
    fflush(f);
}
static void fullcap_draw(Prog *pr, CmdRec *r, bool indexed, uint32_t inst, int ndraw, bool gpu_params) {
    FILE *f = fc_open();
    if (!f) return;
    TexBackend *ct = st.rt.ncolor && st.rt.color[0] ? (TexBackend *)st.rt.color[0]->backend : NULL;
    TexBackend *dt = st.rt.depth ? (TexBackend *)st.rt.depth->backend : NULL;
    static uint8_t cg[FC_GW * FC_GH * 16], dg[FC_GW * FC_GH * 16];
    probe_busy = true;
    vk_end_pass();
    fc_grid(ct, VK_IMAGE_ASPECT_COLOR_BIT, cg);
    fc_grid(dt, VK_IMAGE_ASPECT_DEPTH_BIT, dg);
    probe_busy = false;
    begin_pass();
    long at = ftell(f);
    uint32_t head[2] = {0x57415244u /* 'DRAW' */, 0};
    fwrite(head, 4, 2, f);
    uint32_t u32[2] = {(uint32_t)ndraw, (uint32_t)debug_pass_no};
    fwrite(u32, 4, 2, f);
    uint64_t vs = st.program->stages[0].code_addr, fs = st.program->stages[1].code_addr;
    fwrite(&vs, 8, 1, f), fwrite(&fs, 8, 1, f);
    uint32_t ix = indexed, mode = (uint32_t)r->x[0];
    uint64_t count = r->x[2];
    fwrite(&ix, 4, 1, f), fwrite(&mode, 4, 1, f), fwrite(&count, 8, 1, f);
    uint32_t more[6] = {inst, gpu_params, ct ? (uint32_t)ct->format : 0, dt ? (uint32_t)dt->format : 0, FC_GW, FC_GH};
    fwrite(more, 4, 6, f);
    fwrite(cg, 1, sizeof cg, f), fwrite(dg, 1, sizeof dg, f);
    fwrite(fc_bc, 1, sizeof fc_bc, f), fwrite(fc_bd, 1, sizeof fc_bd, f);  // (ZAFC3: before the draw)
    long nat = ftell(f);
    uint32_t nb = 0;
    fwrite(&nb, 4, 1, f);
    for (int c = 3; c < 18; c++) {
        if ((pr->vi->cbuf_mask >> c) & 1) fc_blob(f, 1, c, st.ubuf[0][c - 3].addr, st.ubuf[0][c - 3].size, 65536, &nb);
        if ((pr->fi->cbuf_mask >> c) & 1) fc_blob(f, 2, c, st.ubuf[1][c - 3].addr, st.ubuf[1][c - 3].size, 65536, &nb);
    }
    for (int i = 0; i < 16; i++) {
        fc_blob(f, 3, i, st.sbuf[0][i].addr, st.sbuf[0][i].size, 1 << 20, &nb);
        fc_blob(f, 4, i, st.sbuf[1][i].addr, st.sbuf[1][i].size, 1 << 20, &nb);
    }
    for (int i = 0; i < st.nstream && i < 16; i++) fc_blob(f, 5, i, st.vbuf[i].addr, st.vbuf[i].size, 1 << 20, &nb);
    if (indexed && r->x[3]) {  // the indices it drew (count of them, the type's size)
        uint32_t itype = (uint32_t)r->x[1], isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
        fc_blob(f, 8, itype, r->x[3], r->x[2] * isz, 1 << 20, &nb);
    }
    for (int sg = 0; sg < 2; sg++) {  // the program: GLSL as translated, and the game's own code (offline retranslation)
        ShaderInfo *si = sg ? pr->fi : pr->vi;
        uint64_t code = pr->code[sg];
        if (si && si->msl) fc_blob_mem(f, 9 + sg, sg, code ? code : 1, strlen(si->msl), si->msl, 1 << 20, &nb);
        if (code && pr->cmax[sg]) fc_blob(f, 11 + sg, sg, code, pr->cmax[sg] < (1 << 20) ? pr->cmax[sg] : (1 << 20), 1 << 20, &nb);
    }
    fc_textures(f, 6, 0, pr->vi, &nb);
    fc_textures(f, 7, 1, pr->fi, &nb);
    {   // the vertex layout: attributes (format, stream, offset), streams (stride, divisor)
        uint32_t lay[1 + 16 + 1 + 32] = {(uint32_t)st.nattrib};
        memcpy(&lay[1], st.attrib, 64);
        lay[17] = (uint32_t)st.nstream;
        memcpy(&lay[18], st.stream, 128);
        fc_blob_mem(f, 14, 0, 2, sizeof lay, lay, sizeof lay, &nb);
    }
    for (int sg = 0; sg < 2; sg++) {  // c1: the compiler's constants (branch tables), after the shader code
        NvnShaderStage *ss = &st.program->stages[sg];
        if (ss->code_addr && ss->const_size) fc_blob(f, 15 + sg, sg, ss->code_addr + ss->const_offset, ss->const_size, 65536, &nb);
    }
    if (gpu_params) {  // the parameters as the GPU left them (the GPU work before this draw is done: fc_grid waited)
        const uint32_t *p = (const uint32_t *)(uintptr_t)(gwin_base + gmem_lo + g_ind_off);
        fc_blob_mem(f, 13, 0, gwin_base + gmem_lo + g_ind_off, 20, p, 20, &nb);
        if (indexed && r->x[3]) {  // and the indices those say (count p[0] from first p[2])
            uint32_t itype = (uint32_t)r->x[1], isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
            fc_blob(f, 8, 100 + itype, r->x[3] + (uint64_t)p[2] * isz, (uint64_t)p[0] * isz, 1 << 20, &nb);
        }
    }
    long end = ftell(f);
    fseek(f, nat, SEEK_SET), fwrite(&nb, 4, 1, f);
    head[1] = (uint32_t)(end - at - 8);
    fseek(f, at, SEEK_SET), fwrite(head, 4, 2, f);
    fseek(f, end, SEEK_SET);
    fflush(f);
}

// A debug frame's draw: its position stream (vertex attribute 0, 32-bit float) as the game left it in memory - how
// far it spreads and how many values are NaN / infinite / beyond 1e6. Stretched "exploding" geometry with sane data
// here comes from the transform (a matrix, a bone, the vertex shader); wild data here, from whatever wrote the buffer.
// "[vscan] verts N extent E bad B min (x y z) max (x y z) stream S addr A" after the [draw] line (tools sort by it).
static void debug_vscan(void) {
    if (st.nattrib < 1) return;
    uint32_t a = st.attrib[0], fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
    VkFormat vf = fmt ? vertex_format(fmt) : VK_FORMAT_UNDEFINED;
    if ((vf != VK_FORMAT_R32G32B32_SFLOAT && vf != VK_FORMAT_R32G32B32A32_SFLOAT) || stream >= 16 || (int)stream >= st.nstream)
        return;
    uint64_t addr = st.vbuf[stream].addr, size = st.vbuf[stream].size, stride = st.stream[stream][0];
    if (!addr || !stride || size <= off) return;
    uint64_t n = (size - off) / stride;
    if (n > 500000) n = 500000;
    float mn[3] = {INFINITY, INFINITY, INFINITY}, mx[3] = {-INFINITY, -INFINITY, -INFINITY};
    uint64_t bad = 0;
    for (uint64_t i = 0; i < n; i++) {
        const float *p = (const float *)(uintptr_t)(addr + off + i * stride);
        for (int k = 0; k < 3; k++) {
            float v = p[k];
            if (!isfinite(v) || fabsf(v) > 1e6f) { bad++; continue; }
            if (v < mn[k]) mn[k] = v;
            if (v > mx[k]) mx[k] = v;
        }
    }
    float ext = 0;
    for (int k = 0; k < 3; k++) if (mx[k] >= mn[k] && mx[k] - mn[k] > ext) ext = mx[k] - mn[k];
    LOG("[vscan] verts %llu extent %.1f bad %llu min (%g %g %g) max (%g %g %g) stream %u addr %llx\n", (unsigned long long)n, ext,
        (unsigned long long)bad, mn[0], mn[1], mn[2], mx[0], mx[1], mx[2], stream, (unsigned long long)addr);
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" %ux%u/f%#x", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x offset %x %g %g %g\n",
        st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0],
        st.ds[1], st.ds[2], st.poly[0], st.poly[1], st.channel_mask, st.poly[3], st.poly_offset[0], st.poly_offset[1],
        st.poly_offset[2]);
    // the vertex layout - stretched geometry is a mesh read with another layout: attribute <i>:f<format>/s<stream>+<offset>
    // (those the shader reads), stream <s>:<address>+<size>/<stride>
    LOG("[draw]   layout %d attribs:", st.nattrib);
    for (int i = 0; i < st.nattrib && i < 16; i++)
        if (pr->vi->attr_mask >> i & 1) LOG(" %d:f%02x/s%u+%u", i, st.attrib[i] & 0xFF, (st.attrib[i] >> 8) & 0x1F, st.attrib[i] >> 13);
    LOG(" | streams");
    for (int s = 0; s < st.nstream && s < 16; s++)
        if (st.vbuf[s].addr) LOG(" %d:%llx+%llx/%u", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size, st.stream[s][0]);
    LOG("\n");
    debug_vscan();
    if (ENV("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1) || !st.ubuf[1][c].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[1][c].addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)st.ubuf[1][c].addr, (unsigned)st.ubuf[1][c].size);
            for (int k = 0; k < 96 && k * 4 < (int)st.ubuf[1][c].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18; c++) {  // vertex cbufs (bone palettes...) and storage buffer 0
            if (!((pr->vi->cbuf_mask >> c) & 1) || c < 3 || !st.ubuf[0][c - 3].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[0][c - 3].addr;
            LOG("[draw]   vcb%d %llx size %u:", c, (unsigned long long)st.ubuf[0][c - 3].addr, (unsigned)st.ubuf[0][c - 3].size);
            for (int k = 0; k < 24 && k * 4 < (int)st.ubuf[0][c - 3].size; k++) LOG(" %.5g", u[k]);
            LOG("\n");
        }
        if (st.sbuf[0][0].addr) {
            const uint32_t *w = (const uint32_t *)(uintptr_t)st.sbuf[0][0].addr;
            LOG("[draw]   vsb0 %llx size %llu:", (unsigned long long)st.sbuf[0][0].addr, (unsigned long long)st.sbuf[0][0].size);
            for (int k = 0; k < 16; k++) LOG(" %08x", w[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s\n", i, (void *)t, t->width, t->height, t->format,
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "");
        if (t->format == 0x1 && t->width >= 256 && t->addr) {  // (R8 atlases, e.g. a glyph cache: guest bytes vs the GPU copy)
            const uint8_t *g = (const uint8_t *)(uintptr_t)t->addr;
            uint64_t n = (uint64_t)t->width * t->height, nz = 0;
            for (uint64_t k = 0; k < n; k++) nz += g[k] != 0;
            static int ndump;
            char path[64];
            snprintf(path, sizeof path, "build/tex_r8_%02d.png", ndump++);
            LOG("[draw]   tex%d guest %llx: %llu of %llu bytes nonzero -> %s\n", i, (unsigned long long)t->addr,
                (unsigned long long)nz, (unsigned long long)n, path);
            if (b) renderer_save_texture_tex((TexBackend *)b, path);
        }
        // (LARECOMP_DEBUG_TEX: the first 64 sampled textures of 256+ pixels and the first 32 sampled render targets, once each)
        static NvnTexture *saved[96];
        static int nsaved, nsaved_rt, dump = -1;
        if (dump < 0) dump = ENV("LARECOMP_DEBUG_TEX") != NULL;
        bool rt = b && b->scalable;
        if (dump && b && t->width >= 256 && t->height >= 64 && (rt ? nsaved_rt < 32 : nsaved < 64) &&
            !(b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) {
            bool seen = false;
            for (int k = 0; k < nsaved + nsaved_rt; k++) seen |= saved[k] == t;
            if (!seen) {
                char path[96];
                snprintf(path, sizeof path, "build/%s_%02d_f%x_%ux%u.png", rt ? "rt" : "tex", rt ? nsaved_rt : nsaved, t->format,
                         t->width, t->height);
                saved[nsaved + nsaved_rt] = t;
                if (rt) nsaved_rt++; else nsaved++;
                LOG("[draw]   tex%d -> %s (guest %llx, target %u)\n", i, path, (unsigned long long)t->addr, t->target);
                renderer_save_texture_tex((TexBackend *)b, path);
            }
        }
    }
}

// Indirect draws: the parameters (GL / Vulkan layout: arrays {count, instances, first, base instance}, elements
// {count, instances, first index, base vertex, base instance}) read from guest memory when the list runs, each made a
// direct draw. Arguments: DrawArraysIndirect (mode, indirect), DrawElementsIndirect (mode, index type, index buffer,
// indirect), MultiDrawArraysIndirectCount (mode, indirect, count buffer, max draws, stride), MultiDrawElementsIndirect-
// Count (mode, index type, index buffer, indirect, count buffer, max draws, stride). (Parameters a compute pass of the
// same submission writes are not ready yet here: they come from the previous one.)
// An indexed draw with parameters in GPU memory whose indices run past its vertex buffer (Z-A: the index count is
// another mesh's, so the draw reads on into the next allocation - matrices, material floats - and its triangles
// stretch across the screen as sheets and beams). Checked on the parameters as the CPU sees them (the culling
// compute writes only the instance count) and skipped; LARECOMP_IB_GUARD=0 draws them.
static bool ib_overrun(CmdRec *r, const uint32_t *p, uint64_t pa) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_IB_GUARD") || atoi(ENV("LARECOMP_IB_GUARD")) != 0;
    if (!on || !st.nattrib || !(st.attrib[0] & 0xFF)) return false;
    uint32_t s = st.attrib[0] >> 8 & 0x1F, off = st.attrib[0] >> 13;
    if (s >= (uint32_t)st.nstream || !st.vbuf[s].size || st.stream[s][1] || !st.stream[s][0]) return false;
    uint32_t itype = (uint32_t)r->x[1], isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
    uint64_t count = p[0], first = p[2], ib = r->x[2];
    if (!count || count > (1u << 22) || !ib || ib < GUEST_LO) return false;
    uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu, mx = 0;
    // (the first index is the block's, and a block holding other data gave one far past the guest memory window: this
    // scan read unmapped memory and the render thread crashed - #122, Iris Xe, 0x78a841c5a4 against a window ending
    // at 0x7740000000. The GPU can't read there either: skipped)
    if (ib + first * isz < gwin_base || ib + (first + count) * isz > gwin_base + gwin_max) {
        static int nlog;
        if (nlog++ < 20)
            LOG("[ibguard] frame %llu: skipped draw: indices %llx+%llu (first %u) outside guest memory %llx+%llx, args %llx\n",
                (unsigned long long)renderer_present_count(), (unsigned long long)(ib + first * isz),
                (unsigned long long)(count * isz), p[2], (unsigned long long)gwin_base, (unsigned long long)gwin_max,
                (unsigned long long)pa);
        stat_skipped_here();
        return true;
    }
    const uint8_t *ip = (const uint8_t *)(uintptr_t)(ib + first * isz);
    for (uint64_t i = 0; i < count; i++) {
        uint32_t v = isz == 1 ? ip[i] : isz == 2 ? ((const uint16_t *)ip)[i] : ((const uint32_t *)ip)[i];
        if (v != (restart & (isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu)) && v > mx) mx = v;
    }
    int64_t last = (int64_t)mx + (int32_t)p[3];
    uint64_t stride = st.stream[s][0];
    if (last < 0 || (uint64_t)last * stride + off + 4 <= st.vbuf[s].size) return false;
    static int nlog;
    if (nlog++ < 60) {
        uint64_t tag = rec_tag(r);
        LOG("[ibguard] frame %llu: skipped draw (recorded frame %lld) args %llx = count %u inst %u first %u base %d binst %u | "
            "ib %llx max index %u -> vertex %lld x stride %llu > vbuf %llx+%llu (%llu vertices)\n",
            (unsigned long long)renderer_present_count(), tag >> 63 ? (long long)(tag & ~(1ull << 63)) : -1LL,
            (unsigned long long)pa, p[0], p[1], p[2], (int)p[3], p[4], (unsigned long long)ib, mx, (long long)last,
            (unsigned long long)stride, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size,
            (unsigned long long)(st.vbuf[s].size / stride));
    }
    gw_explain(pa);
    stat_skipped_here();
    return true;
}
// Parameters no draw can have, in blocks the GPU reads in place (#70 #81 #82 #86: the GPU stopped for 10 s, or the
// device was lost, where blocks held other data for frames on end - every field near one small number, a base
// instance in the hundreds of thousands): a count over 4M (ib_overrun leaves those alone), or a base instance whose
// first element already lies past a per-instance stream's buffer (the instance attributes read far beyond it), or
// instances over 16M (#106: 1056971248 in such a block; the GPU would be on that one draw for good).
// Checked as the CPU sees them, as ib_overrun (the base instance is the CPU's; the instance count is the GPU's, and in
// every log so far a few thousand at most), and skipped; LARECOMP_IB_GUARD=0 draws them.
static bool ind_args_bad(const uint32_t *p, uint64_t pa, bool elements) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_IB_GUARD") || atoi(ENV("LARECOMP_IB_GUARD")) != 0;
    if (!on) return false;
    uint32_t binst = elements ? p[4] : p[3];
    const char *why = p[0] > (1u << 22) ? "count over 4M" : p[1] > (1u << 24) ? "instances over 16M" : NULL;
    for (int a = 0; a < st.nattrib && !why; a++) {
        if (!(st.attrib[a] & 0xFF)) continue;
        uint32_t s = st.attrib[a] >> 8 & 0x1F, off = st.attrib[a] >> 13;
        if (s >= (uint32_t)st.nstream || !st.stream[s][1] || !st.stream[s][0] || !st.vbuf[s].size) continue;
        if ((uint64_t)binst * st.stream[s][0] + off + 4 > st.vbuf[s].size) why = "base instance past an instance stream";
    }
    if (!why) return false;
    static int nlog;
    if (nlog++ < 60)
        LOG("[ibguard] frame %llu: skipped draw (%s): args %llx = %u %u %u %d %u\n", (unsigned long long)renderer_present_count(),
            why, (unsigned long long)pa, p[0], p[1], p[2], (int)p[3], elements ? p[4] : 0);
    gw_explain(pa);
    stat_skipped_here();
    return true;
}
// ---- GPU-filled indirect parameters under the GPU overlap: private records. The draws whose instance count the GPU
// writes (Pokémon Z-A's culling compute) read their parameters in the guest heap when they run - and with the overlap the
// game builds the next frame meanwhile, in memory it reuses on the assumption that the GPU is done: the blocks held other
// data by the time the GPU got there (Steam Deck, 2026-10-31: at frame 8800 sixty draws asked for counts in the hundreds,
// one for 1069780133 instances - a float - and the gfx ring timed out after 5 s with no page fault: every app's GPU work
// stopped, Steam's own included, and the GPU stayed unstable until a reboot). ind_args_bad / ib_overrun only see what
// the CPU saw at translation. So under the overlap each such block the draws have used gets a slot in a private buffer
// of ours, which a small dispatch (ind_private.comp) fills from the heap - the count, the instances (by the instance
// streams' size) and count x instances bounded - at points already outside any pass: after each of the game's
// dispatches (what writes the instance counts) and at each submission's start (the CPU's writes before it). A
// rewritten block can make a draw wrong for a frame, not stop the GPU. Z-A's blocks stay at the same addresses (a few
// hundred, 0x77394b8000 on), so a block is in place only on its first use. (A first version split the pass at each
// such draw to fill its record just before: 500 splits a frame, 1.3 fps on the Deck.)
// LARECOMP_VK_IND_PRIVATE=0: off (in place, as before); =1: on without the overlap too (tests). LARECOMP_VK_IND_WORK=
// <vertices>: the count x instances bound (default 32M - the busiest Z-A frame draws a few million).
#define IA_CAP 8192         // slots (blocks known)
#define IA_HASH 16384       // (open addressing, a power of two)
static uint64_t ia_key[IA_HASH];   // guest block address (0: empty)
static uint32_t ia_val[IA_HASH];   // its slot
static uint32_t ia_n, ia_ready;    // slots in use; the first ia_ready of them were filled by a refresh already recorded
static VkBuffer ia_gm;             // the window's buffer (and gmem_lo) the source offsets were taken in: a new import resets
static uint64_t ia_lo;
static VkBuffer ia_buf;            // [IA_CAP records x 5 words][IA_CAP source offsets][IA_CAP caps x 2], host-visible
static VmaAllocation ia_mem;
static uint32_t *ia_ptr;
static VkPipeline ia_pipe;
static VkPipelineLayout ia_layout;
static VkDescriptorSetLayout ia_set_layout;
static uint64_t stat_ia_refresh, stat_ia_hits, stat_ia_place;  // (logged every ~10 s)
#define IA_BUF_SIZE ((uint64_t)IA_CAP * 32 + 64)  // (+ the GPU's diagnostic counters at word IA_CAP * 8: ind_private.comp)

// Submit-time snapshots. Under the overlap at 60 fps the blocks went bad for good on the Deck (1-4 fps after a few
// minutes, the same blocks at 0x77394b9xxx each time; 2026-11-01): the game rewrites them for its next frame while the
// render thread may still be items behind, and the GPU reads them later still. So on the game's thread, as each item
// is queued (rqueue.c rq_submit_hook), the first IS_SLOTS known blocks are copied - what the game had written for that
// item. Diagnostics (every ~10 s with the records line): words that differ from the snapshot at translation and on the
// GPU, and how far behind the render thread ran. The records take the count, first and base words from the snapshot -
// what ind_args_bad / ib_overrun checked (the instance count from the heap: the culling compute writes it after the
// submission); LARECOMP_VK_IND_SNAP=0: compared only. The Deck's first 60 fps run with it: 0 count / first / base
// words differing on the GPU after 20 s (~4000 every 10 s without it, then a ring timeout).
#define IS_SLOTS 1024
#define IS_RING 256
typedef struct { _Atomic uint64_t q; uint32_t n, gen; uint32_t w[IS_SLOTS * 5]; } IaSnap;
static uint64_t ia_pa[IS_SLOTS];         // slot -> block (published for the game's thread through ia_npub)
static _Atomic uint32_t ia_npub, ia_gen;
static IaSnap *is_ring;                  // IS_RING items' snapshots, by item number
static uint64_t stat_ts_diff[5], stat_ts_n, stat_ts_miss, stat_lag_max, stat_lag_sum, stat_lag_n;
static int ia_snap_use(void) {
    static int v = -1;
    if (v < 0) v = ENV("LARECOMP_VK_IND_SNAP") ? atoi(ENV("LARECOMP_VK_IND_SNAP")) != 0 : 1;
    return v;
}
static void ia_snap_submit(uint64_t q) {  // (the game's thread)
    uint32_t n = atomic_load_explicit(&ia_npub, memory_order_acquire);
    if (!n) return;
    IaSnap *e = &is_ring[q % IS_RING];
    atomic_store_explicit(&e->q, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (uint32_t k = 0; k < n; k++) memcpy(&e->w[k * 5], (const void *)(uintptr_t)ia_pa[k], 20);
    e->n = n;
    e->gen = atomic_load_explicit(&ia_gen, memory_order_relaxed);
    atomic_store_explicit(&e->q, q, memory_order_release);
}
// (the render thread) item q's snapshot: first n slots' words copied to out (n 0: none, or overwritten while read)
static uint32_t ia_snap_get(uint64_t q, uint32_t first, uint32_t count, uint32_t *out) {
    if (!is_ring || !q) return 0;
    IaSnap *e = &is_ring[q % IS_RING];
    if (atomic_load_explicit(&e->q, memory_order_acquire) != q) return 0;
    uint32_t n = e->n;
    if (e->gen != atomic_load_explicit(&ia_gen, memory_order_relaxed) || first >= n) return 0;
    if (first + count > n) count = n - first;
    memcpy(out, &e->w[first * 5], (size_t)count * 20);
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&e->q, memory_order_relaxed) == q ? count : 0;
}

static bool ia_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = ENV("LARECOMP_VK_IND_PRIVATE");
        on = e ? atoi(e) : -1;
        on = on >= 0 ? on != 0 : overlap_on();
        LOG("[vk] GPU-filled indirect parameters: %s (LARECOMP_VK_IND_PRIVATE=%d: %s)\n",
            on ? "private records, bounded, under the overlap" : "read in place", !on, on ? "in place" : "private");
    }
    return on && gmem_buf;
}

static bool ia_init(void) {
    static int failed;
    if (ia_pipe) return true;
    if (failed) return false;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = IA_BUF_SIZE,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
    VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(g_vk.vma, &bci, &aci, &ia_buf, &ia_mem, &info) != VK_SUCCESS) { failed = 1; return false; }
    ia_ptr = info.pMappedData;
    memset(ia_ptr, 0, (size_t)IA_BUF_SIZE);
    VkDescriptorSetLayoutBinding b[3];
    for (int i = 0; i < 3; i++)
        b[i] = (VkDescriptorSetLayoutBinding){.binding = (uint32_t)i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                              .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &ia_set_layout));
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &ia_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &pi, NULL, &ia_layout));
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = ia_layout,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                .module = vk_builtin_shader("ind_private.comp"), .pName = "main"}};
    VK_CHECK(vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, NULL, &ia_pipe));
    extern bool rq_on(void);
    extern void (*rq_submit_hook)(uint64_t q);
    if (rq_on() && (is_ring = calloc(IS_RING, sizeof *is_ring))) rq_submit_hook = ia_snap_submit;
    LOG("[vk] indirect parameters' submit-time snapshots: %s (LARECOMP_VK_IND_SNAP=%d: %s)\n",
        !is_ring ? "off (no render thread)" : ia_snap_use() ? "used for the count, first and base words" : "compared only (diagnostics)",
        !ia_snap_use(), ia_snap_use() ? "compared only" : "used");
    return true;
}

// (a new import of the window: every source offset is stale) The slots are reused from 0: a refresh rewriting one comes
// after a full barrier, so after every draw already recorded that read it
static void ia_check_window(void) {
    if (ia_gm == gmem_buf && ia_lo == gmem_lo) return;
    memset(ia_key, 0, sizeof ia_key);
    atomic_store(&ia_npub, 0);
    atomic_fetch_add(&ia_gen, 1);  // (snapshots taken by the old slots: ignored)
    ia_n = ia_ready = 0;
    ia_gm = gmem_buf;
    ia_lo = gmem_lo;
}

// Fill every known slot from the heap now (outside a pass: after a dispatch, at a submission's start)
static void ia_refresh(VkCommandBuffer cb) {
    if (!ia_n || !ia_on() || in_pass) return;
    ia_check_window();
    if (!ia_n || !ia_init()) return;
    static uint32_t work;
    if (!work) { const char *e = ENV("LARECOMP_VK_IND_WORK"); work = e && atol(e) > 0 ? (uint32_t)atol(e) : 32u << 20; }
    extern uint64_t rq_current_item(void);
    uint32_t sn_n = ia_n < IS_SLOTS ? ia_n : IS_SLOTS;
    VkSpan sn = vk_transient((uint64_t)sn_n * 20 + 16, 256);
    sn_n = ia_snap_get(rq_current_item(), 0, sn_n, sn.ptr);

    VkDescriptorSet set = vk_alloc_set(ia_set_layout);
    VkDescriptorBufferInfo bi[3] = {{gmem_buf, 0, gmem_size}, {ia_buf, 0, IA_BUF_SIZE}, {sn.buf, sn.off, (uint64_t)(ia_n < IS_SLOTS ? ia_n : IS_SLOTS) * 20 + 16}};
    VkWriteDescriptorSet wr[3];  // (one descriptor a write: record.c)
    for (uint32_t k = 0; k < 3; k++)
        wr[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = k,
                                       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[k]};
    rec_UpdateDescriptorSets(3, wr);
    vk_full_barrier(cb);  // (after the dispatch's writes, and after every earlier draw that read these records)
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ia_pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ia_layout, 0, 1, &set, 0, NULL);
    uint32_t pc[8] = {ia_n, work, IA_CAP, (uint32_t)ia_snap_use(), sn_n, 0, 0, 0};
    rec_CmdPushConstants(cb, ia_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    rec_CmdDispatch(cb, (ia_n + 63) / 64, 1, 1);
    vk_full_barrier(cb);  // (the records before the draws read them as indirect parameters)
    ss_forget();          // (a compute pipeline and set bound: the next draw sets its own again)
    ia_ready = ia_n;
    stat_ia_refresh++;
    static uint64_t next_log;
    uint64_t now = SDL_GetTicksNS();
    if (now >= next_log) {
        if (next_log) {
            LOG("[vk] indirect private records: %u blocks, %llu refreshes, %llu draws from them, %llu in place (first use), frame %llu\n",
                ia_n, (unsigned long long)stat_ia_refresh, (unsigned long long)stat_ia_hits, (unsigned long long)stat_ia_place,
                (unsigned long long)renderer_present_count());
            vmaInvalidateAllocation(g_vk.vma, ia_mem, (uint64_t)IA_CAP * 32, 64);
            volatile uint32_t *dg = ia_ptr + IA_CAP * 8;  // (the GPU's counts: approximate, the GPU may be adding)
            LOG("[iadiag] submit vs translation: %llu draws (%llu without a snapshot), differ count %llu inst %llu first %llu "
                "base %llu binst %llu | submit vs GPU: %u reads, differ %u %u %u %u %u | render thread behind: max %llu, avg %.1f items\n",
                (unsigned long long)stat_ts_n, (unsigned long long)stat_ts_miss, (unsigned long long)stat_ts_diff[0],
                (unsigned long long)stat_ts_diff[1], (unsigned long long)stat_ts_diff[2], (unsigned long long)stat_ts_diff[3],
                (unsigned long long)stat_ts_diff[4], dg[5], dg[0], dg[1], dg[2], dg[3], dg[4], (unsigned long long)stat_lag_max,
                stat_lag_n ? (double)stat_lag_sum / stat_lag_n : 0.0);
            for (int w = 0; w < 6; w++) dg[w] = 0;
            vmaFlushAllocation(g_vk.vma, ia_mem, (uint64_t)IA_CAP * 32, 64);
            memset(stat_ts_diff, 0, sizeof stat_ts_diff);
            stat_ts_n = stat_ts_miss = stat_lag_max = stat_lag_sum = stat_lag_n = 0;
        }
        stat_ia_refresh = stat_ia_hits = stat_ia_place = 0;
        next_log = now + 10000000000ull;
    }
}

// The draw at block pa: its slot's caps written (the count as ind_args_bad allows, the instances by the per-instance
// streams' elements: no instance reads past them) and g_ind_buf / g_ind_off pointed at its record - once a refresh
// has filled it. false: in place this once (a block not seen before gets a slot for the next refresh).
static int ia_find(uint64_t pa) {  // (no slot made) its slot, or -1
    if (ia_gm != gmem_buf || ia_lo != gmem_lo) return -1;
    uint32_t h = (uint32_t)((pa >> 2) * 0x9E3779B97F4A7C15ull >> 50) & (IA_HASH - 1);
    while (ia_key[h] && ia_key[h] != pa) h = (h + 1) & (IA_HASH - 1);
    return ia_key[h] ? (int)ia_val[h] : -1;
}

static bool ia_claim(uint64_t pa) {
    if (!ia_init()) return false;
    ia_check_window();
    if (!GM_IN(pa, 20) || (pa & 3) || GM_OFF(pa) / 4 > 0xFFFFFFF0ull) return false;
    uint32_t h = (uint32_t)((pa >> 2) * 0x9E3779B97F4A7C15ull >> 50) & (IA_HASH - 1);
    while (ia_key[h] && ia_key[h] != pa) h = (h + 1) & (IA_HASH - 1);
    uint32_t k;
    if (ia_key[h]) k = ia_val[h];
    else {
        if (ia_n >= IA_CAP) { stat_ia_place++; return false; }
        k = ia_n++;
        ia_key[h] = pa;
        ia_val[h] = k;
        ia_ptr[IA_CAP * 5 + k] = (uint32_t)(GM_OFF(pa) / 4);
        if (k < IS_SLOTS) { ia_pa[k] = pa; atomic_store_explicit(&ia_npub, k + 1, memory_order_release); }
    }
    uint64_t icap = 1u << 20;
    for (int a = 0; a < st.nattrib; a++) {
        if (!(st.attrib[a] & 0xFF)) continue;
        uint32_t s = st.attrib[a] >> 8 & 0x1F;
        if (s >= (uint32_t)st.nstream || !st.stream[s][1] || !st.stream[s][0] || !st.vbuf[s].size) continue;
        uint64_t e = st.vbuf[s].size / st.stream[s][0] * st.stream[s][1];  // (elements x divisor: instances it can feed)
        if (e < icap) icap = e;
    }
    ia_ptr[IA_CAP * 6 + k * 2] = 1u << 22;
    ia_ptr[IA_CAP * 6 + k * 2 + 1] = (uint32_t)(icap ? icap : 1);
    if (k >= ia_ready) { stat_ia_place++; return false; }
    g_ind_buf = ia_buf;
    g_ind_off = (VkDeviceSize)k * 20;
    stat_ia_hits++;
    return true;
}

// Indirect draws: the parameters (GL / Vulkan layout: arrays {count, instances, first, base instance}, elements
// {count, instances, first index, base vertex, base instance}) read from guest memory when the list runs, each made a
// direct draw. Arguments: DrawArraysIndirect (mode, indirect), DrawElementsIndirect (mode, index type, index buffer,
// indirect), MultiDrawArraysIndirectCount (mode, indirect, count buffer, max draws, stride), MultiDrawElementsIndirect-
// Count (mode, index type, index buffer, indirect, count buffer, max draws, stride). (Parameters a compute pass of the
// same submission writes are not ready yet here: they come from the previous one.)
static void draw_indirect(CmdRec *r) {
    bool elements = r->op == CMD_DRAW_ELEMENTS_INDIRECT || r->op == CMD_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT;
    bool multi = r->op == CMD_MULTI_DRAW_ARRAYS_INDIRECT_COUNT || r->op == CMD_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT;
    int k = elements ? 3 : 1;  // the indirect buffer's argument
    uint64_t ind = r->x[k];
    uint32_t n = 1, stride = elements ? 20 : 16;
    if (multi) {
        uint64_t cnt = r->x[k + 1];
        n = (uint32_t)r->x[k + 2];
        if (cnt && cnt >= GUEST_LO) { uint32_t c = *(const uint32_t *)(uintptr_t)cnt; if (c < n) n = c; }
        if (r->x[k + 3]) stride = (uint32_t)r->x[k + 3];
    }
    static int nlog;
    static uint32_t seen_ops;
    if (nlog < 8 || !(seen_ops & (1u << (r->op & 31)))) {
        nlog++;
        seen_ops |= 1u << (r->op & 31);
        LOG("[vk] indirect draw op %u: %u draw(s) at %llx stride %u (count buffer %llx max %llu)\n", r->op, n, (unsigned long long)ind,
            stride, (unsigned long long)(multi ? r->x[k + 1] : 0), (unsigned long long)(multi ? r->x[k + 2] : 0));
    }
    if (!ind || ind < GUEST_LO || n > 4096) return;
    CmdRec d;
    memset(&d, 0, sizeof d);
    d.op = elements ? CMD_DRAW_ELEMENTS : CMD_DRAW_ARRAYS;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t *p = (const uint32_t *)(uintptr_t)(ind + (uint64_t)i * stride);
        static int nargs;
        if (nargs < 400 && ENV("LARECOMP_LOG_INDIRECT")) {
            nargs++;
            LOG("[vk] indirect %llx: %u %u %u %u %u\n", (unsigned long long)(ind + (uint64_t)i * stride), p[0], p[1], p[2], p[3],
                elements ? p[4] : 0);
        }
        uint64_t pa = ind + (uint64_t)i * stride;
        gmem_info();  // (the import, made on first use)
        bool gpu = GM_IN(pa, 20) && !(pa & 3);
        if (gpu) {
            // The GPU fills in parts of the parameters (the instance count: Pokémon Z-A's culling compute), so the
            // draw reads them there; the CPU side covers the index range from the buffer's start (the first index
            // applies on the GPU) with one instance
            static int gpu_args_log = -1;  // (debug) LARECOMP_LOG_GPU_ARGS=<n>: n parameter sets as the GPU sees them
            if (gpu_args_log < 0) gpu_args_log = ENV("LARECOMP_LOG_GPU_ARGS") ? atoi(ENV("LARECOMP_LOG_GPU_ARGS")) : 0;
            if (gpu_args_log > 0 && renderer_present_count() > 600) {
                gpu_args_log--;
                vk_end_pass();
                VkSpan rb = vk_readback(32);
                VkBufferCopy bc = {GM_OFF(pa), rb.off, 20};
                vk_full_barrier(vk_cmd());
                rec_CmdCopyBuffer(vk_cmd(), gmem_buf, rb.buf, 1, &bc);
                renderer_flush();
                const uint32_t *q = rb.ptr;
                LOG("[vk] gpu args %llx: count %u instances %u first %u base %d base inst %u (cpu: %u %u)\n", (unsigned long long)pa,
                    q[0], q[1], q[2], (int)q[3], q[4], p[0], p[1]);
            }
            uint32_t pv[5], sw[5];
            memcpy(pv, p, elements ? 20 : 16);
            if (!elements) pv[4] = 0;
            bool have_snap = false;
            if (is_ring && ia_on()) {  // (submit-time snapshot: diagnostics, LARECOMP_VK_IND_SNAP=1 used)
                extern uint64_t rq_current_item(void);
                extern uint64_t rq_queued_relaxed(void);
                uint64_t q = rq_current_item();
                int k = ia_find(pa);
                if (q && k >= 0 && k < IS_SLOTS && ia_snap_get(q, (uint32_t)k, 1, sw)) {
                    have_snap = true;
                    stat_ts_n++;
                    for (int w = 0; w < 5; w++) stat_ts_diff[w] += sw[w] != pv[w];
                    uint64_t lag = rq_queued_relaxed() - q;
                    stat_lag_sum += lag, stat_lag_n++;
                    if (lag > stat_lag_max) stat_lag_max = lag;
                    if (ia_snap_use()) pv[0] = sw[0], pv[2] = sw[2], pv[3] = sw[3], pv[4] = sw[4];
                } else if (q && k >= 0) stat_ts_miss++;
            }
            if (ind_args_bad(pv, pa, elements) || (elements && ib_overrun(r, pv, pa))) {
                static int nlog;
                if (have_snap && nlog < 40) {
                    nlog++;
                    LOG("[iadiag] frame %llu: guarded draw at %llx - submit-time %u %u %u %u %u, at translation %u %u %u %u %u\n",
                        (unsigned long long)renderer_present_count(), (unsigned long long)pa, sw[0], sw[1], sw[2], sw[3], sw[4],
                        p[0], p[1], p[2], p[3], elements ? p[4] : 0);
                }
                continue;
            }
            p = pv;
            ir_note(pa, p, st.program ? st.program->stages[0].code_addr : 0);
            cull_wide_draw(pa);
            ind_page_note(pa);
            g_ind_gpu = true; g_ind_off = GM_OFF(pa); g_ind_stride = stride; g_ind_pa = pa;
            if (ia_on()) ia_claim(pa);  // (under the overlap: its private record, bounded - else in place)
            d.x[0] = r->x[0];
            if (elements) {
                d.x[1] = r->x[1]; d.x[2] = p[0] + p[2]; d.x[3] = r->x[2];
                d.x[4] = (uint64_t)(int64_t)(int32_t)p[3]; d.x[5] = p[4]; d.x[6] = 1;
            } else {
                d.x[1] = 0; d.x[2] = p[0] + p[2]; d.x[3] = p[3]; d.x[4] = 1;
            }
            if (d.x[2]) draw(&d, elements);
            g_ind_gpu = false;
            g_ind_buf = VK_NULL_HANDLE;
            continue;
        }
        if (!p[0] || !p[1]) continue;  // (no vertices or no instances)
        d.x[0] = r->x[0];  // mode
        if (elements) {  // x: mode, index type, count, index buffer, base vertex, base instance, instances
            d.x[1] = r->x[1]; d.x[2] = p[0];
            d.x[3] = r->x[2] + (uint64_t)p[2] * (r->x[1] == 0 ? 1 : r->x[1] == 1 ? 2 : 4);  // first index (NVN index type 0/1/2: 8/16/32-bit)
            d.x[4] = (uint64_t)(int64_t)(int32_t)p[3]; d.x[5] = p[4]; d.x[6] = p[1];
        } else {  // x: mode, first, count, base instance, instances
            d.x[1] = p[2]; d.x[2] = p[0]; d.x[3] = p[3]; d.x[4] = p[1];
        }
        draw(&d, elements);
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst || dst < GUEST_LO) return;
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)lroundf(t->width * tsx), (int32_t)lroundf(t->height * tsy), 1}},  // (the contents)
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        rec_CmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    rec_CmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    memcpy((void *)(uintptr_t)dst, out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

// Scaled depth copies (the game's depth pyramid) are blits, but a depth format needn't support being a blit destination:
// Intel's drivers don't for D32_SFLOAT_S8_UINT (validation on a UHD 770; a suspect in the UHD 630's crash after a
// depth pass, issues #8, #46), nor does AMD's on Linux (RADV) for any format with stencil. There the copy is a draw
// (depth_blit_draw); where that can't be, the depth goes the long way round with transfers only: to a buffer, into an
// unsigned-integer colour image with the same bits per texel, blitted (nearest: bits kept) into a second one at the
// new size, back to the buffer, and into the depth image. The regions are copy_texture's, already cut to the
// contents' extent (Dynamic resolution's sub-rect, issue #191's content_extent) and kept inside their levels.
// The scratch buffer and images are sized by the source and destination *levels* (not the regions, which follow the
// render scale), so a changing scale doesn't regrow them; outgrown ones are destroyed once the submissions that may
// use them are done. All of it (and depth_blit_ok's table) belongs to the translating thread: the render thread, or
// the game's GPU thread with LARECOMP_RENDER_THREAD=0 - copy_texture runs nowhere else.
static bool depth_blit_ok(VkFormat f) {
    static VkFormat known[8];
    static bool ok[8];
    static int n;
    for (int i = 0; i < n; i++) if (known[i] == f) return ok[i];
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &fp);
    bool r = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
    if (n < 8) { known[n] = f; ok[n++] = r; }
    if (!r) LOG("[vk] depth format %d can't be blitted here: scaled copies of it are drawn (LARECOMP_VK_DEPTH_BLIT_VIA_COLOR=1: through a colour image)\n", f);
    return r;
}

// In one draw that writes the depth (the stencil is attached, or a render pass would drop it, and stays as it is): depth_blit_via_color's
// way is five transfers with a barrier between each, 0.3 to 0.4 ms a copy on a Steam Deck, and the game makes three a frame.
// Where a pixel's middle lies between two texels, as at half size, the left / upper one. So does the blit there, but for some
// columns at some sizes (47 of 512 at 1024x640, none at 1280x800). false: not for these images, or no pipeline.
static bool depth_blit_draw(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                            int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh) {
    if (s->samples != 1 || d->samples != 1 || s->image == d->image) return false;
    static VkDescriptorSetLayout set_layout;
    static VkPipelineLayout layout;
    static struct { VkFormat f; VkPipeline p; } pipes[4];  // (.p none: it couldn't be built)
    static int npipes;
    if (!layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout,
                                         .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &layout));
    }
    int k = 0;
    while (k < npipes && pipes[k].f != d->format) k++;
    if (k == npipes) {
        if (k == 4) return false;
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("post.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("depth_scale.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE,
                                                    .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_ALWAYS};
        VkPipelineColorBlendStateCreateInfo bs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dys = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .depthAttachmentFormat = d->format,
                                            .stencilAttachmentFormat = d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? d->format : VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                           .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                           .pColorBlendState = &bs, .pDynamicState = &dys, .layout = layout};
        VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipes[k].p);
        if (r != VK_SUCCESS) pipes[k].p = VK_NULL_HANDLE, LOG("[vk] no pipeline to draw depth format %d with (%d): its scaled copies go through a colour image\n", d->format, r);
        pipes[k].f = d->format;
        npipes++;
    }
    if (!pipes[k].p) return false;
    static const VkComponentMapping id = {0};
    VkImageView from = vk_image_view(s, VK_IMAGE_VIEW_TYPE_2D, s->format, slv, 1, sly, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView to = vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, dlv, 1, dly, 1, id, d->aspect);
    VkRect2D area = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}};
    VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = to, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1, .pDepthAttachment = &da,
                          .pStencilAttachment = d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? &da : NULL};
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet set = vk_alloc_set(set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(false), from, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[k].p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)level_extent(d->width, dlv), (float)level_extent(d->height, dlv), 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &area);
    const int32_t pc[8] = {sx, sy, sw, sh, dx, dy, dw, dh};
    rec_CmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    return true;
}

typedef struct { VkImage img; VmaAllocation mem; uint32_t w, h; } ScratchImage;

static bool scratch_image(ScratchImage *si, uint32_t w, uint32_t h, VkFormat fmt) {
    if (si->img && si->w >= w && si->h >= h) return true;
    if (si->w > w) w = si->w;
    if (si->h > h) h = si->h;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img;
    VmaAllocation mem;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return false;
    if (si->img) vk_defer_image(si->img, si->mem);  // (no views: never sampled or rendered to)
    vk_image_init_layout(vk_upload_cmd(), img, VK_IMAGE_ASPECT_COLOR_BIT);
    *si = (ScratchImage){img, mem, w, h};
    return true;
}

static void depth_blit_via_color(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                                 int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh) {
    if (s->samples != 1 || d->samples != 1) return;  // (buffer copies and blits are single-sample only, as before)
    // bits per texel of the depth aspect in a buffer: 4 (D32 / X8_D24 variants) or 2 (D16)
    uint32_t bpp = s->format == VK_FORMAT_D16_UNORM || s->format == VK_FORMAT_D16_UNORM_S8_UINT ? 2 : 4;
    VkFormat cf = bpp == 2 ? VK_FORMAT_R16_UINT : VK_FORMAT_R32_UINT;
    static VkBuffer buf;
    static VmaAllocation buf_mem;
    static VkDeviceSize buf_size;
    static struct { VkBuffer buf; VmaAllocation mem; uint64_t seq; } old[8];  // outgrown buffers, until their work is done
    static ScratchImage a[2], b[2];  // per colour format (R16 / R32)
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < 8; i++)
        if (old[i].buf && old[i].seq <= done) { vmaDestroyBuffer(g_vk.vma, old[i].buf, old[i].mem); old[i].buf = VK_NULL_HANDLE; }
    uint32_t slw = level_extent(s->width, slv), slh = level_extent(s->height, slv);
    uint32_t dlw = level_extent(d->width, dlv), dlh = level_extent(d->height, dlv);
    VkDeviceSize need = (VkDeviceSize)(slw * slh > dlw * dlh ? slw * slh : dlw * dlh) * bpp;
    if (need > buf_size) {
        if (need < buf_size * 2) need = buf_size * 2;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkBuffer nb;
        VmaAllocation nm;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &nb, &nm, NULL) != VK_SUCCESS) return;
        if (buf) {
            int i = 0;
            while (i < 8 && old[i].buf) i++;
            if (i < 8) old[i].buf = buf, old[i].mem = buf_mem, old[i].seq = vk_pending_seq();
            // (else kept, never freed: 8 outgrown in flight at once, with each at least twice the last - not seen)
        }
        buf = nb; buf_mem = nm; buf_size = need;
    }
    int k = bpp == 2 ? 0 : 1;
    if (!scratch_image(&a[k], slw, slh, cf) || !scratch_image(&b[k], dlw, dlh, cf)) return;
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, slv, sly, 1}, .imageOffset = {sx, sy, 0},
                           .imageExtent = {(uint32_t)sw, (uint32_t)sh, 1}};
    rec_CmdCopyImageToBuffer(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageOffset = (VkOffset3D){0, 0, 0};
    rec_CmdCopyBufferToImage(cb, buf, a[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {sw, sh, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {dw, dh, 1}}};
    rec_CmdBlitImage(cb, a[k].img, VK_IMAGE_LAYOUT_GENERAL, b[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    vk_full_barrier(cb);
    c.imageExtent = (VkExtent3D){(uint32_t)dw, (uint32_t)dh, 1};
    rec_CmdCopyImageToBuffer(cb, b[k].img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_DEPTH_BIT, dlv, dly, 1};
    c.imageOffset = (VkOffset3D){dx, dy, 0};
    rec_CmdCopyBufferToImage(cb, buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_gpu(const TexRefRec *src, const TexRefRec *dst, uint64_t flags);
// A copy into a pitch-linear texture (a stride: memory the CPU reads as it is) also lands in guest memory, read back
// with the texture's own row pitch. Royale Z-A's profile photo: the frame is copied into a 1920x1080 linear RGBA8
// texture, the CPU maps that memory, crops it to 852x444 and encodes it to BC1 itself (game fn 0x700189a880,
// blocks by 0x700189bfb0): with the copy only in the Vulkan image the CPU read zeros - a black photo, saved black
// (#64). Rare (one copy per photo), so the wait for the GPU is fine. LARECOMP_VK_LINEAR_WRITEBACK=0: the image only.
static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    copy_texture_gpu(src, dst, flags);
    NvnTexture *dt = (NvnTexture *)(uintptr_t)dst->tex;
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_VK_LINEAR_WRITEBACK") || atoi(ENV("LARECOMP_VK_LINEAR_WRITEBACK")) != 0;
    if (!on || !dt || !dt->stride || dt->addr < GUEST_LO || (dst->has_view && (dst->view.setmask & 1) && dst->view.base_level))
        return;
    const FormatInfo *fi = nvn_format_info(dt->format);
    if (!fi || fi->bw != 1 || fi->bh != 1 || !fi->bpb || fi->bpb == 3 || dt->stride < (uint64_t)dt->width * fi->bpb) return;
    TexRefRec whole = *dst;  // (the whole image: the rows the CPU sees, at the texture's pitch)
    memset(whole.region, 0, sizeof whole.region);
    uint64_t row = st.copy_row_stride, img = st.copy_image_stride;
    st.copy_row_stride = dt->stride, st.copy_image_stride = dt->stride * dt->height;
    copy_texture_to_buffer(&whole, dt->addr);
    st.copy_row_stride = row, st.copy_image_stride = img;
}

static void copy_texture_gpu(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)lroundf(st_->width * ssx), sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)lroundf(st_->height * ssy);
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)lroundf(dt->width * dsx), dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)lroundf(dt->height * dsy);
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    int pw = 0, ph = 0;  // (not 0: the part of a whole-image copy that holds the picture)
    {   // whole-image regions are the contents' extent in the level, and every region stays inside its level: scaled
        // allocations (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies /
        // blits are undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's
        // users). Dynamic resolution draws into the top-left part of the allocation: the rest holds older frames, and
        // a whole-image copy of it into a texture of another scale (the save slot's screenshot, 192x108) took those
        // along (the frame small in a corner, stale frames around it)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        int scw = content_extent(slw, s->scalable, s->sx, s->ax), sch = content_extent(slh, s->scalable, s->sy, s->ay);
        int dcw = content_extent(dlw, d->scalable, d->sx, d->ax), dch = content_extent(dlh, d->scalable, d->sy, d->ay);
        bool same_part = slw == dlw && slh == dlh && scw == dcw && sch == dch;  // (contents in the same part of equal images)
        if (!sr[3]) sw = scw - sx0;
        if (!sr[4]) sh = sch - sy0;
        if (!dr[3]) dw = dcw - dx0;
        if (!dr[4]) dh = dch - dy0;
        if (same_part && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == scw && sh == sch && dw == dcw && dh == dch) {
            // (the same part of images of one size: the whole image, which may alias; copied after all: below)
            // (Direct3D 12 copies depth only whole)
            bool part = !(g_vk.dozen && ((s->aspect | d->aspect) & VK_IMAGE_ASPECT_DEPTH_BIT));
            if (part && scw + COPY_EDGE < slw) pw = scw + COPY_EDGE;
            if (part && sch + COPY_EDGE < slh) ph = sch + COPY_EDGE;
            sw = dw = slw, sh = dh = slh;
        }
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    // Not an alias (Z-A's scene depth: its source has more than one level): only the part drawn, at 4K with DLSS at 50% a
    // quarter of the image
    if (pw) sw = dw = pw;
    if (ph) sh = dh = ph;
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        rec_CmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        rec_CmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    static int via_color = -1;  // LARECOMP_VK_DEPTH_BLIT_VIA_COLOR=1: through a colour image, =2: drawn, always (tests, on GPUs that can blit depth too)
    if (via_color < 0) via_color = getenv("LARECOMP_VK_DEPTH_BLIT_VIA_COLOR") ? atoi(getenv("LARECOMP_VK_DEPTH_BLIT_VIA_COLOR")) : 0;
    if (depth && (sa & da & VK_IMAGE_ASPECT_DEPTH_BIT) && (via_color || !depth_blit_ok(d->format) || !depth_blit_ok(s->format))) {
        dl_note("  scaled depth copy %p lv%u (%d,%d %dx%d) -> %p lv%u (%d,%d %dx%d)", (void *)s->image, slv, sx0, sy0, sw, sh,
                (void *)d->image, dlv, dx0, dy0, dw, dh);
        if (via_color == 1 || !depth_blit_draw(cb, s, d, slv, sly, sx0, sy0, sw, sh, dlv, dly, dx0, dy0, dw, dh))
            depth_blit_via_color(cb, s, d, slv, sly, sx0, sy0, sw, sh, dlv, dly, dx0, dy0, dw, dh);
        return;
    }
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    rec_CmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

// ---- decoded video into its texture (textures.c renderer_upload_nv12 / upload_pending, render thread): the NV12
// planes go into two images (R8, R8G8: reused while the size stays), and a fullscreen draw converts them into the
// texture through a UNORM view (the bytes as the RGBA upload wrote them: no sRGB encoding). Recorded into the upload
// command buffer, ahead of the frame that samples the texture.
static bool nv12_plane(TexBackend *p, VkFormat f, uint32_t w, uint32_t h, VkCommandBuffer cb) {
    if (p->image) vk_views_forget(p);  // (a new size: the old image is left to the driver's teardown - one per movie size)
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    *p = (TexBackend){0};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &p->image, &p->mem, NULL) != VK_SUCCESS) { p->image = VK_NULL_HANDLE; return false; }
    vk_image_init_layout(cb, p->image, VK_IMAGE_ASPECT_COLOR_BIT);
    p->format = f; p->width = w; p->height = h; p->depth = 1; p->levels = p->layers = p->samples = 1;
    p->aspect = VK_IMAGE_ASPECT_COLOR_BIT; p->base_type = VK_IMAGE_VIEW_TYPE_2D; p->gpu_owned = true;
    return true;
}

void vk_convert_nv12(TexBackend *b, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    static TexBackend py, puv;
    static VkDescriptorSetLayout dsl;
    static VkPipelineLayout layout;
    static VkPipeline pipes[2];  // RGBA8, BGRA8 targets
    VkCommandBuffer cb = vk_upload_cmd();
    bool bgra = b->format == VK_FORMAT_B8G8R8A8_UNORM || b->format == VK_FORMAT_B8G8R8A8_SRGB;
    VkFormat raw = bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    if (!layout) {
        VkDescriptorSetLayoutBinding bd[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
                                              {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bd};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &dsl));
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &layout));
        LOG("[movie] video frames converted to RGBA on the GPU\n");
    }
    if (!pipes[bgra]) {
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("nv12.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("nv12.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                                   .pAttachments = &cba};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn,
                                               .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &raw};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                           .pDepthStencilState = &ds, .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = layout};
        if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipes[bgra]) != VK_SUCCESS) {
            LOG("[movie] NV12 pipeline failed\n");
            pipes[bgra] = VK_NULL_HANDLE;
            return;
        }
    }
    if (py.width != w || py.height != h || !py.image)
        if (!nv12_plane(&py, VK_FORMAT_R8_UNORM, w, h, cb) || !nv12_plane(&puv, VK_FORMAT_R8G8_UNORM, w / 2, h / 2, cb)) return;
    VkComponentMapping ident = {0};  // (VK_COMPONENT_SWIZZLE_IDENTITY)
    VkImageView vy = vk_image_view(&py, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UNORM, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView vuv = vk_image_view(&puv, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8_UNORM, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView vt = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, raw, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!vy || !vuv || !vt) return;
    VkSpan s = vk_transient_copy(nv12, (uint64_t)uv_off + (uint64_t)stride * (h / 2), 16);
    VkBufferImageCopy c[2] = {
        {.bufferOffset = s.off, .bufferRowLength = stride, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {w, h, 1}},
        {.bufferOffset = s.off + uv_off, .bufferRowLength = stride / 2, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {w / 2, h / 2, 1}}};
    vk_full_barrier(cb);
    rec_CmdCopyBufferToImage(cb, s.buf, py.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c[0]);
    rec_CmdCopyBufferToImage(cb, s.buf, puv.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c[1]);
    vk_full_barrier(cb);
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkDescriptorImageInfo ii[2] = {{vk_default_sampler(true), vy, VK_IMAGE_LAYOUT_GENERAL},
                                   {vk_default_sampler(true), vuv, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]}};
    rec_UpdateDescriptorSets(2, wr);
    uint32_t rw = w < b->width ? w : b->width, rh = h < b->height ? h : b->height;
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = vt,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {rw, rh}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[bgra]);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)rw, (float)rh, 0, 1};
    VkRect2D sc = {{0, 0}, {rw, rh}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
}

// keep_alpha: texcopy.frag (the texture's alpha) instead of present.frag (opaque)
static VkPipeline present_pipeline_ex(VkFormat fmt, bool keep_alpha) {
    static struct { VkFormat f; bool a; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].f == fmt && cache[i].a == keep_alpha) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        // (vertex: flip + crop, 32 bytes; fragment: the screen filter, 16 more)
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(keep_alpha ? "texcopy.frag" : "present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    fullscreen_vertex_dyn(dyn, &ndyn, 3);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].a = keep_alpha; cache[i].p = p; break; }
    return p;
}
static VkPipeline present_pipeline(VkFormat fmt) { return present_pipeline_ex(fmt, false); }

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, raw_layer, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX, or a box downscale when it is larger. Each pass: a fullscreen triangle into an RGBA8
// image (gamma-encoded, like the input); up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;
#define POST_IN 8  // (a pass's most inputs)

// kind: 0 a plain post pass; 1 SMAA edges also writing stencil 1 where they draw, 2 SMAA weights only where the
// stencil is 1 (g_vk.smaa_stencil; dsfmt: the stencil format); 3 multiplies the target's colour by the shader's output
// (GTAO onto the game's lit image). cfmt: the colour target's format.
static VkPipeline post_pipeline_kind(const char *fs, int kind, VkFormat dsfmt, VkFormat cfmt) {
    static struct { const char *fs; int kind; VkFormat f, cf; VkPipeline p; } cache[64];
    for (int i = 0; i < 64; i++)
        if (cache[i].p && cache[i].fs == fs && cache[i].kind == kind && cache[i].f == dsfmt && cache[i].cf == cfmt) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[POST_IN];
        for (uint32_t i = 0; i < POST_IN; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = POST_IN, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};  // (32 bytes but for GTAO's camera: 128)
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    if (kind == 3)  // (colour = dst x src; alpha kept)
        cba = (VkPipelineColorBlendAttachmentState){.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR,
                                                    .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO, .colorBlendOp = VK_BLEND_OP_ADD,
                                                    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
    else if (kind == 5)  // (colour = mix(dst, src, src alpha); alpha kept: the water's reflections)
        cba = (VkPipelineColorBlendAttachmentState){.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
                                                    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
                                                    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
    else if (kind == 4)  // (colour = dst + src; alpha kept: the indirect light onto the lit image)
        cba = (VkPipelineColorBlendAttachmentState){.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE, .colorBlendOp = VK_BLEND_OP_ADD,
                                                    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
    else if (kind == 6)  // (colour = src + dst x src1, dual-source; alpha kept: the water's depth, caustics and reflections)
        cba = (VkPipelineColorBlendAttachmentState){.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .dstColorBlendFactor = VK_BLEND_FACTOR_SRC1_COLOR, .colorBlendOp = VK_BLEND_OP_ADD,
                                                    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    fullscreen_vertex_dyn(dyn, &ndyn, 3);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkFormat fmt = cfmt ? cfmt : VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (kind == 1 || kind == 2) {
        ri.stencilAttachmentFormat = dsfmt;
        VkStencilOpState so = {.failOp = VK_STENCIL_OP_KEEP, .passOp = kind == 1 ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
                               .depthFailOp = VK_STENCIL_OP_KEEP, .compareOp = kind == 1 ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL,
                               .compareMask = 0xFF, .writeMask = kind == 1 ? 0xFF : 0, .reference = 1};
        ds.stencilTestEnable = VK_TRUE;
        ds.front = ds.back = so;
    }
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 64; i++)
        if (!cache[i].p) { cache[i].fs = fs; cache[i].kind = kind; cache[i].f = dsfmt; cache[i].cf = cfmt; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h (RGBA8, kept until the size changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS (also the sharpening after the box downscale), 5: box downscale, 6: the sharpening at the
// image's own size, 7, 8: GTAO raw / filtered. (f: its format - 9, 10, the indirect light: RGBA16F; 11, its march's
// packed half-size colour + depth: RGBA32F; 12, GTAO's half-size depth: R32F; 13, 14, contact shadows: R8)
static TexBackend *post_image_f(int i, uint32_t w, uint32_t h, VkFormat f) {
    static TexBackend img[24];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = f, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}
static TexBackend *post_image(int i, uint32_t w, uint32_t h) { return post_image_f(i, w, h, VK_FORMAT_R8G8B8A8_UNORM); }

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ================================================================== temporal anti-aliasing: AMD FSR 2 (vk_fsr2.h)
// Pokémon Z-A tone-maps its frame into an image of its own and copies that, edge anti-aliased, into the image it
// shows; the HUD is drawn over it. With FSR 2 that copy is replaced: the scene was drawn jittered (fsr2_frame_jitter),
// its camera motion vectors and reactive mask are made from the depth and stencil (fsr2_mv.frag, with the view-
// projections of this frame and the last: mv_note_draw), FSR 2 resolves the picture with its history, and the result
// is copied into the shown image. The scene can be drawn smaller, in the top-left part of its images (F1 > FSR 2 render
// resolution, vk_taa_render_share): FSR 2 then upscales it to the whole shown image.

// Its images (kept until the size changes): 0 motion vectors (RG16F), 1 reactive mask (R8), 2 FSR 2's output (RGBA8);
// 3-6 pv_resolve's; 7 the motion for DLSS Frame Generation, where the upscaler gets less than it wants; 8 what the plants
// do of their own, for it (fg_plants)
static TexBackend *fsr2_image(int i, VkFormat f, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    static TexBackend img[9];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage | VK_IMAGE_USAGE_SAMPLED_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return NULL; }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// A command buffer for FSR 2 to record into itself (a secondary one the recorder executes in its place). Four in turn:
// the fourth back has been executed by the GPU (waited for when not), so at most three FSR 2 frames are in flight -
// its backend keeps four frames of descriptor sets.
static VkCommandBuffer own_cmd(int who) {  // (who: a set of four of its own)
    static VkCommandPool pools[2][4];
    static VkCommandBuffer bufs[2][4];
    static uint64_t seqs[2][4];
    static int ks[2];
    VkCommandPool *pool = pools[who];
    VkCommandBuffer *buf = bufs[who];
    uint64_t *seq = seqs[who];
    int k = ks[who] = (ks[who] + 1) & 3;
    if (!pool[k]) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                      .queueFamilyIndex = g_vk.qfam};
        VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &pool[k]));
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool[k],
                                          .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, &buf[k]));
    } else {
        if (seq[k] > vk_completed_seq()) vk_wait_seq(seq[k]);
        VK_CHECK(vkResetCommandPool(g_vk.dev, pool[k], 0));
    }
    seq[k] = vk_pending_seq();
    VkCommandBufferInheritanceInfo ii = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, .pInheritanceInfo = &ii};
    VK_CHECK(vkBeginCommandBuffer(buf[k], &bi));
    return buf[k];
}
static VkCommandBuffer fsr2_cmd(void) { return own_cmd(0); }
VkCommandBuffer vk_fg_cmd(void) { return own_cmd(1); }  // (framegen.c)

// The texture the bound fragment shader reads as its texture i (as texture_info finds it), or NULL
static NvnTexture *frag_tex(Prog *pr, int i) {
    ShaderInfo *si = pr->fi;
    if (!si || i >= si->ntex || !st.tpool) return NULL;
    int slot = ((int)si->tex[i].handle_offset - 0x20) / 8;
    uint64_t h = slot >= 0 && slot < 32 ? st.tex[1][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static void inv4(const float *m, float *o) {  // (a 4x4 inverse; the same layout in and out)
    float a[16];
    a[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    a[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    a[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    a[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    a[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    a[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    a[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    a[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    a[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    a[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    a[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    a[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    a[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    a[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    a[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    a[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    float det = m[0] * a[0] + m[1] * a[4] + m[2] * a[8] + m[3] * a[12];
    float r = det != 0 ? 1 / det : 0;
    for (int i = 0; i < 16; i++) o[i] = a[i] * r;
}

// o = prev x inverse(cur) (by columns): this frame's clip space -> the last one's. In double precision, multiplied here
// and not in the shader: Z-A's city lies a kilometre from the world's origin, where the way through world space in 32
// bits was off by a quarter of a pixel with the camera still. A camera that didn't move: exactly the identity.
static void reproject(const float *cur, const float *prev, float *o) {
    double m[4][8];
    bool ok = memcmp(cur, prev, 64) != 0;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) m[r][c] = cur[c * 4 + r], m[r][c + 4] = r == c;
    for (int i = 0; i < 4 && ok; i++) {  // (Gauss-Jordan, the largest pivot)
        int p = i;
        for (int r = i + 1; r < 4; r++) if (fabs(m[r][i]) > fabs(m[p][i])) p = r;
        if (m[p][i] == 0) { ok = false; break; }
        for (int c = 0; c < 8; c++) { double t = m[i][c]; m[i][c] = m[p][c], m[p][c] = t; }
        double d = 1 / m[i][i];
        for (int c = 0; c < 8; c++) m[i][c] *= d;
        for (int r = 0; r < 4; r++) {
            double k = m[r][i];
            if (r != i) for (int c = 0; c < 8; c++) m[r][c] -= k * m[i][c];
        }
    }
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            double v = 0;
            for (int k = 0; k < 4; k++) v += prev[k * 4 + r] * m[k][c + 4];
            o[c * 4 + r] = ok ? (float)v : r == c;
        }
}

// Called for each draw with its program: true when this draw was the game's copy into its shown image and FSR 2 did
// it instead (the draw is then skipped)
static bool fsr2_copy(Prog *pr) {
    extern uint64_t vk_frame_counter(void);
    uint64_t f = vk_frame_counter();
    NvnTexture *dst = st.rt.color[0];
    TexBackend *db = dst ? dst->backend : NULL;
    // (once a frame: FSR has resolved this frame's scene already - #175, the Bag menu: its full-screen background drawn
    // unblended into the shown image afterwards, from a mipmapped picture whose blurred levels it reads, went through
    // FSR as a second "copy" and showed as a mosaic of mip 0's stale squares. A copy's source has one level)
    static uint64_t fg_frame = ~0ull;
    const bool fg = vk_fg_wants_motion(), only = taa_kind() == TAA_GAME;  // (only: nothing but the motion for vk_fg_motion)
    if ((only ? fg_frame : fsr2_ok_frame) == f) return false;
    if (!db || st.color_state[0] || !db->presented || mv_frame[0] != f || !mv_depth || !mv_depth->backend) return false;
    NvnTexture *src = frag_tex(pr, 0);
    TexBackend *sb = src ? src->backend : NULL, *zb = mv_depth->backend;
    if (!sb || !sb->image || src == dst || sb->levels > 1 || sb->width != db->width || sb->height != db->height || sb->width != zb->width ||
        sb->height != zb->height || (sb->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT))
        return false;
    // (the shown image drawn in a part too - Dynamic resolution: the game's own copy. The picture and its depth drawn
    // in a part - upscaling: their render size, FSR 2's output the whole shown image.)
    if (db->scalable && (db->ax != db->sx || db->ay != db->sy)) return false;
    uint32_t w = (uint32_t)content_extent((int)sb->width, sb->scalable, sb->sx, sb->ax), h = (uint32_t)content_extent((int)sb->height, sb->scalable, sb->sy, sb->ay);
    if (w != (uint32_t)content_extent((int)zb->width, zb->scalable, zb->sx, zb->ax) || h != (uint32_t)content_extent((int)zb->height, zb->scalable, zb->sy, zb->ay)) {
        if (!only && !fsr2_up_broken && (w != sb->width || zb->sx != zb->ax) && ++fsr2_uneven >= 3)  // (one such frame: a change of size)
            fsr2_up_broken = true, LOG("[fsr2] picture %ux%u and depth drawn at different sizes: upscaling off\n", w, h);
        return false;
    }
    w = mv_part(w, mv_fx), h = mv_part(h, mv_fy);  // (handheld: the picture's part of the images)
    uint32_t ow = mv_part(db->width, mv_fx), oh = mv_part(db->height, mv_fy);
    // The first scene after 30 frames without one (the map, a menu, loading) is drawn whole, the next ones small
    // (vk_taa_render_share): that one is shown by the game's own copy. Resolved too, DLSS built a feature of the whole
    // size for it and another for the next frame, each time the map was closed. (Twice in a row at most: a scene that
    // stays whole is resolved as it is; so is one drawn with a jitter, after a change of the render resolution in F1)
    static int whole;
    bool jittered = fsr2_jit_frame == f && (fsr2_jx != 0 || fsr2_jy != 0);
    if (only) {
    } else if (w < ow || h < oh) whole = 0;
    else if (whole < 2 && !jittered && taa_share_wanted() < 1) {
        whole++, fsr2_ok_frame = f;
        return false;
    }
    vk_end_pass();
    // (Dynamic: images for the largest share, the scene in their top-left part. Made again at each step they would stall)
    const bool dynamic = !only && vk_taa_dynamic();
    const uint32_t iw = dynamic ? ow : w, ih = dynamic ? oh : h;
    TexBackend *mvb = fsr2_image(0, VK_FORMAT_R16G16_SFLOAT, iw, ih, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    TexBackend *rb = fsr2_image(1, VK_FORMAT_R8_UNORM, iw, ih, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    TexBackend *ob = only ? NULL : fsr2_image(2, VK_FORMAT_R8G8B8A8_UNORM, ow, oh, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!mvb || !rb || (!ob && !only)) return false;
    static const VkComponentMapping id = {0};
    VkImageView zv = vk_image_view(zb, VK_IMAGE_VIEW_TYPE_2D, zb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView sv = vk_image_view(zb, VK_IMAGE_VIEW_TYPE_2D, zb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_STENCIL_BIT);
    VkImageView cv = vk_image_view(sb, VK_IMAGE_VIEW_TYPE_2D, sb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!zv || !sv || !cv) return false;
    // ---- the motion vectors and the reactive mask
    static VkPipelineLayout layout;
    static VkDescriptorSetLayout dsl;
    static VkPipeline pipe;
    if (!pipe) {
        VkDescriptorSetLayoutBinding bd[3] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bd};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &dsl));
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &layout));
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("post.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("fsr2_mv.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba[2] = {{.colorWriteMask = 0xF}, {.colorWriteMask = 0xF}};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 2,
                                                   .pAttachments = cba};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
        VkFormat fmts[2] = {VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8_UNORM};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 2,
                                            .pColorAttachmentFormats = fmts};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                           .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                           .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = layout};
        VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipe));
    }
    // camera cuts (another view: a scene change, a cutscene's cut) start FSR 2's history again
    bool reset = mv_frame[1] + 1 != f || (!only && fsr2_hist_frame + 1 != f);
    {
        const float *a = mv_vp[0], *b = mv_vp[1];  // (the view axis: w's row of the projection x view)
        float la = sqrtf(a[3] * a[3] + a[7] * a[7] + a[11] * a[11]), lb = sqrtf(b[3] * b[3] + b[7] * b[7] + b[11] * b[11]);
        if (la > 0 && lb > 0 && (a[3] * b[3] + a[7] * b[7] + a[11] * b[11]) / (la * lb) < 0.95f) reset = true;
    }
    static float react[2] = {-1, -1};
    if (react[0] < 0) {
        react[0] = ENV("LARECOMP_FSR2_REACT_CHAR") ? (float)atof(ENV("LARECOMP_FSR2_REACT_CHAR")) : 0.8f;
        react[1] = ENV("LARECOMP_FSR2_REACT_FOLIAGE") ? (float)atof(ENV("LARECOMP_FSR2_REACT_FOLIAGE")) : 0.2f;
    }
    float u[24];
    reproject(mv_vp[0], reset ? mv_vp[0] : mv_vp[1], u);
    u[16] = fsr2_jx, u[17] = fsr2_jy, u[18] = 1.0f / w, u[19] = 1.0f / h;
    u[20] = react[0], u[21] = react[1], u[22] = u[23] = 0;
    VkCommandBuffer cb = vk_cmd();
    if (g_gpuprof_frame) gp_mark(cb, "motion vectors %ux%u", w, h);
    vk_full_barrier(cb);
    // The jitter moves the scene right and down by up to a pixel (fsr2_frame_jitter): past half of one, nothing is drawn
    // on the centres of the first column / row, which kept what was there before. They take the next one's picture.
    if (jittered && (fsr2_jx > 0.5f || fsr2_jy > 0.5f) && w > 1 && h > 1) {
        TexBackend *im[2] = {sb, zb};
        for (int i = 0; i < 2; i++) {
            VkImageCopy e[2];
            uint32_t n = 0;
            VkImageSubresourceLayers l = {im[i]->aspect, 0, 0, 1};
            if (fsr2_jx > 0.5f) e[n++] = (VkImageCopy){l, {1, 0, 0}, l, {0, 0, 0}, {1, h, 1}};
            if (fsr2_jy > 0.5f) e[n++] = (VkImageCopy){l, {0, 1, 0}, l, {0, 0, 0}, {w, 1, 1}};
            for (uint32_t k = 0; k < n; k++) {
                rec_CmdCopyImage(cb, im[i]->image, VK_IMAGE_LAYOUT_GENERAL, im[i]->image, VK_IMAGE_LAYOUT_GENERAL, 1, &e[k]);
                vk_full_barrier(cb);  // (the corner: the row's copy reads the column's)
            }
        }
    }
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkSampler near = vk_default_sampler(false);
    VkDescriptorImageInfo ii[2] = {{near, zv, VK_IMAGE_LAYOUT_GENERAL}, {near, sv, VK_IMAGE_LAYOUT_GENERAL}};
    VkDescriptorBufferInfo bi = ubo_span(vk_transient_copy(u, sizeof u, 256), sizeof u);
    VkWriteDescriptorSet wr[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi}};
    rec_UpdateDescriptorSets(3, wr);
    VkRenderingAttachmentInfo ca[2] = {
        {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(mvb), .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE},
        {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(rb), .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE}};
    VkRenderingInfo rinfo = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                             .colorAttachmentCount = 2, .pColorAttachments = ca};
    rec_CmdBeginRendering(cb, &rinfo);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
    objmv_check(sb, mvb, w, h, true);
    cb = vk_cmd();  // (the check may have submitted the command buffer)
    // DLSS Frame Generation wants the characters' motion with every anti-aliasing; FSR goes on without it (objmv_on)
    TexBackend *full = mvb;
    if (fg && taa_kind() != TAA_DLAA && !only) {
        full = fsr2_image(7, VK_FORMAT_R16G16_SFLOAT, iw, ih, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .extent = {w, h, 1}};
        if (full) rec_CmdCopyImage(cb, mvb->image, VK_IMAGE_LAYOUT_GENERAL, full->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c), vk_full_barrier(cb);
    }
    TexBackend *own = fg && full && !reset && objmv_plants() == 2 ? fsr2_image(8, VK_FORMAT_R16G16_SFLOAT, iw, ih, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) : NULL;
    if (own) fg_plants_pipe(NULL, NULL);  // (built with the engine's first ones, not at the first plant)
    TexBackend *to = full;  // DLSS Frame Generation's: with the plants', which the upscaler and the built-in engine go on without
    const bool plants = full && objmv_replay(full, zv, w, h, own, u);  // (DLAA: the characters' own motion over the camera's)
    if (plants && full == mvb && !only) {
        to = fsr2_image(7, VK_FORMAT_R16G16_SFLOAT, iw, ih, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .extent = {w, h, 1}};
        if (to) rec_CmdCopyImage(cb, mvb->image, VK_IMAGE_LAYOUT_GENERAL, to->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c), vk_full_barrier(cb);
    }
    vk_full_barrier(cb);
    objmv_check(sb, mvb, w, h, false);
    if (fg && full) {
        VkFgMotion m = {.frame = f, .depth = zv, .mv = full, .mv_dlss = to ? to : full, .w = w, .h = h, .iw = iw, .ih = ih, .dynamic = dynamic, .ow = ow, .oh = oh,
                        .vp = mv_vp[0], .jx = fsr2_jx, .jy = fsr2_jy, .reset = reset};
        // (a cut's motion is left at none, as FSR's)
        memcpy(m.to_prev, u, sizeof m.to_prev);
        reproject(reset ? mv_vp[0] : mv_vp[1], mv_vp[0], m.to_cur);
        vk_fg_motion(&m);
        if (plants && to) fg_plants(to, own, zv, sv, u, w, h, ow, oh);  // (after it: it has read mv by now, which can be the same image)
        fg_frame = f;
        ss_forget();  // (a compute pass: the next draw sets its own again)
    }
    if (only) return false;
    cb = vk_cmd();
    // ---- FSR 2
    static uint64_t last_ns;
    uint64_t now = plat_now_ns();
    float dt = last_ns ? (float)((now - last_ns) / 1e6) : 16.7f;
    last_ns = now;
    const float *m = mv_vp[0];
    float p11 = sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]);  // (the projection's y scale: the y row's length)
    // the near plane: z = pa * w + pb, and there z = w. (m[14] alone has the camera's position in it: 0.094 to 0.118 for 0.1)
    float ww = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
    float pa = ww > 0 ? (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / ww : 0, pb = m[14] - pa * m[15];
    VkFsr2Frame fr = {.color = sb->image, .depth = zb->image, .mv = mvb->image, .reactive = rb->image, .out = ob->image,
                      .color_view = cv, .depth_view = zv, .mv_view = post_view(mvb), .reactive_view = post_view(rb), .out_view = post_view(ob),
                      .color_format = sb->format, .depth_format = zb->format, .out_format = VK_FORMAT_R8G8B8A8_UNORM,
                      .w = w, .h = h, .ow = ow, .oh = oh, .cw = sb->width, .ch = sb->height, .jx = fsr2_jx, .jy = fsr2_jy, .dt_ms = fminf(fmaxf(dt, 1), 100),
                      .near_z = pa < 1 && pb > 0 ? pb / (1 - pa) : 0.1f, .fov_y = p11 > 0 ? 2 * atanf(1 / p11) : 1.0f, .sharpness = 0, .reset = reset,
                      .iw = mvb->width, .ih = mvb->height, .dynamic = dynamic};
    // DLAA, FSR 3.1 when chosen and its DLL loads, else FSR 2; a switch between them starts the history again (each has its own)
    int kind = taa_kind();
    static int last_kind;
    if (kind != last_kind) fr.reset = true, last_kind = kind;
    if (g_gpuprof_frame) gp_mark(cb, "%s %ux%u -> %ux%u", kind == TAA_DLAA ? "DLSS" : "FSR", w, h, ow, oh);
    const int gp_before = gp_n;  // (FSR 3.1's passes add rows of their own, in sec)
    VkCommandBuffer sec = fsr2_cmd();
    bool ok = kind == TAA_DLAA ? vk_dlaa_record(g_vk.dev, sec, &fr)
              : kind == TAA_FSR4 ? vk_fsr4_record(g_vk.phys, g_vk.dev, sec, &fr)
              : kind == TAA_FSR3 ? vk_fsr3_record(g_vk.phys, g_vk.dev, sec, &fr) : vk_fsr2_record(g_vk.phys, g_vk.dev, sec, &fr);
    VK_CHECK(vkEndCommandBuffer(sec));
    if (!ok) {
        gp_n = gp_before;  // (rows of a command buffer that never runs: the report would wait for them)
        // (a failed dispatch: its first commands - clearing its images - go with sec, never executed. A new context for
        // the next frame, the old one gone only now that sec is ended; nothing to do without one, or for DLSS)
        if (kind == TAA_FSR2) vk_fsr2_destroy(g_vk.dev);
        if (kind == TAA_FSR3) vk_fsr3_destroy(g_vk.dev);
        if (kind == TAA_FSR4) vk_fsr4_destroy(g_vk.dev);
        return false;
    }
    // (the shown image's first pass this frame is now the HUD's: a target's first pass in a frame clears it -
    // renderer_texture_frame_fresh - which would wipe the copy below. Taken as done here.)
    renderer_texture_frame_fresh(dst), renderer_texture_level_fresh(dst), renderer_texture_first_write(dst);
    rec_CmdExecuteCommands(cb, 1, &sec);
    if (g_gpuprof_frame) gp_mark(cb, "upscaled picture's copy %ux%u", ow, oh);
    vk_full_barrier(cb);
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .extent = {ow, oh, 1}};
    rec_CmdCopyImage(cb, ob->image, VK_IMAGE_LAYOUT_GENERAL, db->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
    {   // (debug) LARECOMP_FSR2_DUMP=<frame>: its inputs and output that frame -> build/fsr2_*.png
        static long at = -2;
        if (at == -2) at = ENV("LARECOMP_FSR2_DUMP") ? atol(ENV("LARECOMP_FSR2_DUMP")) : -1;
        if (at >= 0 && f == (uint64_t)at) {
            renderer_save_texture_tex(sb, "build/fsr2_in.png");
            renderer_save_texture_tex(mvb, "build/fsr2_mv.png");
            renderer_save_texture_tex(rb, "build/fsr2_react.png");
            renderer_save_texture_tex(ob, "build/fsr2_out.png");
        }
    }
    static int nlog, nlog2;
    static uint32_t last_w;  // (and each change of the render size, Dynamic's first ones)
    if (nlog++ < 3 || (w != last_w && (!dynamic || nlog2++ < 50)))
        LOG("[%s] frame %llu: %ux%u -> %ux%u, jitter %.3f %.3f%s\n", kind == TAA_DLAA ? "dlaa" :
            kind == TAA_FSR4 ? "fsr4" : kind == TAA_FSR3 ? "fsr3" : "fsr2",
            (unsigned long long)f, w, h, ow, oh, fsr2_jx, fsr2_jy, fr.reset ? ", reset" : "");
    last_w = w;
    fsr2_ok_frame = fsr2_hist_frame = f, fsr2_uneven = 0;
    return true;
}

// A full-screen pipeline of pv_resolve: frag (a built-in shader) reading nimg sampled images (+ a uniform buffer at
// binding nimg) into nfmt colour targets
static VkPipeline pv_pipeline(const char *frag, int nimg, bool ubo, const VkFormat *fmts, int nfmt, VkDescriptorSetLayout *dsl,
                              VkPipelineLayout *layout) {
    VkDescriptorSetLayoutBinding bd[4];
    int nb = 0;
    for (int i = 0; i < nimg; i++) bd[nb++] = (VkDescriptorSetLayoutBinding){(uint32_t)i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    if (ubo) bd[nb++] = (VkDescriptorSetLayoutBinding){(uint32_t)nimg, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = (uint32_t)nb, .pBindings = bd};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, dsl));
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = dsl};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, layout));
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(frag), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba[2] = {{.colorWriteMask = 0xF}, {.colorWriteMask = 0xF}};
    VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               .attachmentCount = (uint32_t)nfmt, .pAttachments = cba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    fullscreen_vertex_dyn(dyn, &ndyn, 3);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = (uint32_t)nfmt,
                                        .pColorAttachmentFormats = fmts};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = *layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    return p;
}

// draws pipe's full-screen triangle into the w x h targets (keep: over what they hold)
static void pv_draw(VkCommandBuffer cb, VkPipeline pipe, VkPipelineLayout layout, VkDescriptorSet set, const VkImageView *views, int n,
                    uint32_t w, uint32_t h, bool keep) {
    VkRenderingAttachmentInfo ca[2];
    for (int i = 0; i < n; i++)
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = views[i],
                                            .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = keep ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo rinfo = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                             .colorAttachmentCount = (uint32_t)n, .pColorAttachments = ca};
    rec_CmdBeginRendering(cb, &rinfo);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
}

static void pv_set_images(VkDescriptorSet set, const VkImageView *views, int n, const VkDescriptorBufferInfo *ubo) {
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet wr[4];
    VkSampler near = vk_default_sampler(false);
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){near, views[i], VK_IMAGE_LAYOUT_GENERAL};
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = (uint32_t)i,
                                       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i]};
    }
    if (ubo)
        wr[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = (uint32_t)n,
                                       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = ubo};
    rec_UpdateDescriptorSets((uint32_t)n + (ubo ? 1 : 0), wr);
}

// (CMD_SET_RENDER_TARGETS) the menu is leaving the character's image: DLSS resolves it now, before the scene's
// passes reuse the depth and before the menu draws it
static void pv_resolve(void) {
    extern uint64_t vk_frame_counter(void);
    uint64_t f = vk_frame_counter();
    pv_cur.done = true;
    NvnTexture *t = pv_cur.tex, *d = pv_cur.depth;
    TexBackend *cb = t ? t->backend : NULL, *zb = d ? d->backend : NULL;
    if (!cb || !cb->image || !zb || !zb->image || (pv_cur.vp[15] == 0 && pv_cur.vp[11] == 0 && pv_cur.vp[3] == 0)) return;
    uint32_t w = cb->width, h = cb->height;
    {
        static int said;
        if (pv_cur.mixed && !said++) LOG("[dlaa] clothing screen: the character's parts drawn with other model matrices (motion from the first)\n");
    }
    // a cut (another view) or a frame without the image starts its history again
    bool reset = pv_last_frame + 1 != f || pv_ok_frame + 1 != f;
    {
        const float *a = pv_cur.vp, *b = pv_last_vp;
        float la = sqrtf(a[3] * a[3] + a[7] * a[7] + a[11] * a[11]), lb = sqrtf(b[3] * b[3] + b[7] * b[7] + b[11] * b[11]);
        if (!(la > 0 && lb > 0) || (a[3] * b[3] + a[7] * b[7] + a[11] * b[11]) / (la * lb) < 0.95f) reset = true;
    }
    float u[20];
    reproject(pv_cur.vp, reset ? pv_cur.vp : pv_last_vp, u);
    bool jittered = pv_ok_frame + 1 == f;  // (pv_note: its draws took this frame's jitter)
    float jx = jittered ? fsr2_jx : 0, jy = jittered ? fsr2_jy : 0;
    u[16] = jx, u[17] = jy, u[18] = 1.0f / w, u[19] = 1.0f / h;
    memcpy(pv_last_vp, pv_cur.vp, 64);
    pv_last_frame = f;
    vk_end_pass();
    TexBackend *mvb = fsr2_image(3, VK_FORMAT_R16G16_SFLOAT, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    TexBackend *alb = fsr2_image(4, VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    TexBackend *oc = fsr2_image(5, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, VK_IMAGE_USAGE_STORAGE_BIT);
    TexBackend *oa = fsr2_image(6, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, VK_IMAGE_USAGE_STORAGE_BIT);
    if (!mvb || !alb || !oc || !oa) return;
    static const VkComponentMapping id = {0};
    VkImageView zv = vk_image_view(zb, VK_IMAGE_VIEW_TYPE_2D, zb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView cv = post_view(cb);
    if (!zv || !cv) return;
    static VkPipeline prep, comb;
    static VkPipelineLayout prep_l, comb_l;
    static VkDescriptorSetLayout prep_d, comb_d;
    if (!prep) {
        VkFormat f1[2] = {VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
        prep = pv_pipeline("pv_prep.frag", 2, true, f1, 2, &prep_d, &prep_l);
    }
    static VkFormat comb_fmt;
    if (!comb || comb_fmt != cb->format) {  // (sRGB or not: the image's own format, once each)
        VkFormat f2[1] = {cb->format};
        comb = pv_pipeline("pv_combine.frag", 2, false, f2, 1, &comb_d, &comb_l);
        comb_fmt = cb->format;
    }
    // ---- the motion vectors and the alpha picture
    VkCommandBuffer c = vk_cmd();
    vk_full_barrier(c);
    VkDescriptorSet s1 = vk_alloc_set(prep_d);
    VkDescriptorBufferInfo bi = ubo_span(vk_transient_copy(u, sizeof u, 256), sizeof u);
    VkImageView in1[2] = {zv, cv}, out1[2] = {post_view(mvb), post_view(alb)};
    pv_set_images(s1, in1, 2, &bi);
    pv_draw(c, prep, prep_l, s1, out1, 2, w, h, false);
    vk_full_barrier(c);
    // ---- DLSS: the colour, then the alpha (features 1 and 2: histories of their own)
    static uint64_t last_ns;
    uint64_t now = plat_now_ns();
    float dt = last_ns ? (float)((now - last_ns) / 1e6) : 16.7f;
    last_ns = now;
    VkFsr2Frame fr = {.color = cb->image, .depth = zb->image, .mv = mvb->image, .reactive = mvb->image, .out = oc->image,
                      .color_view = cv, .depth_view = zv, .mv_view = post_view(mvb), .reactive_view = post_view(mvb),
                      .out_view = post_view(oc), .color_format = cb->format, .depth_format = zb->format,
                      .out_format = VK_FORMAT_R16G16B16A16_SFLOAT, .w = w, .h = h, .ow = w, .oh = h, .cw = cb->width, .ch = cb->height, .iw = w, .ih = h, .jx = jx, .jy = jy,
                      .dt_ms = fminf(fmaxf(dt, 1), 100), .near_z = 0.1f, .fov_y = 1.0f, .reset = reset, .slot = 1};
    VkCommandBuffer sec = fsr2_cmd();
    bool ok = vk_dlaa_record(g_vk.dev, sec, &fr);
    fr.color = alb->image, fr.color_view = post_view(alb), fr.color_format = VK_FORMAT_R8G8B8A8_UNORM;
    fr.out = oa->image, fr.out_view = post_view(oa), fr.slot = 2;
    ok = ok && vk_dlaa_record(g_vk.dev, sec, &fr);
    VK_CHECK(vkEndCommandBuffer(sec));
    if (!ok) {  // (not resolved: its next frame takes no jitter. A feature made just now was made in sec, which never runs)
        vk_dlaa_drop(1), vk_dlaa_drop(2);
        return;
    }
    rec_CmdExecuteCommands(c, 1, &sec);
    vk_full_barrier(c);
    // ---- back into the character's image
    VkDescriptorSet s2 = vk_alloc_set(comb_d);
    VkImageView in2[2] = {post_view(oc), post_view(oa)};
    pv_set_images(s2, in2, 2, NULL);
    pv_draw(c, comb, comb_l, s2, &cv, 1, w, h, false);
    vk_full_barrier(c);
    pv_ok_frame = f;
    static int nlog;
    if (nlog++ < 3) LOG("[dlaa] clothing screen's character resolved: frame %llu, %ux%u, jitter %.3f %.3f%s\n",
                        (unsigned long long)f, w, h, jx, jy, reset ? ", reset" : "");
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        rec_CmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
// post_area_w / _h (> 0): only that top-left part of dst (Dynamic resolution: the contents' part)
static uint32_t post_area_w, post_area_h;
// (g_vk.smaa_stencil) a stencil image at w x h for SMAA's edge mask (kept until the size changes; NULL: none usable)
static TexBackend *smaa_stencil_image(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    static TexBackend img;
    static bool unusable;
    TexBackend *d = &img;
    if (unusable) return NULL;
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        static const VkFormat cand[3] = {VK_FORMAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        VkFormat f = VK_FORMAT_UNDEFINED;
        for (int i = 0; i < 3 && !f; i++) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(g_vk.phys, cand[i], &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) f = cand[i];
        }
        if (!f) { unusable = true; LOG("[vk] SMAA stencil: no stencil format, off\n"); return NULL; }
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return NULL; }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1; d->samples = 1;
        d->aspect = f == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, d->image, d->aspect);
        LOG("[vk] SMAA stencil image %ux%u format %d\n", w, h, f);
    }
    return d;
}

static void post_pass_ex(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                         bool clear, TexBackend *sten, int kind);
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    post_pass_ex(cb, fs, srcs, n, dst, pc, clear, NULL, 0);
}
// sten / kind (g_vk.smaa_stencil): kind 1 clears sten and writes 1 where the pass draws, kind 2 draws only there
static const float *post_pc_big;  // (GTAO) 32 floats pushed instead of pc's 8
static bool post_mips_last;  // (water) input 3 sampled with its mip levels (the others: level 0 only)
static bool post_nearest_first;  // (SSPR's hash) input 0 can't be filtered: its format is an integer one
static VkSampler post_mip_sampler(void) {
    static VkSampler s;
    if (!s) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                                  .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = VK_LOD_CLAMP_NONE};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
    }
    return s;
}
static void post_pass_ex(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                         bool clear, TexBackend *sten, int kind) {
    if (!sten && kind < 3) kind = 0;
    uint32_t aw = post_area_w && post_area_w < dst->width ? post_area_w : dst->width;
    uint32_t ah = post_area_h && post_area_h < dst->height ? post_area_h : dst->height;
    // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    VkPipeline pipe = post_pipeline_kind(fs, kind, sten ? sten->format : VK_FORMAT_UNDEFINED,
                                         dst->format == VK_FORMAT_R8G8B8A8_UNORM ? VK_FORMAT_UNDEFINED : dst->format);
    vk_full_barrier(cb);
    if (g_gpuprof_frame) gp_mark(cb, "post %s %ux%u of %ux%u", fs, aw, ah, dst->width, dst->height);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : kind >= 3 ? VK_ATTACHMENT_LOAD_OP_LOAD
                                            : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {aw, ah}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    VkRenderingAttachmentInfo sa = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (kind == 1 || kind == 2) {  // (the SMAA stencil kinds; 3 has none)
        static const VkComponentMapping id = {0};
        sa.imageView = vk_image_view(sten, VK_IMAGE_VIEW_TYPE_2D, sten->format, 0, 1, 0, 1, id, sten->aspect);
        sa.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        sa.loadOp = kind == 1 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        sa.storeOp = kind == 1 ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ri.pStencilAttachment = &sa;
    }
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[POST_IN];
    VkWriteDescriptorSet w[POST_IN];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){post_mips_last && i == 3 ? post_mip_sampler() : vk_default_sampler(i != 5 && !(post_nearest_first && i == 0)), srcs[i],
                                        VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    rec_UpdateDescriptorSets((uint32_t)n, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {aw, ah}};  // (the viewport stays the whole image: gl_FragCoord is the pixel)
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    if (post_pc_big) rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128, post_pc_big);
    else rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
}

// textures.c lm_smooth, between frames: the lightmap smoothing (shaders.c lightmap_smooth.frag) from src's level 0
// into dst's (an RGBA8 image of the same size), in the frame's command buffer
void vk_lightmap_smooth_pass(TexBackend *src, TexBackend *dst, float sigma_s, float sigma_r) {
    static const VkComponentMapping id = {0};
    VkImageView v = vk_image_view(src, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    float pc[8] = {vk_format_is_srgb(src->format) ? 1.0f : 0.0f, sigma_s, sigma_r, 0, 0, 0, 0, 0};
    uint32_t aw = post_area_w, ah = post_area_h;
    const float *big = post_pc_big;
    post_area_w = post_area_h = 0, post_pc_big = NULL;
    post_pass(vk_cmd(), "lightmap_smooth.frag", &v, 1, dst, pc, false);
    post_area_w = aw, post_area_h = ah, post_pc_big = big;
}

// ================================================================== GTAO (ambient occlusion)
// Pokémon Z-A draws no screen-space ambient occlusion. Its frame is deferred: the G-buffer, then one lighting pass
// (fragment shader GTAO_LIGHTING) that reads the scene depth (its texture 1) and rebuilds each pixel's world position as
// ndc.x * c12 + ndc.y * c13 + depth * c14 + c15 (rows of its constant buffer 2 - "cb5" in its GLSL -, divided by w; row
// 19 is the camera's position, rows 20 / 21 hold the tangents of half the field of view). Just before the first
// lighting draw of a frame: GTAO (shaders.c gtao.frag, after XeGTAO) from that depth into a half-size image, then a
// depth-aware filter; when the lighting pass ends (the next begin_pass), the result - upsampled with depth weights -
// multiplies its target: the lit image, before the sky, transparents, fog, effects and the HUD. Off by default (F1 >
// Ambient occlusion). Test switches: LARECOMP_GTAO=<0-3> (the level), _RADIUS (metres, 1.5), _INTENSITY (the factor,
// 0.85 at 100%), _FLIPY (ndc y sign, -1), _FROM=<frame> (on from that frame: A/B in one run), _DEBUG (1 the AO alone,
// 2 the normals, 3 distance bands).
// (fx / fy: the part of the images the lighting draws - its viewport -, as fractions of them: gtao_content)
// (ready: the frame, + 1, whose main view these are of; dtex, cam: that view - its depth and its camera's rows 12 to 15;
// texel: a texel of hdep's image and of ao's, as shares of their width and height)
static struct { bool pending, half_depth, lean; float view[32]; NvnTexture *target, *dtex; VkImageView ao, depth, hdep; uint64_t frame, ready; float pc[32], fx, fy, cam[16], texel[4]; } gtao;

// The part of an image of the scene's size (tb) that holds the picture, in texels: its top-left part under DLSS, FSR or
// Dynamic resolution (the render scale), and in handheld mode, where Z-A draws 1280x720 into its 1920x1080 targets (the
// lighting's viewport, gtao.fx / fy). To GTAO, SSGI and the water passes this is the whole picture: uv 0..1 is the
// screen the camera's constants are for. Taken over the whole image, every position came out as if the scene filled only
// that corner of the screen - distances skewed, the effects' reach on screen off -, and at DLSS 50% three quarters of
// the texels shaded were never shown (an RTX 4070 at 4K: SSGI 5.9 ms).
static void gtao_content(const TexBackend *tb, uint32_t *w, uint32_t *h) {
    int cw = content_extent((int)tb->width, tb->scalable, tb->sx, tb->ax), ch = content_extent((int)tb->height, tb->scalable, tb->sy, tb->ay);
    long rw = lroundf(cw * gtao.fx), rh = lroundf(ch * gtao.fy);
    *w = rw < 1 ? 1 : (uint32_t)rw, *h = rh < 1 ? 1 : (uint32_t)rh;
}

// GTAO's and SSGI's rays: slices a pixel and steps along each (prj.w: slices + steps / 100), and which noise pattern
// turns them (prm.w). While DLSS or FSR resolves the scene - an average of its last frames -, half the slices (2 of 3), turned
// on another pattern each frame: the same rays over two frames, at half the cost. Otherwise all of them, always on the
// same pattern (one that changes, with nothing averaging it, flickered). LARECOMP_GTAO_TEMPORAL=0: always so
static void ray_budget(int slices, int steps, float *rays, float *pattern) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_GTAO_TEMPORAL") || atoi(getenv("LARECOMP_GTAO_TEMPORAL")) != 0;
    uint64_t f = vk_frame_counter();
    bool avg = on && fsr2_hist_frame != ~0ull && fsr2_hist_frame + 2 > f;
    *rays = (float)(avg ? (slices + 1) / 2 : slices) + steps / 100.0f;
    *pattern = avg ? (float)(f & 63) : 0;
}

// This frame's jitter as a share of the picture's width and height; false: none
static bool scene_jitter(float *u, float *v) {
    if (fsr2_jit_frame != vk_frame_counter() || !fsr2_scene_w || !fsr2_scene_h || (fsr2_jx == 0 && fsr2_jy == 0)) return false;
    *u = fsr2_jx / (float)fsr2_scene_w, *v = fsr2_jy / (float)fsr2_scene_h;
    return true;
}

// The marches' far taps from smaller copies beside the half-size images (shaders.c gtao_common, pyr_*). The images and
// the part drawn for iw x ih and hw x hh of it. LARECOMP_AO_PYRAMID=0: the half size for every tap
static bool pyr_on(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_AO_PYRAMID") || atoi(ENV("LARECOMP_AO_PYRAMID")) != 0;
    return on;
}
static TexBackend *pyr_image(int slot, uint32_t iw, uint32_t ih, VkFormat f) { return post_image_f(slot, iw + (iw + 1) / 2, ih + 4, f); }
static void pyr_area(uint32_t hw, uint32_t hh) { post_area_w = hw + (hw + 1) / 2, post_area_h = hh + 3; }

static float gtao_env(const char *name, float def) {
    const char *v = getenv(name);  // (not ENV(): its cache is per call site, and this one serves several names)
    return v ? (float)atof(v) : def;
}

// The effects' passes in the camera's own axes (shaders.c view_common). LARECOMP_FX_LEAN=<bits>: which of them, the ones
// before for the rest
enum { FX_AO = 1, FX_AO_BLUR, FX_GI, FX_GI_END, FX_APPLY, FX_LIT11 };
static bool fx_lean(int b) {
    static int on = -2;
    if (on == -2) on = ENV("LARECOMP_FX_LEAN") ? atoi(ENV("LARECOMP_FX_LEAN")) : -1;
    return on >> b & 1;
}
// Their constants (x, y, z, ray, sz) from gtao.pc's rows, for a picture of cw x ch. false: a camera whose axes aren't at
// right angles, or one without a far plane (no distance for the sky) - the passes of before
static bool view_camera(float *v, const float *m, uint32_t cw, uint32_t ch) {
    double ax[3][3], len[3], c[3], cx = 0, cy = 0, xy = 0;
    if (!(m[15] >= 1e-7f)) return false;
    for (int i = 0; i < 3; i++) ax[0][i] = m[i], ax[1][i] = m[22] * m[4 + i], c[i] = (double)m[12 + i] - (double)m[16 + i] * m[15];
    for (int k = 0; k < 2; k++) {
        len[k] = sqrt(ax[k][0] * ax[k][0] + ax[k][1] * ax[k][1] + ax[k][2] * ax[k][2]);
        if (!(len[k] > 1e-6)) return false;
        for (int i = 0; i < 3; i++) ax[k][i] /= len[k];
    }
    for (int i = 0; i < 3; i++) cx += c[i] * ax[0][i], cy += c[i] * ax[1][i], xy += ax[0][i] * ax[1][i];
    for (int i = 0; i < 3; i++) ax[2][i] = c[i] - cx * ax[0][i] - cy * ax[1][i];
    len[2] = sqrt(ax[2][0] * ax[2][0] + ax[2][1] * ax[2][1] + ax[2][2] * ax[2][2]);
    if (!(fabs(len[2] - 1) < 1e-3) || !(fabs(xy) < 1e-3)) return false;
    memset(v, 0, 32 * sizeof *v);
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 3; i++) v[k * 4 + i] = (float)(ax[k][i] / (k == 2 ? len[2] : 1));
    v[3] = (float)(2 * len[0] / cw), v[7] = (float)(2 * len[1] / ch);
    v[12] = (float)(cx - len[0]), v[13] = (float)(cy - len[1]), v[14] = m[11], v[15] = m[15];
    v[16] = (float)cw, v[17] = (float)ch, v[18] = (float)((cw + 1) / 2), v[19] = (float)((ch + 1) / 2);
    return true;
}

// F1 > Ambient occlusion (ambient_occlusion: 0 off, 1 low, 2 medium, 3 high; LARECOMP_GTAO=<0-3> overrides it)
static int gtao_level(void) {
    static int env = -2;  // (read once: it is asked on every draw, and getenv is slow on Windows)
    if (env == -2) { const char *e = getenv("LARECOMP_GTAO"); env = e ? atoi(e) : -1; }
    int l = env >= 0 ? env : g_settings.gtao;
    return l < 0 ? 0 : l > 3 ? 3 : l;
}
static bool gtao_on(void) { return gtao_level() > 0; }

// Screen-space indirect light (SSGI: ssgi_apply below): one bounce of the game's light from what is on screen, onto the
// lit image after the AO. F1 > Indirect light (LARECOMP_SSGI=<0-3>: off, 2 / 3 / 4 slices) and its strength
// (_STRENGTH, 1 = 100%: one physical bounce), _RADIUS (metres, 4),
// _DEBUG=1 (the bounce light alone).
static struct { VkImageView albedo, normals; } ssgi;
static VkImageView water_probe;  // (gtao_before_lighting: the lighting's reflection cube, for water_apply_pending)
static int ssgi_level(void) {  // (F1 > Indirect light; LARECOMP_SSGI=<0-3> overrides it)
    static int env = -2;  // (read once: asked on every draw)
    if (env == -2) { const char *e = getenv("LARECOMP_SSGI"); env = e ? atoi(e) : -1; }
    int l = env >= 0 ? env : g_settings.ssgi;
    return l < 0 ? 0 : l > 3 ? 3 : l;
}
static bool ssgi_on(void) { return ssgi_level() > 0; }
static bool water_on(void);  // (water reflections: below)
static bool contact_on(void);  // (contact shadows: below)
static bool light_alt(void);
static bool mat4_inverse(const float *f, double r[4][4]);
static int lit_known;  // (are the lighting's reflections ones lit_twin can change: 1 yes, -1 not, 0 none seen yet)

// The lighting shader's texture i: its pool entry (as texture_info resolves it), or NULL
static NvnTexEntry *gtao_tex_entry(ShaderInfo *si, int i) {
    if (!si || i < 0 || i >= si->ntex) return NULL;
    int slot = ((int)si->tex[i].handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[1][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
    return e->tex ? e : NULL;
}

// The deferred lighting pass, in any of its variants (the game swaps in others while a Pokémon is sent out, while a
// move's effects play...): GTAO_LIGHTING, or a fragment shader with 10+ textures whose first two are one and the same
// depth texture (the scene depth, read twice) and a camera in constant buffer 2. Decided once per shader.
static bool gtao_is_lighting(Prog *pr) {
    if (g_cur_fs_hash == GTAO_LIGHTING) return true;
    if (!(gtao_on() || ssgi_on() || water_on() || contact_on() || taa_kind() != TAA_GAME) || !pr || !pr->fi || pr->fi->ntex < 10 || !st.program) return false;
    static uint64_t known[64]; static bool verdict[64]; static int nk;
    uint64_t fs = st.program->stages[1].code_addr;
    for (int i = 0; i < nk; i++) if (known[i] == fs) return verdict[i];
    NvnTexEntry *a = gtao_tex_entry(pr->fi, 0), *b = gtao_tex_entry(pr->fi, 1);
    bool v = a && b && a->tex == b->tex && renderer_format_is_depth(a->tex->format) && a->tex->backend &&
             ((TexBackend *)a->tex->backend)->scalable && st.ubuf[1][2].addr && st.ubuf[1][2].size >= 22 * 16;
    if (nk < 64) { known[nk] = fs; verdict[nk++] = v; }
    if (v) LOG("[gtao] lighting variant fs %016llx (%d textures)\n", (unsigned long long)g_cur_fs_hash, pr->fi->ntex);
    return v;
}

// The picture's part of the lighting's depth de (cw x ch texels), and gtao.fx / fy, from the lighting draw's viewport and
// the render scale (gtao_content). LARECOMP_GTAO_REGION=0: the whole image, as if it were the picture
static void lighting_region(const NvnTexEntry *de, uint32_t *cw, uint32_t *ch) {
    static int region = -1;
    if (region < 0) region = !ENV("LARECOMP_GTAO_REGION") || atoi(ENV("LARECOMP_GTAO_REGION")) != 0;
    const TexBackend *db = de->tex->backend;
    gtao.fx = gtao.fy = 1;
    const float *vp = st.viewport[0];
    if (region && vp[0] >= 0 && vp[1] >= 0 && vp[2] > 0 && vp[3] > 0 && de->tex->width && de->tex->height) {
        gtao.fx = fminf(1, (vp[0] + vp[2]) / (float)de->tex->width);
        gtao.fy = fminf(1, (vp[1] + vp[3]) / (float)de->tex->height);
    }
    *cw = db->width, *ch = db->height;
    if (region) gtao_content(db, cw, ch);
}

// Before the frame's first lighting draw (outside any pass): GTAO and its filter into post images 6 / 7.
static int g_gtao_half = -1;  // (LARECOMP_GTAO_HALF, below; -1 not read yet)
static void gtao_before_lighting(Prog *pr) {
    extern uint64_t renderer_exec_frame(void);
    uint64_t frame = renderer_exec_frame();
    if (!(gtao_on() || ssgi_on() || water_on())) {  // (the last of them turned off in play: gtao_mark would go on with the last AO)
        gtao.ao = VK_NULL_HANDLE;
        return;
    }
    if (gtao.frame == frame + 1 || frame < (uint64_t)gtao_env("LARECOMP_GTAO_FROM", 0)) return;  // (_FROM: on from that frame - A/B tests)
    gtao.frame = frame + 1;
    NvnTexEntry *de = gtao_tex_entry(pr->fi, 1);
    const Range *cam = &st.ubuf[1][2];
    if (!de || !renderer_format_is_depth(de->tex->format) || !cam->addr || cam->size < 22 * 16) {
        static int nlog;
        if (nlog++ < 3) LOG("[gtao] lighting draw without the depth / camera it expects: skipped\n");
        return;
    }
    VkImageView dv = vk_view(de->tex, &de->view, de->has_view, false, pr->fi->tex[1].type);
    TexBackend *db = de->tex->backend;
    if (!dv || !db) return;
    const float *c = (const float *)(uintptr_t)cam->addr;
    float *pc = gtao.pc;
    memcpy(pc, c + 12 * 4, 16 * sizeof(float));  // m0..m3
    memcpy(pc + 16, c + 19 * 4, 4 * sizeof(float));  // cam
    gtao.half_depth = false;
    uint32_t cw, ch;
    lighting_region(de, &cw, &ch);
    // (iw x ih: the passes' images, made for the whole depth so that a changing render scale doesn't make them again;
    // aw x ah: the part of them used)
    uint32_t iw = (db->width + 1) / 2, ih = (db->height + 1) / 2, aw = (cw + 1) / 2, ah = (ch + 1) / 2;
    pc[20] = gtao_env("LARECOMP_GTAO_RADIUS", 1.5f);
    // F1 > Ambient occlusion strength (ambient_occlusion_strength, percent: 25-100; 100 = 0.85, the look tuned on
    // Lumiose's streets); LARECOMP_GTAO_INTENSITY=<0-2> sets the factor itself
    pc[21] = getenv("LARECOMP_GTAO_INTENSITY") ? gtao_env("LARECOMP_GTAO_INTENSITY", 0.85f) : 0.85f * g_settings.gtao_strength / 100.0f;
    pc[22] = gtao_env("LARECOMP_GTAO_FLIPY", -1.0f);  // (Z-A: ndc y up - screen y down)
    // (DLSS / FSR: the scene was drawn up to a pixel off, fsr2_frame_jitter; its points are where they'd be without it)
    float ju, jv;
    if (scene_jitter(&ju, &jv))
        for (int r = 0; r < 4; r++) pc[12 + r] -= 2 * ju * pc[r] + 2 * jv * pc[22] * pc[4 + r];
    pc[24] = (float)aw; pc[25] = (float)ah; pc[26] = (float)cw; pc[27] = (float)ch;
    pc[28] = fabsf(c[20 * 4 + 0]); pc[29] = fabsf(c[21 * 4 + 1]);  // tan(half fov) x / y
    pc[30] = gtao_env("LARECOMP_GTAO_DEBUG", 0);
    ray_budget(gtao_level() + 1, (gtao_level() + 1) * 2, &pc[31], &pc[23]);  // (slices: 2 / 3 / 4, twice as many steps each)  // (1: the lit image replaced by the AO alone, to check it)
    if (pc[28] <= 0 || pc[29] <= 0) return;
    gtao.depth = dv, gtao.hdep = VK_NULL_HANDLE;
    gtao.dtex = de->tex, gtao.ready = frame + 1;
    gtao.lean = pyr_on() && pc[30] == 0 && view_camera(gtao.view, pc, cw, ch);
    memcpy(gtao.cam, c + 12 * 4, sizeof gtao.cam);
    if (ssgi_on()) {  // (SSGI: the G-buffer's albedo - its sRGB colour target at the depth's size - for ssgi_apply)
        ssgi.albedo = ssgi.normals = VK_NULL_HANDLE;
        NvnTexEntry *ne = gtao_tex_entry(pr->fi, 2);
        if (ne && ne->tex->format == 0x25 && ne->tex->width == de->tex->width && ne->tex->height == de->tex->height)
            ssgi.normals = vk_view(ne->tex, &ne->view, ne->has_view, false, pr->fi->tex[2].type);
        for (int i = 2; i < pr->fi->ntex; i++) {
            NvnTexEntry *e = gtao_tex_entry(pr->fi, i);
            if (e && e->tex->format == 0x38 && e->tex->width == de->tex->width && e->tex->height == de->tex->height) {
                ssgi.albedo = vk_view(e->tex, &e->view, e->has_view, false, pr->fi->tex[i].type);
                break;
            }
        }
    }
    if (water_on()) {  // (water: the lighting's biggest reflection cube, for where its mirror ray leaves the picture)
        water_probe = VK_NULL_HANDLE;
        uint32_t best = 0;
        for (int i = 2; i < pr->fi->ntex; i++) {
            NvnTexEntry *e = gtao_tex_entry(pr->fi, i);
            if (e && pr->fi->tex[i].type == TEXTYPE_CUBE && e->tex->width > best) {
                VkImageView v = vk_view(e->tex, &e->view, e->has_view, false, TEXTYPE_CUBE);
                if (v) water_probe = v, best = e->tex->width;            }
        }
    }
    if (!gtao_on()) {
        gtao.ao = VK_NULL_HANDLE;
        return;
    }
    // the G-buffer's normals for gtao.frag (cam.w 1): the lighting's first RGBA8 texture at the depth's size, after
    // its two depth reads. LARECOMP_GTAO_GBUF_NORMALS=0: the normals from the depth, as before
    VkImageView nv = VK_NULL_HANDLE;
    if (gtao_env("LARECOMP_GTAO_GBUF_NORMALS", 1) != 0)
        for (int i = 2; i < pr->fi->ntex && !nv; i++) {
            NvnTexEntry *e = gtao_tex_entry(pr->fi, i);
            if (e && e->tex->format == 0x25 && e->tex->width == de->tex->width && e->tex->height == de->tex->height)
                nv = vk_view(e->tex, &e->view, e->has_view, false, pr->fi->tex[i].type);
        }
    // cam.w: its sign says whether those normals are there; its size is the widest the AO radius gets on screen, as a
    // fraction of the width (LARECOMP_GTAO_MAXR; 0: no limit)
    float maxr = gtao_env("LARECOMP_GTAO_MAXR", 0.2f);
    if (maxr <= 0) maxr = 1000.0f;
    pc[19] = nv ? maxr : -maxr;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    TexBackend *raw = post_image(7, iw, ih), *filt = post_image(8, iw, ih);
    post_pc_big = pc;
    VkImageView in[3] = {dv, nv ? nv : dv, VK_NULL_HANDLE};
    post_area_w = aw, post_area_h = ah;
    // The march's taps (4 x slices^2 a pixel) at scattered places in the full-size depth: cache misses, as SSGI's
    // (ssgi_apply). A half-size copy of the depth (gtao_down, R32F; t2) for them - the point and its normal still read
    // the full size. LARECOMP_GTAO_HALF=0: full-size taps
    if (g_gtao_half < 0) g_gtao_half = !ENV("LARECOMP_GTAO_HALF") || atoi(ENV("LARECOMP_GTAO_HALF")) != 0;
    if (g_gtao_half) {
        bool pyr = pyr_on();
        TexBackend *hd = pyr_image(12, iw, ih, VK_FORMAT_R32_SFLOAT);
        if (pyr) pyr_area(aw, ah);
        post_pass(cb, pyr ? "gtao_pyr.frag" : "gtao_down.frag", in, 1, hd, NULL, false);
        post_area_w = aw, post_area_h = ah;
        gtao.half_depth = true;  // (this frame's: SSGI's taps read it too)
        in[2] = gtao.hdep = post_view(hd);
        gtao.texel[0] = 1.0f / (float)hd->width, gtao.texel[1] = 1.0f / (float)hd->height;
        gtao.texel[2] = 1.0f / (float)raw->width, gtao.texel[3] = 1.0f / (float)raw->height;
        if (gtao.lean && fx_lean(FX_AO)) {
            float v[32];
            memcpy(v, gtao.view, sizeof v);
            v[20] = pc[20], v[21] = pc[19], v[22] = floorf(pc[31]), v[23] = floorf((pc[31] - v[22]) * 100 + 0.5f), v[24] = pc[23];
            post_pc_big = v;
            post_pass(cb, "gtao_v.frag", in, 3, raw, NULL, false);
            post_pc_big = pc;
        } else post_pass(cb, pyr ? "gtao_p.frag" : "gtao_h.frag", in, 3, raw, NULL, false);
    } else post_pass(cb, "gtao.frag", in, 2, raw, NULL, false);
    bool lean = gtao.lean && gtao.half_depth && fx_lean(FX_AO_BLUR);
    const char *blur = lean ? "gtao_vblur.frag" : "gtao_blur.frag";
    if (lean) post_pc_big = gtao.view;
    VkImageView bin[2] = {post_view(raw), lean ? gtao.hdep : dv};
    post_pass(cb, blur, bin, 2, filt, NULL, false);
    // a second pass of the filter (back into the raw image): the few steps of a wide radius leave blotches a single
    // 5x5 pass doesn't smooth (LARECOMP_GTAO_BLUR2=0: one pass)
    bool blur2 = gtao_env("LARECOMP_GTAO_BLUR2", 1) != 0 && pc[30] < 2;
    if (blur2) {
        VkImageView bin2[2] = {post_view(filt), bin[1]};
        post_pass(cb, blur, bin2, 2, raw, NULL, false);
    }
    post_area_w = post_area_h = 0;
    post_pc_big = NULL;
    gtao.ao = pc[30] >= 2 || blur2 ? post_view(raw) : post_view(filt);  // (debug views 2 / 3: unfiltered)
    static int nlog;
    static uint32_t lw, lh;
    if (nlog < 12 && (cw != lw || ch != lh))
        nlog++, lw = cw, lh = ch, LOG("[gtao] on: depth %ux%u of %ux%u, AO %ux%u, radius %.2f m, camera (%.1f, %.1f, %.1f)\n", cw, ch, db->width,
                                      db->height, aw, ah, pc[20], pc[16], pc[17], pc[18]);
}

// The lighting pass has begun drawing into target: its contents are multiplied when it ends
static void gtao_mark(NvnTexture *target) {
    if (!(gtao.ao || (ssgi_on() && ssgi.albedo) || water_on()) || !target || gtao.frame == 0) return;
    gtao.pending = true;
    gtao.target = target;
}

// (begin_pass, outside any pass) the lighting pass has ended: the lit image times the AO
static void ssgi_apply(TexBackend *tb);
static void gtao_apply_pending(void) {
    if (!gtao.pending) return;
    gtao.pending = false;
    TexBackend *tb = gtao.target ? gtao.target->backend : NULL;
    if (!tb || !tb->image) return;
    if (gtao.ao) {
        float *pc = gtao.pc;
        uint32_t cw, ch;
        gtao_content(tb, &cw, &ch);
        pc[26] = (float)cw; pc[27] = (float)ch;  // (apply: the lit picture's size)
        VkCommandBuffer cb = vk_cmd();
        post_pc_big = pc;
        VkImageView ain[3] = {gtao.ao, gtao.depth, gtao.hdep};
        float v[32];
        bool lean = gtao.lean && gtao.hdep && gtao.view[16] == (float)cw && gtao.view[17] == (float)ch && fx_lean(FX_APPLY);
        if (lean) memcpy(v, gtao.view, sizeof v), v[20] = pc[21], post_pc_big = v;
        post_area_w = cw, post_area_h = ch;
        post_pass_ex(cb, lean ? "gtao_vapply.frag" : "gtao_apply.frag", ain, lean ? 3 : 2, tb, NULL, false, NULL, pc[30] != 0 ? 0 : 3);
        post_area_w = post_area_h = 0;
        post_pc_big = NULL;
    }
    if (ssgi_on() && ssgi.albedo) ssgi_apply(tb);
    ssgi.albedo = VK_NULL_HANDLE;  // (this frame's G-buffer's: its texture may be gone by the next)
}

// The camera for shaders.c ssr_common (a, b, c, r0 to r2, the sizes and the flip), from gtao.pc's rows, for a picture of
// cw x ch and its half; inv: clip space from the world. false: a camera without an inverse
static bool ssr_camera(float *pc, uint32_t cw, uint32_t ch, double inv[4][4]) {
    const float *m = gtao.pc;
    memset(pc, 0, 32 * sizeof *pc);
    if (!mat4_inverse(m, inv)) return false;
    static const int xyw[3] = {0, 1, 3};
    for (int i = 0; i < 3; i++) {
        pc[i] = m[i], pc[4 + i] = m[4 + i], pc[8 + i] = (float)((double)m[12 + i] - (double)m[16 + i] * m[15]);
        for (int r = 0; r < 3; r++) pc[12 + r * 4 + i] = (float)inv[r][xyw[i]];
    }
    pc[3] = m[11], pc[7] = m[15];
    pc[11] = 2 * sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]) / (float)ch;  // (a pixel's size at 1 m)
    pc[24] = (float)cw, pc[25] = (float)ch, pc[26] = (float)((cw + 1) / 2), pc[27] = (float)((ch + 1) / 2);
    pc[28] = m[22];
    return true;
}

// The indirect light with a longer reach, past thin things (shaders.c ssgi_v.frag), and mixed into the last frames' where
// those saw the same spot (ssgi_hist.frag): half the rays or fewer, turned another way each frame. raw, filt: its two
// images. What to add to the picture; NULL: not possible here, the march of before
// LARECOMP_SSGI_NEW=0: that one; _RADIUS (metres, 12), _THICK (how thick things are taken to be, metres, 0.5), _HIST (how
// much of a frame's own light goes in, 0.12; 1: no history)
static TexBackend *ssgi_new(VkCommandBuffer cb, const VkImageView in[4], VkImageView normals, uint32_t w, uint32_t h, TexBackend *raw, TexBackend *filt, const float *gpc) {
    extern uint64_t renderer_exec_frame(void);
    static double last[4][4];  // (the last frame's clip space from the world)
    static uint64_t frame;
    static uint32_t lw, lh;
    static int cur;
    static VkImage from;
    float pc[32];
    double inv[4][4];
    if (!ssr_camera(pc, w, h, inv)) return NULL;
    static const int slices[4] = {1, 1, 2, 2}, steps[4] = {6, 6, 6, 10};
    int l = ssgi_level();
    uint64_t now = renderer_exec_frame();
    float cam[12];
    memcpy(cam, pc + 12, sizeof cam);
    pc[12] = gpc[20], pc[13] = gtao_env("LARECOMP_SSGI_THICK", 0.5f), pc[14] = (float)slices[l], pc[15] = gtao_env("LARECOMP_SSGI_STEPS", (float)steps[l]);
    pc[16] = (float)(now & 63), pc[17] = 0.35f;
    bool lean = gtao.lean && gtao.view[16] == (float)w && gtao.view[17] == (float)h;
    float v[32];
    memcpy(v, gtao.view, sizeof v);
    v[20] = pc[12], v[21] = pc[17], v[22] = pc[14], v[23] = pc[15], v[24] = pc[16], v[25] = pc[13];
    post_pc_big = lean && fx_lean(FX_GI) ? v : pc;
    post_pass(cb, post_pc_big == v ? "ssgi_n.frag" : "ssgi_v.frag", (VkImageView[]){in[0], normals, in[2], in[3]}, 4, raw, NULL, false);
    lean = lean && fx_lean(FX_GI_END);
    if (!lean) {
        post_pc_big = gpc;
        post_pass(cb, "ssgi_blur.frag", (VkImageView[]){post_view(raw), in[0]}, 2, filt, NULL, false);
    }
    // where a point was: the world from the camera now, plus the camera's place, through the last frame's
    static const int xyw[3] = {0, 1, 3};
    for (int i = 0; i < 3; i++) {
        double o = last[3][xyw[i]];
        for (int r = 0; r < 3; r++) pc[12 + r * 4 + i] = (float)last[r][xyw[i]], o += (double)gtao.pc[16 + r] * last[r][xyw[i]];
        pc[15 + i * 4] = (float)o;
    }
    TexBackend *old = post_image_f(19 + cur, raw->width, raw->height, VK_FORMAT_R16G16B16A16_SFLOAT), *out = post_image_f(20 - cur, raw->width, raw->height, VK_FORMAT_R16G16B16A16_SFLOAT);
    bool have = now - frame <= 2 && old->image == from;  // (drawn at another size, with Dynamic: pc[29], pc[30])
    pc[29] = (float)(have ? lw : w), pc[30] = (float)(have ? lh : h);
    pc[31] = have ? gtao_env("LARECOMP_SSGI_HIST", 0.12f) : 1;
    if (lean) {  // (the filter and the mix in one pass)
        for (int k = 0; k < 3; k++)
            for (int i = 0; i < 3; i++) {
                double s = 0;
                for (int r = 0; r < 3; r++) s += (double)gtao.view[k * 4 + r] * pc[12 + r * 4 + i];
                v[k * 4 + i] = (float)s;
            }
        v[20] = pc[15], v[21] = pc[19], v[22] = pc[23], v[23] = pc[31], v[24] = pc[28], v[25] = pc[29], v[26] = pc[30];
        post_pc_big = v;
        post_pass(cb, "ssgi_fin.frag", (VkImageView[]){post_view(raw), post_view(old), in[2]}, 3, out, NULL, false);
    } else {
        post_pc_big = pc;
        post_pass(cb, "ssgi_hist.frag", (VkImageView[]){post_view(filt), post_view(old), in[0]}, 3, out, NULL, false);
    }
    post_pc_big = gpc;
    memcpy(last, inv, sizeof last);
    frame = now, lw = w, lh = h, cur = 1 - cur, from = out->image;
    return out;
}

// SSGI, when the lighting pass has ended (its image tb is the bounce light's source and its target): the bounce light
// at half size from the depth and the lit image, a depth-aware filter, then x the albedo, added onto the lit image
static int g_ssgi_half = -1;  // (ssgi_apply: LARECOMP_SSGI_HALF; -1 not read yet)
static void ssgi_apply(TexBackend *tb) {
    float pc[32];
    memcpy(pc, gtao.pc, sizeof pc);  // (the camera: gtao_before_lighting)
    uint32_t w, h;
    gtao_content(tb, &w, &h);
    uint32_t hw = (w + 1) / 2, hh = (h + 1) / 2, iw = (tb->width + 1) / 2, ih = (tb->height + 1) / 2;
    if (!gtao.depth) return;
    pc[26] = (float)w, pc[27] = (float)h;
    pc[20] = gtao_env("LARECOMP_SSGI_RADIUS", 4.0f);
    pc[21] = getenv("LARECOMP_SSGI_STRENGTH") ? gtao_env("LARECOMP_SSGI_STRENGTH", 1.0f) : g_settings.ssgi_strength / 100.0f;
    pc[24] = (float)hw, pc[25] = (float)hh;
    pc[30] = gtao_env("LARECOMP_SSGI_DEBUG", 0);
    ray_budget(ssgi_level() + 1, (ssgi_level() + 1) * 3, &pc[31], &pc[23]);  // (slices: 2 / 3 / 4, three times as many steps)
    static const VkComponentMapping id = {0};
    VkImageView lit = vk_image_view(tb, VK_IMAGE_VIEW_TYPE_2D, tb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!lit) return;
    VkCommandBuffer cb = vk_cmd();
    TexBackend *raw = post_image_f(9, iw, ih, VK_FORMAT_R16G16B16A16_SFLOAT), *filt = post_image_f(10, iw, ih, VK_FORMAT_R16G16B16A16_SFLOAT);
    post_pc_big = pc;
    VkImageView in[4] = {gtao.depth, lit};
    TexBackend *done = NULL;
    post_area_w = hw, post_area_h = hh;
    // The march's taps (6 x slices^2 a pixel) each read the full-size depth and lit image at scattered places: cache
    // misses, not pixels, were its cost (Steam Deck, Lumiose: 4.0 ms at 960x540, 3.75 at the 644x364 part). Half size
    // instead: the depth alone (GTAO's copy of it, or gtao_down) for every tap, and the colour's 2x2 mean (ssgi_down)
    // only for the few that light the point - most taps are too far or below the horizon so far. The bounce light is
    // soft and filtered after: the same look. LARECOMP_SSGI_HALF=0: full size
    if (g_ssgi_half < 0) g_ssgi_half = !ENV("LARECOMP_SSGI_HALF") || atoi(ENV("LARECOMP_SSGI_HALF")) != 0;
    if (g_ssgi_half) {
        bool pyr = pyr_on();
        TexBackend *hd = pyr_image(12, iw, ih, VK_FORMAT_R32_SFLOAT), *hc = pyr_image(11, iw, ih, fx_lean(FX_LIT11) && tb->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? tb->format : VK_FORMAT_R16G16B16A16_SFLOAT);  // (the lit image's own format, half the bytes)
        if (pyr) pyr_area(hw, hh);
        if (!gtao.half_depth) post_pass(cb, pyr ? "gtao_pyr.frag" : "gtao_down.frag", in, 1, hd, NULL, false), gtao.half_depth = true;
        post_pass(cb, pyr ? "ssgi_pyr.frag" : "ssgi_down.frag", in, 2, hc, NULL, false);
        post_area_w = hw, post_area_h = hh;
        in[2] = post_view(hd), in[3] = post_view(hc);
        static int fresh = -1;
        if (fresh < 0) fresh = gtao_env("LARECOMP_SSGI_NEW", 1) != 0;
        if (pyr && fresh && ssgi.normals && light_alt()) {
            if (!getenv("LARECOMP_SSGI_RADIUS")) pc[20] = 12;
            done = ssgi_new(cb, in, ssgi.normals, w, h, raw, filt, pc);
        }
        if (!done) post_pass(cb, pyr ? "ssgi_p.frag" : "ssgi_h.frag", in, 4, raw, NULL, false);
    } else post_pass(cb, "ssgi.frag", in, 2, raw, NULL, false);
    if (!done) {
        VkImageView bin[2] = {post_view(raw), gtao.depth};
        post_pass(cb, "ssgi_blur.frag", bin, 2, filt, NULL, false);
        done = filt;
    }
    VkImageView ain[4] = {post_view(done), gtao.depth, ssgi.albedo, in[2]};
    float v[32];
    bool lean = gtao.lean && gtao.half_depth && in[2] && pc[30] == 0 && gtao.view[16] == (float)w && gtao.view[17] == (float)h && fx_lean(FX_APPLY);
    if (lean) memcpy(v, gtao.view, sizeof v), v[20] = pc[21], post_pc_big = v;
    post_area_w = w, post_area_h = h;
    post_pass_ex(cb, lean ? "ssgi_vapply.frag" : "ssgi_apply.frag", ain, lean ? 4 : 3, tb, NULL, false, NULL, pc[30] != 0 ? 0 : 4);
    post_area_w = post_area_h = 0;
    post_pc_big = NULL;
    static int nlog;
    if (nlog++ < 2) LOG("[ssgi] on: %ux%u (bounce light %ux%u), reach %.1f m, strength %.2f\n", w, h, hw, hh, pc[20], pc[21]);
}

// ================================================================== contact shadows
// Small shadows where things touch or nearly do - feet, bench legs, railings, leaves, hair and clothes -, which the
// game's shadow maps (3 cascades over the whole view) are too coarse for: from each pixel a short ray through the scene
// depth towards the sun (shaders.c contact.frag; the idea is Bend Studio's and others', the code our own).
// How it reaches the picture: Z-A draws its sun shadows into a half-size R8 mask before the lighting, which reads it back
// with the half-size depth beside it (two textureGathers, then a depth-weighted mean of the four) and uses the result
// wherever the sun's own light is - every material, and nowhere else. So the lighting gets a twin (lit_twin): the
// same translated shader, with one more texture, and each of the four mask texels it gathered lowered to the contact
// shadow of its own pixel where that is darker. Their mean is then min(game's shadow, contact shadow) at full size:
// lamp light untouched, nothing darkened twice, and ambient light as under the game's own shadows: untouched too, but for
// material 5, whose base colour the shader itself lowers with min(mask, N.L). (Drawing the shadow into the mask itself would do without
// a twin, at half the resolution: under DLSS Performance at 4K a mask texel is 4x4 pixels of the screen.)
// The sun: the lighting's constant buffer 1 ("cb4"), row 0 the direction its light travels, rows 1.. its colours. The
// same constants light the scene, so the ray can't go another way than the light (the moon at night: its own).
// F1 > Contact shadows, off by default. Test switches: LARECOMP_CONTACT=0 / 1, _LENGTH (metres, 0.25), _THICKNESS (metres,
// 0.05), _FULL (metres of the ray behind something for a full shadow, 0.035), _STEPS (the most a ray takes, 12),
// _SHOT=<frame> (that frame's contact shadows alone -> build/contact.png).
static bool contact_on(void) {  // (read once: asked on every draw)
    static int env = -2;
    if (env == -2) { const char *e = getenv("LARECOMP_CONTACT"); env = e ? atoi(e) != 0 : -1; }
    return env >= 0 ? env : g_settings.contact_shadows;
}

// ---- twins: a program of the game's with a few lines of ours in its fragment shader, found by what the lines around
// them say (each kind's own patch, below). A shader that doesn't read as expected has none and stays the game's.
static char *splice(char *s, char *at, size_t cut, const char *ins) {  // (s with ins in place of the cut characters at `at`; frees s)
    size_t n = strlen(s), a = (size_t)(at - s), k = strlen(ins);
    char *r = malloc(n - cut + k + 1);
    memcpy(r, s, a), memcpy(r + a, ins, k), memcpy(r + a + k, at + cut, n - a - cut + 1);
    free(s);
    return r;
}
static bool reads_reg(const char *from, const char *to, int r) {  // (does the text between read or set register r?)
    char w[16];
    int n = snprintf(w, sizeof w, "r%d", r);
    for (const char *p = from; (p = strstr(p, w)) && p < to; p += n)
        if (!isalnum((unsigned char)p[-1]) && !isdigit((unsigned char)p[n])) return true;
    return false;
}
// pr's twin of that kind, its fragment shader src (taken over); built on the translator threads
static Prog *twin_make(Prog *pr, int kind, char *src) {
    Prog *t = calloc(1, sizeof *t);
    t->vi = pr->vi, t->fi = malloc(sizeof *t->fi);
    *t->fi = *pr->fi;
    t->fi->msl = src;
    for (int i = 0; i < 2; i++) t->code[i] = pr->code[i], t->cmax[i] = pr->cmax[i], t->hash[i] = pr->hash[i], t->fp[i] = pr->fp[i];
    t->vkey = pr->vkey, t->fkey = pr->fkey, t->prep_vh = pr->prep_vh, t->prep_fh = pr->prep_fh;
    t->vs_uses_vid = pr->vs_uses_vid;
    // (a name of its own: a crash in the driver over it, or a GPU fault soon after its first use, puts both hashes in
    // cache/gpu_bad_shaders - the game's own shader must not be the one refused from then on)
    t->hash[1] ^= 0x636f6e74616374 + (uint64_t)kind - TWIN_LIGHT;
    t->twin_kind = (uint8_t)kind;
    pr->twin = t;
    run_job(compile_program, t, &t->state);
    return t;
}

// The contact shadows' part: each of the four texels gathered from the sun shadow mask lowered to this pixel's own. *mask:
// which texture the mask is (what is bound there is checked at each use, contact_before_lighting: the first lighting can
// come with a stand-in)
static bool contact_patch(char **src, int *mask) {
    // the depth's gather, then the mask's: the only two the shader has
    char *g0 = strstr(*src, "textureGather(t"), *g1 = g0 ? strstr(g0 + 1, "textureGather(t") : NULL;
    if (!g1) return false;
    int tm = atoi(g1 + 15);
    char *end = strstr(g1, ", 0);"), *nl = strchr(g1, '\n');
    if (strstr(g1 + 1, "textureGather(") || !end || !nl || end > nl || strncmp(g1 - 9, "vec4 t = ", 9)) return false;
    *src = splice(*src, end + 5, 0, " if (rscale[LIT_ROW].x > 0.0f) t = min(t, vec4(texelFetch(contact_, ivec2(gl_FragCoord.xy), 0).r));");
    *mask = tm;
    return true;
}

// Where the shader reads its texture t%d at the pixel it draws, on the way to `at`: the end of that line. NULL: it doesn't,
// or not so that it is sure
static char *own_read(char *src, int tex, const char *at) {
    char w[80];
    int r[2], n = 0;
    snprintf(w, sizeof w, "{ vec4 t = texelFetch(t%d, ivec2(rscf(uvec2(r%%d, r%%d), %%n", tex);
    char *p = strstr(src, "{ vec4 t = texelFetch(t");
    while (p && p < at && (sscanf(p, w, &r[0], &r[1], &n) != 2 || !n)) p = strstr(p + 1, "{ vec4 t = texelFetch(t");
    char *end = p && p < at ? strchr(p, '\n') : NULL;
    if (!end || !n) return NULL;
    // (the two registers: last set from the pixel's place, cut to whole numbers)
    for (int i = 0; i < 2; i++) {
        const char *set = NULL, *from = NULL;
        int f;
        snprintf(w, sizeof w, " r%d = ", r[i]);
        for (const char *q = src; (q = strstr(q, w)) && q < p; q++) set = q;
        if (!set || sscanf(set + strlen(w), "uint(int(clamp(trunc(as_f(r%d))", &f) != 1) return NULL;
        snprintf(w, sizeof w, " r%d = ", f);
        for (const char *q = src; (q = strstr(q, w)) && q < set; q++) from = q;
        snprintf(w, sizeof w, "as_u((gl_FragCoord[%d] - rscale[0][%d]) / rscale[0][%d]);", i, i + 2, i);
        if (!from || strncmp(strchr(from, '=') + 2, w, strlen(w))) return NULL;
    }
    // (and the block it is in still open at `at`: never there without it)
    const char *q = strchr(end, '}');
    int in = 0;
    if (!q || q > at) return NULL;
    for (q++; q < at; q++) if ((in += *q == '{' ? 1 : *q == '}' ? -1 : 0) < 0) return NULL;
    return end;
}

// The reflections' part: the game adds two, its reflection cube (the shader's only cube read at a level from the
// roughness) and the reflection probes near by, drawn on screen before (the 2D texture read last before the cube). Both
// times keep_: how much of the mirrored side is open (GTAO), less what the screen's own reflections stand in for.
static bool refl_patch(ShaderInfo *fi, char **src) {
    if (fi->ntex < 6 || !strstr(*src, "uniform sampler2D t1;") || !strstr(*src, "uniform sampler2D t2;") || !strstr(*src, "uvec4 cb5[")) return false;
    int c = -1, x, y, z, l;
    char *at = NULL;
    for (char *p = *src; (p = strstr(p, "{ vec4 t = textureLod(t")); p++) {
        int i;
        char decl[32];
        if (sscanf(p, "{ vec4 t = textureLod(t%d, vec3(as_f(r%d), as_f(r%d), as_f(r%d)), as_f(r%d));", &i, &x, &y, &z, &l) != 5) continue;
        snprintf(decl, sizeof decl, "samplerCube t%d;", i);
        if (!strstr(*src, decl)) continue;
        if (at) return false;  // (two of them: not the shader we know)
        at = p, c = i;
    }
    if (!at || sscanf(at, "{ vec4 t = textureLod(t%*d, vec3(as_f(r%d), as_f(r%d), as_f(r%d)), as_f(r%d));", &x, &y, &z, &l) != 4) return false;
    char *near = NULL;
    for (char *p = *src; (p = strstr(p, "{ vec4 t = texture(t")) && p < at; p++) near = p;
    int r[4];
    char *q = near ? strchr(near, '\n') : NULL;
    for (int i = 0; i < 4; i++) {
        int k;
        if (!q || sscanf(q + 1, " r%d = as_u(t[%d]);", &r[i], &k) != 2 || k != i) return false;
        q = strchr(q + 1, '\n');
    }
    if (!q || q > at) return false;
    for (int i = 0; i < 3; i++) if (reads_reg(q, at, r[i])) return false;
    // (the pixel's depth and normal: as the shader has read them itself, or read once more)
    char *own[2];
    for (int i = 0; i < 2; i++) own[i] = own_read(*src, i + 1, at);
    char ins[600];
    snprintf(ins, sizeof ins, "\n      %s%s\n      float keep = keep_(vec3(as_f(r%d), as_f(r%d), -as_f(r%d)), as_f(r%d), textureSize(t%d, 0).x);\n"
             "      t.rgb *= keep;\n      r%d = as_u(as_f(r%d) * keep); r%d = as_u(as_f(r%d) * keep); r%d = as_u(as_f(r%d) * keep);",
             own[0] ? "" : "keep_d = texelFetch(t1, ivec2(gl_FragCoord.xy), 0).r;", own[1] ? "" : " keep_n = texelFetch(t2, ivec2(gl_FragCoord.xy), 0).rgb;",
             x, y, z, l, c, r[0], r[0], r[1], r[1], r[2], r[2]);
    size_t to[2] = {own[0] ? (size_t)(own[0] - *src) : 0, own[1] ? (size_t)(own[1] - *src) : 0};
    *src = splice(*src, strchr(at, '\n'), 0, ins);  // (from the back: the places before it stay where they are)
    for (int k = 0; k < 2; k++) {
        int i = to[1] > to[0] ? 1 - k : k;
        if (to[i]) *src = splice(*src, *src + to[i], 0, i ? " keep_n = t.rgb;" : " keep_d = t.r;");
    }
    return true;
}
// (rows LIT_ROW + 1: the half-size picture's size, the AO's factor, whether there is one; + 2: whether the screen's
// reflections are on; + 3: gtao.texel. The occlusion: the cone of open directions around their mean, as wide as GTAO's
// visibility says (Jimenez 2016), against the cone a surface this rough mirrors around R - how much of the second lies in
// the first (two caps' overlap: Oat & Sander 2007), next to the same with nothing in the way. The AO multiplies the whole
// lit image later (gtao_apply_pending): that part is left to it, so a reflection is never brighter than without this.
// Every pixel of the screen pays for this, on a Steam Deck once a quarter of the lighting. So: one gather of the four
// half-size texels around it, and where the AO is above 0.8202 in all of them - most of the screen -, that was it: from
// there on the later multiplication takes more than this would, whatever the cones say, and the result is 1. Else a second
// gather for their depths, and how well each fits the pixel's gives the mean of the four. The open direction's comes from
// one filtered read, at the place where the filter's weights are about these: exact with one, two side by side or all four
// in the same surface; with three, the fourth still counts a ninth, and of two across a corner it can't tell which. That
// is single pixels at the edges of leaves and grass, by up to 15 steps of 255 in the pictures compared.)
static const char keep_glsl[] =
    "float keep_d = 0.0; vec3 keep_n = vec3(0.0);\n"  // (the pixel's depth and normal: refl_patch)
    "float acos1_(float x) { return sqrt(abs(1.0 - x)) * ((0.05138 * x - 0.20549) * x + 1.57047); }\n"  // (0 to 1; 0.0004 off at most)
    "float asin_(float x) { float r = 1.57079633 - acos1_(abs(x)); return x < 0.0 ? -r : r; }\n"
    "float keep_(vec3 R, float lod, int size) {\n"
    "  vec4 a = rscale[LIT_ROW + 1], s = rscale[LIT_ROW + 2], px = rscale[LIT_ROW + 3];\n"
    "  if (a.w + s.x <= 0.0) return 1.0;\n"
    "  vec2 hp = gl_FragCoord.xy * 0.5 - 0.25, b = min(floor(hp), a.xy - 2.0);\n"
    "  vec4 v4 = a.w > 0.0 ? textureGather(open_, b * px.zw + px.zw, 0) : vec4(1.0);\n"  // (x: below left, y: below right, z: right, w: this one)
    "  bool open4 = min(min(v4.x, v4.y), min(v4.z, v4.w)) >= 0.8203;\n"
    "  if (open4 && s.x <= 0.0) return 1.0;\n"
    "  vec2 zk = vec2(as_f(cb5[14][3]), as_f(cb5[15][3])), f = min(hp - b, 1.0) + 1e-3, g = 1.002 - f;\n"
    "  float w = 1.0 / (keep_d * zk.x + zk.y);\n"
    // (exp(-|difference in distance| / (0.02 * distance + 0.02)))
    "  vec4 k = exp2(abs(1.0 / (textureGather(hdep_, b * px.xy + px.xy, 0) * zk.x + zk.y) - w) * (-72.1348 / (w + 1.0))) * vec4(g.x, f.x, f.x, g.x);\n"
    "  k *= vec4(f.y, f.y, g.y, g.y);\n"
    "  float n = k.x + k.y + k.z + k.w, keep = 1.0;\n"
    "  if (!(n > 1e-6)) return 1.0;\n"
    "  k /= n;\n"
    "  vec2 at = (b + 0.5 + k.yx + k.zy) * px.zw;\n"
    "  if (!open4) {\n"
    "    float ao = dot(v4, k);\n"
    "    float hi = floor(keep_n.g * 15.9375 + 0.03125);\n"  // (the normal: two numbers of 12 bits, folded)
    "    vec2 e = vec2(keep_n.r * 4080.0 + hi, (keep_n.g * 255.0 - hi * 16.0) * 256.0 + keep_n.b * 255.0) * (2.0 / 4095.0) - 1.0;\n"
    "    vec3 N = vec3(e, 1.0 - abs(e.x) - abs(e.y)), B = textureLod(open_, at, 0.0).gba * 2.0 - 1.0;\n"
    "    float t = max(-N.z, 0.0);\n"
    "    N.x += N.x >= 0.0 ? -t : t; N.y += N.y >= 0.0 ? -t : t;\n"
    "    float RR = dot(R, R), rough = clamp(lod / max(float(findMSB(size)), 1.0), 0.1, 1.0), m = rough * rough;\n"
    "    float v = pow(ao, 0.625), co = sqrt(max(1.0 - v, 0.0)), ro = acos1_(co);\n"  // (v: GTAO's own, before its power of 1.6; ro: the open cone)
    "    float cs = exp2(-3.32193 * m), rs = rough * ((0.17153 * m - 0.84949) * m + 2.1483);\n"  // (the mirrored one: rs = acos(cs))
    // (how far each reaches into it, 0 to 1: all with the horizon alone, open with what is there)
    "    float all = clamp(0.5 + asin_(dot(N, R) * inversesqrt(dot(N, N) * RR)) * 0.5 / rs, 0.0, 1.0);\n"
    "    float open = clamp((ro + rs - 1.57079633 + asin_(dot(B, R) * inversesqrt(max(dot(B, B) * RR, 1e-9)))) * 0.5 / max(min(ro, rs), 5e-4), 0.0, 1.0);\n"
    // (some: little in the way, no opinion. The cone is round and stops short of the horizon at once, where a polished
    // floor seen from afar mirrors: it would go dull at the first pebble. Whoever changes this: 0.8203 above goes with it)
    "    float some = clamp(3.03125 - 3.125 * v, 0.0, 1.0);\n"
    "    all *= all * (3.0 - 2.0 * all) * (1.0 - cs); open *= open * (3.0 - 2.0 * open) * (1.0 - max(co, cs)); some *= some * (3.0 - 2.0 * some);\n"
    "    keep = 1.0 - min(a.z, 1.0) * some * (1.0 - min(open / max(all, 1e-3), 1.0));\n"
    "    keep = min(1.0, keep / max(1.0 + (ao - 1.0) * a.z, 0.02));\n"
    "  }\n"
    "  return s.x > 0.0 ? keep * (1.0 - textureLod(sure_, at, 0.0).r) : keep;\n"
    "}\n";

// The lighting program pr's twin; NULL: still building, or a shader without any of the places to change
static Prog *lit_twin(Prog *pr) {
    if (pr->twin_none) return NULL;
    Prog *t = pr->twin;
    if (!t) {
        int nt = pr->fi->ntex, mask = -1;
        bool con = false, refl = false;
        char *m = pr->fi->msl && strstr(pr->fi->msl, "\nvoid main") && nt + LIT_TEX < 64 ? strdup(pr->fi->msl) : NULL;
        if (m) {
            con = contact_patch(&m, &mask);
            refl = refl_patch(pr->fi, &m);
        }
        LOG("[light] lighting fs %016llx: contact shadows %s, reflections %s\n", (unsigned long long)g_cur_fs_hash,
            con ? "yes" : "no (not the sun shadow mask it expects)", refl ? "yes" : "no (not the reflection cube it expects)");
        lit_known = refl ? 1 : lit_known ? lit_known : -1;
        if (!con && !refl) { free(m); pr->twin_none = true; return NULL; }
        static const char *const names[LIT_TEX] = {"contact_", "open_", "sure_", "hdep_"};
        char decl[512];
        int n = snprintf(decl, sizeof decl, "\n#define LIT_ROW %d", 1 + nt);  // (stage_set fills them: the first textures and rows past the shader's own)
        for (int i = 0; i < LIT_TEX; i++) n += snprintf(decl + n, sizeof decl - (size_t)n, "\nlayout(set = 1, binding = %d) uniform sampler2D %s;", 32 + nt + i, names[i]);
        n += snprintf(decl + n, sizeof decl - (size_t)n, "\n");
        if (refl) m = splice(m, strstr(m, "\nvoid main"), 0, keep_glsl);
        m = splice(m, strstr(m, refl ? "float keep_d" : "\nvoid main"), 0, decl);
        pr->contact_mask = con ? mask : -1, pr->refl_part = refl;
        t = twin_make(pr, TWIN_LIGHT, m);
    }
    return atomic_load(&t->state) == 1 ? t : NULL;
}

// The pipeline pp with the program's twin; NULL: not built yet
static Pipe *twin_pipe(Pipe *pp, Prog *t) {
    if (!t) return NULL;
    Pipe *c = pp->twin;
    if (!c) {
        pp->twin = c = calloc(1, sizeof *c);
        c->k = pp->k, c->k.prog = t;
        run_job(build_pipeline, c, &c->state);
    }
    return atomic_load(&c->state) == 1 ? c : NULL;
}

// (debug) LARECOMP_LIGHT_ALT=<n>: the effects below off for n frames, on for n, and so on: their cost inside one run
static bool light_alt(void) {
    extern uint64_t renderer_exec_frame(void);
    static int n = -1;
    if (n < 0) n = getenv("LARECOMP_LIGHT_ALT") ? atoi(getenv("LARECOMP_LIGHT_ALT")) : 0;
    return n <= 0 || (renderer_exec_frame() / (uint64_t)n & 1);
}

// ---- soft shadows: the sun shadow mask's twin (sun_twin)
// The game shades each pixel of the half-size mask with 16 taps of one cascade, spread over a circle of one size (a number
// per material): every shadow is as blurred at a shoe as at the top of a tower. The twin first looks for what is in the
// way - 12 taps -, and makes the circle as wide as the sun, a disc in the sky, would blur that: the distance times the
// sun's size (Fernando 2005). Then the game's own 16 taps, its guard against self-shadowing included, a tap's depth
// corrected by the slope of the surface: over a wide circle the ground would shadow itself. The circle is turned by
// noise; sun_blur.frag takes that out of the mask.
// The registers involved are found from the taps: centre + offset x radius, for u and v (sun_patch).
static int sun_known;  // (1: this game's mask shader is one we can change, -1 not, 0 none seen yet)

// A copy of the statements that set register r between `from` and `to`, on copies of their registers (x5 for r5), for
// use at `from`; out: at most n bytes. false: more than plain statements. (r's value at `to`, known earlier)
static bool slice_reg(const char *from, const char *to, int r, char *out, size_t n) {
    struct { const char *s, *e; } ln[400], hit[24];
    int nl = 0, nh = 0;
    uint64_t need = 1ull << r, all = need;
    if (r >= 64) return false;
    for (const char *p = from; p < to && nl < 400;) {
        const char *e = strchr(p, '\n');
        if (!e) return false;
        ln[nl].s = p, ln[nl++].e = e, p = e + 1;
    }
    if (nl == 400) return false;
    for (int i = nl - 1; i >= 0; i--) {
        const char *s = ln[i].s;
        while (*s == ' ') s++;
        int d;
        if (sscanf(s, "r%d = ", &d) != 1 || d >= 64 || !(need >> d & 1)) continue;
        // (the lines of a branch or of a read start deeper: not plain)
        if (s - ln[i].s != 4 || nh == 24) return false;
        need &= ~(1ull << d);
        for (const char *q = strchr(s, '='); q < ln[i].e; q++)
            if (*q == 'r' && !isalnum((unsigned char)q[-1]) && isdigit((unsigned char)q[1])) { int k = atoi(q + 1); if (k >= 64) return false; need |= 1ull << k, all |= 1ull << k; }
        hit[nh].s = s, hit[nh++].e = ln[i].e;
    }
    size_t o = 0;
    for (int k = 0; k < 64; k++) if (all >> k & 1) o += (size_t)snprintf(out + o, n - o, "      uint x%d = r%d;\n", k, k);
    for (int i = nh - 1; i >= 0; i--) {
        if (o + (size_t)(hit[i].e - hit[i].s) + 16 > n) return false;
        o += (size_t)snprintf(out + o, n - o, "      ");
        for (const char *q = hit[i].s; q < hit[i].e; q++)
            out[o++] = *q == 'r' && (q == hit[i].s || !isalnum((unsigned char)q[-1])) && isdigit((unsigned char)q[1]) ? 'x' : *q;
        out[o++] = '\n', out[o] = 0;
    }
    return true;
}

static const char soft_glsl[] =
    "vec4 soft_rot; vec2 soft_c, soft_slope; vec3 soft_n;\n"  // (the turned and scaled circle; its centre; the surface's slope, depth per uv)
    "vec2 soft_p(int i) { return vec2(as_f(cb1[(i * 2 + 1) >> 2][(i * 2 + 1) & 3]), as_f(cb1[(i * 2 + 2) >> 2][(i * 2 + 2) & 3])); }\n"
    // a tap's depth as if the surface were flat towards the sun (nothing drawn there: stays 0, lit)
    "uint soft_d(uint t, vec2 uv) { float d = as_f(t); return d > 0.0f ? as_u(max(d - dot(uv - soft_c, soft_slope), 1e-6f)) : t; }\n"
    "void soft_(vec2 c, uint layer, float z, vec2 rad) {\n"
    "  vec4 k = rscale[SOFT_ROW];\n"  // (the sun's size: metres of blur a metre away; the widest, metres; the pattern)
    "  uint m = layer * 4u;\n"
    "  vec3 ax = vec3(as_f(cb6[m][0]), as_f(cb6[m + 1u][0]), as_f(cb6[m + 2u][0])), ay = vec3(as_f(cb6[m][1]), as_f(cb6[m + 1u][1]), as_f(cb6[m + 2u][1])),\n"
    "       az = vec3(as_f(cb6[m][2]), as_f(cb6[m + 1u][2]), as_f(cb6[m + 2u][2]));\n"
    "  float lx = length(ax), lz = length(az), um = 0.5f * lx;\n"  // (uv, and depth, a metre)
    "  uvec3 g = uvec3(soft_n * 255.0f + 0.5f);\n"
    "  vec2 e = vec2(float(g.r * 16u + (g.g >> 4)), float((g.g & 15u) * 256u + g.b)) / 4095.0f * 2.0f - 1.0f;\n"
    "  vec3 n = vec3(e, 1.0f - abs(e.x) - abs(e.y));\n"
    "  if (n.z < 0.0f) n.xy = (1.0f - abs(e.yx)) * vec2(e.x >= 0.0f ? 1.0f : -1.0f, e.y >= 0.0f ? 1.0f : -1.0f);\n"
    "  vec3 q = vec3(dot(n, ax) / lx, dot(n, ay) / length(ay), dot(n, az) / lz);\n"
    "  soft_slope = clamp(-q.xy / max(abs(q.z), 0.1f) * (q.z < 0.0f ? -1.0f : 1.0f), -3.0f, 3.0f) * vec2(1.0f, -1.0f) * lz / um;\n"  // (v runs against clip y)
    "  soft_c = c;\n"
    "  float a = 6.2831853f * fract(52.9829189f * fract(dot(gl_FragCoord.xy + k.z * 5.588238f, vec2(0.06711056f, 0.00583715f))));\n"
    "  vec4 t = vec4(cos(a), -sin(a), sin(a), cos(a));\n"
    "  float widest = min(k.y * um, 0.03f), least = 1.25f / float(textureSize(SOFT_MAP, 0).x), sum = 0.0f, hits = 0.0f;\n"
    "  widest = max(widest, least);\n"
    "  for (int i = 0; i < 12; i++) {\n"
    "    vec2 p = soft_p(i), o = vec2(dot(p, t.xy), dot(p, t.zw)) * widest;\n"
    "    float d = textureLod(SOFT_MAP, vec3(c + o, float(layer)), 0.0f).r - dot(o, soft_slope);\n"
    "    float up = (d - z) / lz;\n"  // (how far towards the sun)
    "    if (up > 0.05f + 0.5f * length(o) / um) { sum += up; hits += 1.0f; }\n"
    "  }\n"
    "  float r = hits > 0.0f ? clamp(sum / hits * k.x * um, least, widest) : least;\n"
    "  soft_rot = t * r / max(rad.xyxy, vec2(1e-9f).xyxy).xxyy;\n"
    "}\n";

static bool sun_patch(char **src) {
    char *s = *src, *map = NULL;
    int tm, u, v, l;
    if (!strstr(s, "uvec4 cb6[") || !strstr(s, "uvec4 cb1[")) return false;
    // the first tap: a read of the cascades at (u, v), layer l
    for (char *p = s; (p = strstr(p, "{ vec4 t = texture(t")); p++)
        if (sscanf(p, "{ vec4 t = texture(t%d, vec3(uvs(vec2(as_f(r%d), as_f(r%d)),", &tm, &u, &v) == 3) { map = p; break; }
    char *lp = map ? strstr(map, "float(min(uint(r") : NULL;
    if (!lp || lp > strchr(map, '\n') || sscanf(lp, "float(min(uint(r%d)", &l) != 1) return false;
    char decl[40];
    snprintf(decl, sizeof decl, "uniform sampler2DArray t%d;", tm);
    if (!strstr(s, decl)) return false;
    // its u and v: centre + a number of the circle x radius, set just before
    int ru = -1, rv = -1, cu = -1, cv = -1, a, b;
    char *first = NULL;
    for (char *p = s; p && p < map; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        int d, r, i, j, c;
        if (sscanf(p, " r%d = as_u(fma(as_f(r%d), as_f(cb1[%d][%d]), as_f(r%d)));", &d, &r, &i, &j, &c) != 5) continue;
        if (d == u) ru = r, cu = c; else if (d == v) rv = r, cv = c; else continue;
        if (!first) first = p;
    }
    if (ru < 0 || rv < 0 || cu == cv) return false;
    // (the earliest line of the kind may be another tap's)
    for (char *p = s; p < first; p = strchr(p, '\n') + 1) {
        int d, r, i, j, c;
        if (sscanf(p, " r%d = as_u(fma(as_f(r%d), as_f(cb1[%d][%d]), as_f(r%d)));", &d, &r, &i, &j, &c) == 5 && ((r == ru && c == cu) || (r == rv && c == cv))) first = p;
    }
    if (reads_reg(first, map, l) && !strstr(first, "roundEven")) return false;
    // the receiver's depth: what the first tap's is taken from
    int t0;
    char *q = strchr(map, '\n'), *cmp = NULL;
    int z = -1;
    if (sscanf(q + 1, " r%d = as_u(t[0]);", &t0) != 1) return false;
    for (char *p = q + 1; p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        int d;
        if ((sscanf(p, " r%d = as_u((as_f(r%d) + (-as_f(r%d))));", &d, &z, &b) == 3 && b == t0) ||
            (sscanf(p, " r%d = as_u(((-as_f(r%d)) + as_f(r%d)));", &d, &b, &z) == 3 && b == t0)) { cmp = p; break; }
        if (sscanf(p, " r%d = ", &d) == 1 && d == t0 && p > strchr(q + 1, '\n')) return false;  // (set anew before)
    }
    char *zs = malloc(8192);
    if (!cmp || !slice_reg(first, cmp, z, zs, 8192)) { free(zs); return false; }
    size_t at = (size_t)(first - s), n = strlen(s);
    char *o = malloc(n * 2 + 16384), *w = o;
    memcpy(w, s, at), w += at;
    w += sprintf(w, "    {\n%s      soft_(vec2(as_f(r%d), as_f(r%d)), uint(r%d), as_f(x%d), vec2(as_f(r%d), as_f(r%d)));\n    }\n", zs, cu, cv, l, z, ru, rv);
    free(zs);
    int nu = 0, nv = 0, nt = 0, iu = 0, iv = 0;
    for (char *p = first; *p;) {
        char *e = strchr(p, '\n');
        size_t k = e ? (size_t)(e - p) + 1 : strlen(p);
        int d, r, i, j, c;
        if (sscanf(p, " r%d = as_u(fma(as_f(r%d), as_f(cb1[%d][%d]), as_f(r%d)));", &d, &r, &i, &j, &c) == 5 && ((r == ru && c == cu) || (r == rv && c == cv))) {
            a = i * 4 + j;
            bool isu = r == ru && c == cu;
            if ((a & 1) != isu) { free(o); return false; }  // (u's number is odd, v's the next)
            w += sprintf(w, "    r%d = as_u(as_f(r%d) + dot(soft_p(%d), soft_rot.%s) * as_f(r%d));\n", d, c, (a - 1) / 2, isu ? "xy" : "zw", r);
            if (isu) nu++; else nv++;
        } else {
            memcpy(w, p, k), w += k;
            if (sscanf(p, " { vec4 t = texture(t%d, vec3(uvs(vec2(as_f(r%d), as_f(r%d)),", &i, &iu, &iv) == 3 && i == tm)
                w += sprintf(w, "      t.r = as_f(soft_d(as_u(t.r), vec2(as_f(r%d), as_f(r%d))));\n", iu, iv), nt++;
        }
        p += k;
    }
    *w = 0;
    if (nu != 16 || nv != 16 || nt != 16) { free(o); return false; }
    // the surface's normal, where the shader reads it
    char *g = strstr(o, "{ vec4 t = texelFetch(t1, ivec2("), *ge = g ? strchr(g, '\n') : NULL;
    if (!ge || ge > o + at) { free(o); return false; }
    o = splice(o, ge, 0, " soft_n = t.rgb;");
    free(s);
    *src = o;
    return true;
}

static Prog *sun_twin(Prog *pr) {
    if (pr->twin_none) return NULL;
    Prog *t = pr->twin;
    if (!t) {
        // (a mask of some kind that has nothing to do with the cascades: not worth a word)
        const char *src = pr->fi->msl;
        if (!src || !strstr(src, "sampler2DArray t") || !strstr(src, "uvec4 cb6[") || !strstr(src, "uvec4 cb1[")) { pr->twin_none = true; return NULL; }
        char *m = pr->fi->ntex < 60 ? strdup(src) : NULL;
        bool ok = m && strstr(m, "\nvoid main") && sun_patch(&m);
        LOG("[soft] sun shadow mask fs %016llx: %s\n", (unsigned long long)g_cur_fs_hash, ok ? "soft shadows" : "not the filter it expects, no soft shadows with it");
        sun_known = ok ? 1 : sun_known ? sun_known : -1;
        if (!ok) { free(m); pr->twin_none = true; return NULL; }
        char decl[80];
        int tm = atoi(strstr(strstr(m, "soft_("), "{ vec4 t = texture(t") + 20);  // (the cascades: the first read after soft_)
        snprintf(decl, sizeof decl, "\n#define SOFT_ROW %d\n#define SOFT_MAP t%d\n", 1 + pr->fi->ntex, tm);
        m = splice(m, strstr(m, "\nvoid main"), 0, soft_glsl);
        m = splice(m, strstr(m, "vec4 soft_rot;"), 0, decl);
        t = twin_make(pr, TWIN_SUN, m);
    }
    return atomic_load(&t->state) == 1 ? t : NULL;
}

// F1 > Soft shadows. LARECOMP_SOFT=<0/1> overrides it, _SUN (metres of blur a metre behind the edge: 0.02; the real sun's
// is 0.005), _MAX (the widest, metres: 0.8), _BLUR=0 (the noise left in)
static struct { NvnTexture *mask, *of; VkImageView depth; float fx, fy; } soft;  // (of: the depth's texture)
static bool soft_on(void) {
    static int env = -2;  // (read once: asked on every draw)
    if (env == -2) { const char *e = getenv("LARECOMP_SOFT"); env = e ? atoi(e) != 0 : -1; }
    return env >= 0 ? env : g_settings.soft_shadows;
}
int vk_soft_known(void) { return sun_known; }  // (F1)

// The draw that fills the sun shadow mask, with its twin ready: the twin's program, or NULL
static Prog *sun_draw(Prog *pr) {
    if (!soft_on() || !st.rt.ncolor || !st.rt.color[0] || st.rt.color[0]->format != 0x01 || pr->twin_none || !pr->fi || !light_alt()) return NULL;
    for (int i = 1; i < st.rt.ncolor; i++) if (st.rt.color[i]) return NULL;  // (the game sets all eight, the rest empty)
    Prog *t = sun_twin(pr);
    if (!t) return NULL;
    soft_row[0] = gtao_env("LARECOMP_SOFT_SUN", 0.02f), soft_row[1] = gtao_env("LARECOMP_SOFT_MAX", 0.8f);
    float rays;
    ray_budget(1, 1, &rays, &soft_row[2]);
    return t;
}
// (drawn: its noise is taken out when the pass ends)
static void sun_mark(Prog *pr) {
    NvnTexture *t = st.rt.color[0];
    const float *vp = st.viewport[0];
    NvnTexEntry *de = gtao_tex_entry(pr->fi, 0);
    soft.mask = t, soft.of = de ? de->tex : NULL, soft.depth = de && de->tex->backend ? vk_view(de->tex, &de->view, de->has_view, false, pr->fi->tex[0].type) : VK_NULL_HANDLE;
    soft.fx = vp[2] > 0 ? fminf(1, (vp[0] + vp[2]) / (float)t->width) : 1, soft.fy = vp[3] > 0 ? fminf(1, (vp[1] + vp[3]) / (float)t->height) : 1;
}
static void sun_blur_pending(void) {
    if (!soft.mask) return;
    TexBackend *tb = soft.mask->backend;
    soft.mask = NULL;
    static int on = -1;
    if (on < 0) on = gtao_env("LARECOMP_SOFT_BLUR", 1) != 0;
    if (!on || !tb || !tb->image || !soft.depth) return;
    static const VkComponentMapping id = {0};
    VkImageView v = vk_image_view(tb, VK_IMAGE_VIEW_TYPE_2D, tb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!v) return;
    uint32_t w = (uint32_t)lroundf(content_extent((int)tb->width, tb->scalable, tb->sx, tb->ax) * soft.fx), h = (uint32_t)lroundf(content_extent((int)tb->height, tb->scalable, tb->sy, tb->ay) * soft.fy);
    if (!w || !h) return;
    TexBackend *tmp = post_image_f(18, tb->width, tb->height, VK_FORMAT_R8_UNORM);
    VkCommandBuffer cb = vk_cmd();
    float pc[32] = {(float)w, (float)h, 1};
    post_pc_big = pc;
    post_area_w = w, post_area_h = h;
    post_pass(cb, "sun_blur.frag", (VkImageView[]){v, soft.depth}, 2, tmp, NULL, false);
    pc[2] = 2;
    post_pass(cb, "sun_blur.frag", (VkImageView[]){post_view(tmp), soft.depth}, 2, tb, NULL, false);
    post_area_w = post_area_h = 0;
    post_pc_big = NULL;
}

// Before a lighting draw, after the passes: what its twin reads (lit_view, lit_row). false: nothing of ours for it
static bool lit_inputs(Prog *pr) {
    extern uint64_t renderer_exec_frame(void);
    memset(lit_view, 0, sizeof lit_view), memset(lit_row, 0, sizeof lit_row);
    lit_view[0] = contact_view, lit_row[0][0] = contact_view != VK_NULL_HANDLE;
    // the ambient occlusion and the reflections are of the frame's main view: not for another scene's lighting (its own depth or camera)
    static int occ = -1;  // (LARECOMP_REFL_OCC=0: the reflections as without occlusion)
    if (occ < 0) occ = !getenv("LARECOMP_REFL_OCC") || atoi(getenv("LARECOMP_REFL_OCC")) != 0;
    NvnTexEntry *de = gtao_tex_entry(pr->fi, 1);
    const Range *cam = &st.ubuf[1][2];
    bool ao = gtao.ao && occ && light_alt() && gtao.pc[30] < 2;
    if (ao && gtao.ready == renderer_exec_frame() + 1 && gtao.hdep && de && de->tex == gtao.dtex && cam->addr && cam->size >= 22 * 16 &&
        !memcmp((const float *)(uintptr_t)cam->addr + 12 * 4, gtao.cam, sizeof gtao.cam) && lit_twin(pr) && pr->refl_part) {
        lit_view[1] = gtao.ao;
        lit_view[3] = gtao.hdep;
        float *a = lit_row[1];
        a[0] = gtao.pc[24], a[1] = gtao.pc[25], a[2] = gtao.pc[21], a[3] = 1;
        memcpy(lit_row[3], gtao.texel, sizeof gtao.texel);
    }
    return lit_view[0] || lit_view[3];
}

// The inverse of a 4x4 matrix (Gauss-Jordan, in double: the world is kilometres wide); false: it has none
static bool mat4_inverse(const float *m, double out[4][4]) {
    double a[4][8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : i == j - 4;
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int i = c + 1; i < 4; i++) if (fabs(a[i][c]) > fabs(a[p][c])) p = i;
        if (!(fabs(a[p][c]) > 1e-15)) return false;
        for (int j = 0; j < 8; j++) { double x = a[c][j]; a[c][j] = a[p][j], a[p][j] = x; }
        for (int i = 0; i < 4; i++) {
            if (i == c) continue;
            double f = a[i][c] / a[c][c];
            for (int j = c; j < 8; j++) a[i][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[i][j] = a[i][j + 4] / a[i][i];
    return true;
}

// Before a lighting draw (outside any pass): the contact shadows for its camera and sun, into post image 14 (R8, the
// scene's size; 13 before the noise is taken out). contact_view stays empty where there is nothing to do: off, no sun, no shadow mask from this scene.
static void contact_before_lighting(Prog *pr) {
    extern uint64_t renderer_exec_frame(void);
    static uint64_t done;  // (the frame contact_view is of, + 1)
    static float key[24];  // (... and its depth, camera and sun: a second scene in a frame has its own)
    if (!contact_on()) { contact_view = VK_NULL_HANDLE, done = 0; return; }
    NvnTexEntry *de = gtao_tex_entry(pr->fi, 1);
    const Range *cam = &st.ubuf[1][2], *sun = &st.ubuf[1][1];
    uint64_t frame = renderer_exec_frame();
    float k[24] = {0};
    bool ok = de && renderer_format_is_depth(de->tex->format) && de->tex->backend && cam->addr && cam->size >= 22 * 16 && sun->addr && sun->size >= 9 * 16;
    if (ok) {
        memcpy(k, (const float *)(uintptr_t)cam->addr + 12 * 4, 16 * sizeof(float));
        memcpy(k + 16, (const void *)(uintptr_t)sun->addr, 3 * sizeof(float));
        memcpy(k + 20, &de->tex, sizeof de->tex);
    }
    if (done == frame + 1 && !memcmp(k, key, sizeof key)) return;  // (this scene's: made already)
    memcpy(key, k, sizeof key), done = frame + 1;
    contact_view = VK_NULL_HANDLE;
    if (!ok || !lit_twin(pr)) return;
    // the mask: one drawn for this scene (half the depth's size), not a stand-in where the scene has no sun shadows
    NvnTexEntry *me = gtao_tex_entry(pr->fi, pr->contact_mask);
    if (!me || me->tex->format != 0x01 || !me->tex->backend || !((TexBackend *)me->tex->backend)->scalable || me->tex->width * 2 != de->tex->width || me->tex->height * 2 != de->tex->height) return;
    const float *l = k + 16, *col = (const float *)(uintptr_t)sun->addr + 4;
    float len = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]), lum = 0;
    for (int i = 0; i < 6; i++) for (int c = 0; c < 3; c++) lum = fmaxf(lum, col[i * 4 + c]);  // (one colour a kind of material)
    if (!(len > 0.1f && len < 10) || !(lum > 0.001f)) return;  // (no sun)
    float m[16], ju, jv, flip = gtao_env("LARECOMP_GTAO_FLIPY", -1.0f);
    memcpy(m, k, sizeof m);
    // (DLSS / FSR's jitter, as gtao_before_lighting: with it in the matrix, the pixels its inverse gives are the drawn ones)
    if (scene_jitter(&ju, &jv)) for (int r = 0; r < 4; r++) m[12 + r] -= 2 * ju * m[r] + 2 * jv * flip * m[4 + r];
    double inv[4][4];
    if (!mat4_inverse(m, inv)) return;
    VkImageView dv = vk_view(de->tex, &de->view, de->has_view, false, pr->fi->tex[1].type), nv = VK_NULL_HANDLE;
    VkImageView mv = vk_view(me->tex, &me->view, me->has_view, false, pr->fi->tex[pr->contact_mask].type);
    for (int i = 2; i < pr->fi->ntex && !nv; i++) {  // (the G-buffer's normals: gtao_before_lighting)
        NvnTexEntry *e = gtao_tex_entry(pr->fi, i);
        if (e && e->tex->format == 0x25 && e->tex->width == de->tex->width && e->tex->height == de->tex->height)
            nv = vk_view(e->tex, &e->view, e->has_view, false, pr->fi->tex[i].type);
    }
    if (!dv || !nv || !mv) return;
    TexBackend *db = de->tex->backend, *mb = me->tex->backend;
    uint32_t cw, ch, mw, mh;
    // (gtao.fx / fy are put back: with two lit scenes in a frame, GTAO's and the water's are the first one's to the end)
    const float fx = gtao.fx, fy = gtao.fy;
    lighting_region(de, &cw, &ch);
    gtao_content(mb, &mw, &mh);
    gtao.fx = fx, gtao.fy = fy;
    // pc: r0..r2 what a metre along world x, y, z adds to a point's clip x, y and w (each row's .xyw), and in their last
    // place 1 / w's factor and constant in the depth, and the thickness; dir the same for a metre towards the sun, and the
    // ray's length; sun the direction to it, and the ndc y sign; sz the picture and the mask in texels; prm the most
    // pixels a ray takes, its most steps, how much of it (metres) behind something is a full shadow, a metre's height at
    // w = 1 in pixels; noise its pattern
    float pc[32] = {0}, to[3] = {-l[0] / len, -l[1] / len, -l[2] / len}, rays;
    static const int xyw[3] = {0, 1, 3};
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) pc[r * 4 + c] = (float)inv[r][xyw[c]], pc[12 + c] += to[r] * (float)inv[r][xyw[c]];
    pc[3] = m[11], pc[7] = m[15];
    pc[11] = gtao_env("LARECOMP_CONTACT_THICKNESS", 0.05f);
    pc[15] = gtao_env("LARECOMP_CONTACT_LENGTH", 0.25f);
    memcpy(pc + 16, to, sizeof to);
    pc[19] = flip;
    pc[20] = (float)cw, pc[21] = (float)ch, pc[22] = (float)mw, pc[23] = (float)mh;
    pc[24] = 0.07f * (float)ch;
    pc[25] = gtao_env("LARECOMP_CONTACT_STEPS", 12);
    pc[26] = gtao_env("LARECOMP_CONTACT_FULL", 0.035f);
    double up = sqrt(inv[0][1] * inv[0][1] + inv[1][1] * inv[1][1] + inv[2][1] * inv[2][1]);  // (clip y a metre up the picture)
    pc[27] = (float)(up * 0.5 * ch);
    ray_budget(1, 1, &rays, &pc[28]);
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    TexBackend *raw = post_image_f(13, db->width, db->height, VK_FORMAT_R8_UNORM), *out = post_image_f(14, db->width, db->height, VK_FORMAT_R8_UNORM);
    VkImageView in[3] = {dv, nv, mv};
    post_pc_big = pc;
    post_area_w = cw, post_area_h = ch;
    post_pass(cb, "contact.frag", in, 3, raw, NULL, false);
    post_pass(cb, "contact_blur.frag", (VkImageView[]){post_view(raw), dv}, 2, out, NULL, false);
    post_area_w = post_area_h = 0;
    post_pc_big = NULL;
    contact_view = post_view(out);
    static int nlog;
    static uint32_t lw, lh;
    if (nlog < 12 && (cw != lw || ch != lh))
        nlog++, lw = cw, lh = ch, LOG("[contact] on: %ux%u of %ux%u, mask %ux%u, to the sun (%.2f, %.2f, %.2f)\n", cw, ch, db->width, db->height, mw, mh,
                                      to[0], to[1], to[2]);
    static long shot = -1;
    if (shot < 0) { const char *e = getenv("LARECOMP_CONTACT_SHOT"); shot = e ? atol(e) : 0; }
    if (shot && frame >= (uint64_t)shot) shot = 0, renderer_save_texture_tex(out, "build/contact.png");
}

// ================================================================== water reflections
// Pokémon Z-A's water (fountains, ponds...) is a see-through surface drawn onto the lit image after the lighting -
// blended, writing its depth, and reading the scene's depth (for its soft edges) - with no reflection of the world
// around it. Before the frame's first such draw the depth and the lit image are copied (water_before); once the
// game moves on to another target (begin_pass), wherever the depth changed is the water's surface, and
// water_ssr.frag blends what it mirrors onto it (water_apply). F1 > Water reflections; LARECOMP_WATER=0 / 1 overrides
// it, _STRENGTH (1), _DEBUG=1 (the reflection alone). The same pass also darkens and tints the water by its depth (the
// depth before it is the floor), lights its floor with caustics and gives it the stylized vivid look: F1 > Water depth /
// Water caustics / Vivid water (LARECOMP_WATER_DEPTH / _CAUSTICS / _VIVID=0 / 1 override them). Those need dual-source
// blending (the game's water x a per-channel transmittance, plus light): without it only the reflections.
static struct { bool pending; uint64_t frame; NvnTexture *target, *depth; TexBackend dsnap, csnap; } water;

static int water_env(const char *name) {  // (-1: not set)
    const char *e = getenv(name);
    return e ? atoi(e) != 0 : -1;
}
static bool water_reflect_on(void) {
    static int env = -2;
    if (env == -2) env = water_env("LARECOMP_WATER");
    return env >= 0 ? env : g_settings.water_ssr;
}
static int water_extras(void) {  // bits: 1 depth, 2 caustics, 4 vivid (0 without dual-source blending)
    static int dual = -1, ed = -2, ec, ev;
    if (dual < 0) {
        VkPhysicalDeviceFeatures f;
        vkGetPhysicalDeviceFeatures(g_vk.phys, &f);
        dual = f.dualSrcBlend != 0;
    }
    if (ed == -2) ed = water_env("LARECOMP_WATER_DEPTH"), ec = water_env("LARECOMP_WATER_CAUSTICS"), ev = water_env("LARECOMP_WATER_VIVID");
    if (!dual) return 0;
    return (ed >= 0 ? ed : g_settings.water_depth) | (ec >= 0 ? ec : g_settings.water_caustics) << 1 |
           (ev >= 0 ? ev : g_settings.water_vivid) << 2;
}
static bool water_on(void) { return water_reflect_on() || water_extras(); }  // (the water pass runs)
// How the reflections are found: 0 the screen search alone, 1 the picture mirrored in the water's plane (SSPR, below the
// planar ones), 2 the scene drawn again from a mirrored camera (planar). F1 > Reflection method; LARECOMP_WATER_MODE
static int water_mode(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("LARECOMP_WATER_MODE"); env = e ? atoi(e) : -1; }
    return !water_reflect_on() ? 0 : env >= 0 ? env : g_settings.water_mode;
}

// A water surface: blended onto the lit image, writing depth, reading a depth texture
static bool water_is_surface(Prog *pr) {
    if (!water_on() || !gtao.target || st.rt.color[0] != gtao.target || !st.color_state[0] || !st.ds[0] || !st.ds[1] ||
        !st.rt.depth || !pr || !pr->fi)
        return false;
    for (int i = 0; i < pr->fi->ntex; i++) {
        NvnTexEntry *e = gtao_tex_entry(pr->fi, i);
        if (e && renderer_format_is_depth(e->tex->format)) return true;
    }
    return false;
}

// d: an image like s (its format and size: made again when they change); copies s's aspect (colour or depth) into it
static bool water_copy(TexBackend *d, TexBackend *s, VkImageAspectFlags aspect) {
    if (d->image && (d->width != s->width || d->height != s->height || d->format != s->format)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = s->format,
                                .extent = {s->width, s->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return false; }
        d->format = s->format; d->width = s->width; d->height = s->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = s->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    VkImageCopy c = {.srcSubresource = {aspect, 0, 0, 1}, .dstSubresource = {aspect, 0, 0, 1}, .extent = {s->width, s->height, 1}};
    rec_CmdCopyImage(vk_cmd(), s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    return true;
}

static void water_before(void) {
    extern uint64_t renderer_exec_frame(void);
    uint64_t frame = renderer_exec_frame();
    if (water.frame == frame + 1) return;  // (the frame's first water only)
    water.frame = frame + 1;
    TexBackend *db = st.rt.depth->backend, *cb = gtao.target->backend;
    if (!db || !cb || !db->image || !cb->image || db->levels < 1) return;
    vk_end_pass();
    vk_full_barrier(vk_cmd());
    if (!water_copy(&water.dsnap, db, VK_IMAGE_ASPECT_DEPTH_BIT) || !water_copy(&water.csnap, cb, VK_IMAGE_ASPECT_COLOR_BIT)) return;
    vk_full_barrier(vk_cmd());
    water.pending = true, water.target = gtao.target, water.depth = st.rt.depth;
}

static bool planar_inputs(VkImageView *lit, VkImageView *depth, float *y);  // (planar water reflections: below)
static bool sspr_run(VkImageView dpre, VkImageView cpre, const TexBackend *tb, float *wpc, VkImageView *out);  // (and SSPR)
static void water_apply_pending(void) {
    if (!water.pending || st.rt.color[0] == water.target) return;  // (still drawing onto the lit image: later)
    water.pending = false;
    TexBackend *tb = water.target ? water.target->backend : NULL, *db = water.depth ? water.depth->backend : NULL;
    if (!tb || !db || !tb->image || !db->image) return;
    static const VkComponentMapping id = {0};
    VkImageView dnow = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView dpre = vk_image_view(&water.dsnap, VK_IMAGE_VIEW_TYPE_2D, water.dsnap.format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView cpre = post_view(&water.csnap), probe = water_probe;
    water_probe = VK_NULL_HANDLE;  // (this frame's lighting's: its texture may be gone by the next)
    if (!dnow || !dpre || !cpre || !probe) return;  // (no reflection cube in this frame's lighting: none)
    extern uint64_t renderer_exec_frame(void);
    float pc[32];
    memcpy(pc, gtao.pc, sizeof pc);
    int extras = water_extras();
    pc[20] = water_reflect_on() ? gtao_env("LARECOMP_WATER_STRENGTH", 1.0f) : 0;
    pc[21] = (float)extras;  // (bits: 1 depth, 2 caustics, 4 vivid)
    pc[23] = (float)(renderer_exec_frame() % 36000) / 60.0f;  // (the ripples' time, in seconds)
    uint32_t cw, ch;
    gtao_content(tb, &cw, &ch);
    pc[24] = (float)cw / (float)tb->width, pc[25] = (float)ch / (float)tb->height;  // (the mirrored scene fills as much of its images)
    pc[26] = (float)cw, pc[27] = (float)ch;
    pc[28] = gtao_env("LARECOMP_WATER_ABSORB", 1.0f);     // (depth: how fast the light fades per metre, x)
    pc[29] = gtao_env("LARECOMP_WATER_CAUSTIC_K", 1.0f);  // (caustics' brightness, x)
    pc[30] = gtao_env("LARECOMP_WATER_DEBUG", 0);
    post_pc_big = pc;
    // (inputs 4, 5: the mirror image and its depth - planar_inputs -, or stand-ins the shader doesn't read: bit 8 off)
    VkImageView in[6] = {dnow, dpre, cpre, probe, cpre, dnow};
    if (planar_inputs(&in[4], &in[5], &pc[31])) pc[21] += 8;
    else if (sspr_run(dpre, cpre, tb, pc, &in[4])) pc[21] += 16;
    post_area_w = cw, post_area_h = ch;
    post_mips_last = true;  // (the cube: its smaller levels for the blur and the cap)
    // (kind 6: dual-source - the game's water x a per-channel transmittance, plus reflection and light; 5: alpha)
    post_pass_ex(vk_cmd(), extras ? "water_ssr2.frag" : "water_ssr.frag", in, 6, tb, NULL, false, NULL,
                 pc[30] != 0 ? 0 : extras ? 6 : 5);
    post_area_w = post_area_h = 0;
    post_pc_big = NULL, post_mips_last = false;
    static int nlog;
    if (nlog++ < 2) LOG("[water] on: %ux%u, reflection strength %.2f, depth %d, caustics %d, vivid %d\n", cw, ch,
                        pc[20], extras & 1, extras >> 1 & 1, extras >> 2 & 1);
    extern void planar_level_probe(VkImageView dnow, VkImageView dpre, const float *pc);
    planar_level_probe(dnow, dpre, pc);
}

// ================================================================== planar water reflections
// The screen-space reflections above only find what the picture shows: not the underside of a bridge over the water,
// not the back of what faces the camera. Z-A's water is level, so its exact mirror image is the scene drawn from a
// camera mirrored in the water's plane. Each G-buffer draw (4+ colour targets, the scene's depth: planar_capture) is
// kept - its state as the state cache had it (ss), its descriptor sets with the vertex set made again around a
// mirrored copy of its camera (constant buffer 5's rows 0-3: mv_note_draw), its call - and when the G-buffer pass ends
// (begin_pass), all of them are drawn again into images like its targets at a fraction of the size, with the faces'
// winding flipped. The mirrored camera's depth row is replaced by one that clips everything below the water (an
// oblique near plane: depth = 1 - k (y - h) / w, reversed and monotonic along each ray), so the pool's floor doesn't
// hide the world above it, and no shader changes. Only within one submission: when one came between the draws and
// the replay, that frame has none. F1 > Reflection method: Mirrored scene (LARECOMP_WATER_MODE=2). The water shader
// reads the lit image at each water pixel's own uv (a point of the plane is where it was), water at another level keeps
// the screen search; the game's light volumes aren't drawn again, so lamps light the mirror less than the scene.
// LARECOMP_PLANAR_Y=<height> (the water's plane), _SCALE (0.5), _DUMP=<frame> (the images -> build/planar_<i>.png).
#define PL_K 0.25f  // (the clip row's slope: k (y - h) must stay below w for what is seen; 4 x the height over w is cut)
typedef struct {
    Pipe *pp;
    VkPipelineLayout layout;
    uint32_t streams;
    __typeof__(ss) s;
    VkDescriptorSet sets[2];
    uint32_t ndyn, dyn[2 * MAX_BIND];
    bool gmem, gdirect;
    VkDescriptorSet gset;
    uint32_t gindex, gd[GMEM_DIRECT_MAX * 4];
    PlDrawCall dc;
} PlDraw;
static struct {
    PlDraw *d;
    int n, cap, dropped;
    uint64_t frame, done, seq;  // (the frame captured, the one replayed, the submission the draws are in)
    NvnTexture *rt0;            // (the G-buffer's first target)
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, w, h;
    float y;                    // the water's plane
    struct { uint64_t src; uint64_t size; float data[1024]; } cb[8];  // (mirrored copies of the frame's constant buffers 5)
    int ncb;
    TexBackend img[15];         // (0-7 like the G-buffer's targets, 8 its depth, 9-11 like the lighting's targets, 12 that
                                // depth as the unclipped mirror's: R32F; SSPR: 13 the projection hash, 14 its colours)
    float scale;
    NvnTexture *gtex[8], *gdepth;  // (the G-buffer's targets: the lighting reads them as textures)
    float vpm[16], vpm_std[16]; // (the mirrored camera - planar_matrix of the first constant buffer 5 -, and unclipped)
    uint64_t lit_done;          // (the frame whose lighting was drawn again: planar_light)
    float lcb[1024];            // (the lighting's camera, mirrored)
} pl;
static struct { VkBuffer buf; VmaAllocation mem; float *ptr; uint64_t seq[4], seen; int next; bool have; } pl_lv;  // (planar_level_probe)

// For the water pass: this frame's mirror image, its depth (image 12: the game's projection, so the shader's own
// wpos gives the mirrored point) and the plane they were drawn for. False: no reflection was drawn this frame.
static bool planar_inputs(VkImageView *lit, VkImageView *depth, float *y) {
    extern uint64_t renderer_exec_frame(void);
    if (!planar_on() || pl.lit_done != renderer_exec_frame() || !pl.img[9].image || !pl.img[12].image) return false;
    *lit = post_view(&pl.img[9]), *depth = post_view(&pl.img[12]), *y = pl.y;
    return true;
}

static bool planar_on(void) { return water_mode() == 2; }

// The pass's first colour target when it has 4 or more (the G-buffer: its slot 0 is empty), else NULL - a depth-only
// pass before it binds the slots with nothing in them
static NvnTexture *planar_gbuf_target(void) {
    NvnTexture *first = NULL;
    int n = 0;
    for (int i = 0; i < 8; i++) if (st.rt.color[i]) { if (!first) first = st.rt.color[i]; n++; }
    return n >= 4 ? first : NULL;
}

// m: a view-projection (by columns); out: the same seen in the mirror of the plane y = h, its depth row clipping below
// it (clip false: the depth row as the game's - the lighting's depth, planar_light)
static void planar_matrix(const float *m, float h, float *out, bool clip) {
    float r[16];
    for (int i = 0; i < 4; i++) {
        r[0 + i] = m[0 + i];                       // (x R: column 1 negated, column 3 += 2h column 1)
        r[4 + i] = -m[4 + i];
        r[8 + i] = m[8 + i];
        r[12 + i] = m[12 + i] + 2 * h * m[4 + i];
    }
    const float plane[4] = {0, 1, 0, -h};
    memcpy(out, r, sizeof r);
    if (clip)
        for (int c = 0; c < 4; c++) out[c * 4 + 2] = r[c * 4 + 3] - PL_K * plane[c];
}

static void planar_capture(Prog *pr, Pipe *pp, uint32_t streams, const VkDescriptorSet sets[2], uint32_t ndyn, const uint32_t *dyn,
                           uint32_t nv_dyn, bool gmem, const PlDrawCall *dc) {
    NvnTexture *rt = planar_gbuf_target();
    if (!rt || !fsr2_scene_pass()) return;
    Range c5 = st.ubuf[0][2];
    if (!((pr->vi->cbuf_mask >> 5) & 1) || !c5.addr || c5.size < 64) return;  // (no camera of its own to mirror)
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (pl.frame != f) {  // (the frame's first G-buffer draw)
        ring_unpin();
        ring_lost = false;
        pl.frame = f, pl.n = 0, pl.ncb = 0, pl.seq = submit_seq, pl.rt0 = rt;
        pl.ncolor = pass_ncolor, pl.depth = pass_depth, pl.stencil = pass_stencil, pl.w = pass_w, pl.h = pass_h;
        memcpy(pl.color, pass_color, sizeof pl.color);
        memcpy(pl.gtex, st.rt.color, sizeof pl.gtex), pl.gdepth = st.rt.depth;
        if (getenv("LARECOMP_PLANAR_Y")) pl.y = gtao_env("LARECOMP_PLANAR_Y", 0.0f), pl_lv.have = true;
        pl.scale = gtao_env("LARECOMP_PLANAR_SCALE", 0.5f);
    }
    // (no water height yet; or no water in the picture for 2 s - its draws, or too few of its pixels -: nothing to mirror,
    // and walking the city costs nothing. Coming back to it, the screen's reflections until the height is read again)
    static int fixed_y = -1;
    if (fixed_y < 0) fixed_y = getenv("LARECOMP_PLANAR_Y") != NULL;
    if (!pl_lv.have || (!fixed_y && f - pl_lv.seen > 120)) return;
    if (rt != pl.rt0 || ring_lost) return;  // (another such pass in the frame: the first only)
    if (!ring_pin) ring_pin = vk_pending_seq();  // (the copies of what is kept stay until the replay: planar_replay_pending)
    uint64_t size = c5.size > sizeof pl.cb[0].data ? sizeof pl.cb[0].data : c5.size;
    int ci = 0;
    while (ci < pl.ncb && (pl.cb[ci].src != c5.addr || pl.cb[ci].size != size)) ci++;
    if (ci == pl.ncb) {
        if (pl.ncb == 8) return;
        pl.ncb++;
        pl.cb[ci].src = c5.addr, pl.cb[ci].size = size;
        memcpy(pl.cb[ci].data, (const void *)(uintptr_t)c5.addr, size);
        planar_matrix((const float *)(uintptr_t)c5.addr, pl.y, pl.cb[ci].data, true);
        if (ci == 0) {
            memcpy(pl.vpm, pl.cb[0].data, sizeof pl.vpm);
            planar_matrix((const float *)(uintptr_t)c5.addr, pl.y, pl.vpm_std, false);
        }
    }
    // the vertex set again, around the mirrored copy (its range as the original's: the copy is that long)
    st.ubuf[0][2].addr = (uint64_t)(uintptr_t)pl.cb[ci].data, st.ubuf[0][2].size = size;
    uint32_t mdyn[2 * MAX_BIND], mn = 0;
    VkDescriptorSet mset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, mdyn, &mn);
    st.ubuf[0][2] = c5;
    if (mn != nv_dyn || ndyn > 2 * MAX_BIND) return;
    if (pl.n == pl.cap) {
        int cap = pl.cap ? pl.cap * 2 : 1024;
        PlDraw *d = realloc(pl.d, (size_t)cap * sizeof *d);
        if (!d) return;
        pl.d = d, pl.cap = cap;
    }
    PlDraw *d = &pl.d[pl.n++];
    d->pp = pp, d->layout = pr->layout, d->streams = streams, d->s = ss;
    d->sets[0] = mset, d->sets[1] = sets[1];
    d->ndyn = ndyn;
    memcpy(d->dyn, mdyn, mn * sizeof mdyn[0]);
    memcpy(d->dyn + mn, dyn + nv_dyn, (ndyn - nv_dyn) * sizeof dyn[0]);
    d->gmem = gmem;
    if (gmem) d->gset = gm_last.set, d->gindex = gm_last.index, d->gdirect = gm_last.direct, memcpy(d->gd, gm_last.gd, sizeof d->gd);
    d->dc = *dc;
}

// i: 0-7 a colour target, 8 the depth; made again when the format or size changes
static TexBackend *planar_image(int i, VkFormat f, uint32_t w, uint32_t h) {
    TexBackend *d = &pl.img[i];
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        bool ds = i == 8;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = i == 13 ? VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                                         : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         (ds ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return NULL; }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1; d->samples = 1;
        d->aspect = !ds ? VK_IMAGE_ASPECT_COLOR_BIT
                  : VK_IMAGE_ASPECT_DEPTH_BIT | (pl.stencil != VK_FORMAT_UNDEFINED ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// The water's height for the mirror (LARECOMP_PLANAR_Y overrides it): after the water pass, water_level.frag averages
// the world height of a grid of the picture's water pixels (where the depth changed) into a 1 x 1 image; that is copied
// into one of four host-visible slots and read once its submission is done - a few frames later, which the level
// (still water) allows. No water seen: the last height stays.
void planar_level_probe(VkImageView dnow, VkImageView dpre, const float *pc) {
    extern uint64_t renderer_exec_frame(void);
    if (water_mode() == 0) return;
    if (!pl_lv.buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4 * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &pl_lv.buf, &pl_lv.mem, &info) != VK_SUCCESS) { pl_lv.buf = VK_NULL_HANDLE; return; }
        pl_lv.ptr = info.pMappedData;
    }
    uint64_t done = vk_completed_seq();  // (the oldest slot whose copy the GPU finished: the newest such height)
    for (int i = 0; i < 4; i++) {
        int s = (pl_lv.next + i) & 3;
        if (!pl_lv.seq[s] || pl_lv.seq[s] > done) continue;
        vmaInvalidateAllocation(g_vk.vma, pl_lv.mem, (VkDeviceSize)s * 16, 16);
        const float *v = pl_lv.ptr + s * 4;
        if (v[1] >= 4) pl.y = v[0], pl_lv.have = true, pl_lv.seen = renderer_exec_frame();  // (enough water samples)
        pl_lv.seq[s] = 0;
    }
    // (a level is still for much longer than this, and its 2592 reads, one after another, took 0.2 ms of each frame)
    static int turn;
    if (turn++ & 7) return;
    static TexBackend img;
    if (!img.image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32G32B32A32_SFLOAT,
                                .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &img.image, &img.mem, NULL) != VK_SUCCESS) { img.image = VK_NULL_HANDLE; return; }
        img.format = VK_FORMAT_R32G32B32A32_SFLOAT; img.width = img.height = 1; img.depth = img.layers = img.levels = 1;
        img.samples = 1; img.aspect = VK_IMAGE_ASPECT_COLOR_BIT; img.base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), img.image, img.aspect);
    }
    float p[32];
    memcpy(p, pc, sizeof p);
    post_pc_big = p;
    VkImageView in[2] = {dnow, dpre};
    post_pass_ex(vk_cmd(), "water_level.frag", in, 2, &img, NULL, true, NULL, 0);
    post_pc_big = NULL;
    int s = pl_lv.next;
    pl_lv.next = (s + 1) & 3;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = (VkDeviceSize)s * 16, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {1, 1, 1}};
    rec_CmdCopyImageToBuffer(cb, img.image, VK_IMAGE_LAYOUT_GENERAL, pl_lv.buf, 1, &c);
    vk_full_barrier(cb);
    pl_lv.seq[s] = vk_pending_seq();
}

// One captured draw into the open pass (its images w x h at s times the game's). flip: the mirrored winding. e: what this
// pass has so far, zeroed at its start - the state cache's filtering doesn't know this pass, and replaying everything
// for each draw was nearly all of the mirrored scene's CPU cost (LARECOMP_VK_STATE_FILTER=0: everything, as draw_ does)
typedef struct { const PlDraw *prev; VkBuffer ib; VkDeviceSize io; VkIndexType it; uint32_t vb_known; VkBuffer vb[17]; VkDeviceSize vo[17]; } PlEmit;
static void planar_emit(VkCommandBuffer cb, const PlDraw *d, float s, uint32_t w, uint32_t h, bool flip, PlEmit *e) {
    const __typeof__(ss) *q = &d->s;
    bool f = ss_enabled();
    const PlDraw *pd = f ? e->prev : NULL;
    const __typeof__(ss) *p = pd ? &pd->s : NULL;
#define PL_NEW(x) (!p || p->x != q->x)
#define PL_NEWM(x) (!p || memcmp(&p->x, &q->x, sizeof q->x))
    if (!pd || pd->pp != d->pp) rec_CmdBindPipelineObj(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d->pp);
    if (g_vk.vids && PL_NEWM(vi)) set_vertex_input(cb, &q->vi);
    if (PL_NEW(dt)) rec_CmdSetDepthTestEnable(cb, q->dt);
    if (PL_NEW(dw)) rec_CmdSetDepthWriteEnable(cb, q->dw);
    if (PL_NEW(dop)) rec_CmdSetDepthCompareOp(cb, q->dop);
    if (PL_NEW(sten)) rec_CmdSetStencilTestEnable(cb, q->sten);
    for (int fc = 0; fc < 2; fc++) {
        if (!PL_NEWM(sface[fc])) continue;
        VkStencilFaceFlags face = fc ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
        const uint32_t *v = q->sface[fc];
        rec_CmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
        rec_CmdSetStencilCompareMask(cb, face, v[4]);
        rec_CmdSetStencilWriteMask(cb, face, v[5]);
        rec_CmdSetStencilReference(cb, face, v[6]);
    }
    if (PL_NEWM(bc)) rec_CmdSetBlendConstants(cb, q->bc);
    if (PL_NEW(cull)) rec_CmdSetCullMode(cb, q->cull);
    if (PL_NEW(ff)) rec_CmdSetFrontFace(cb, !flip ? q->ff : q->ff == VK_FRONT_FACE_CLOCKWISE ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
    if (PL_NEW(topo)) rec_CmdSetPrimitiveTopology(cb, q->topo);
    if (PL_NEW(pre)) rec_CmdSetPrimitiveRestartEnable(cb, q->pre);
    if (PL_NEW(dbe)) rec_CmdSetDepthBiasEnable(cb, q->dbe);
    if (PL_NEWM(db)) rec_CmdSetDepthBias(cb, q->db[1], q->db[2], q->db[0]);
    if (PL_NEWM(vp)) {
        VkViewport vp = q->vp;
        vp.x *= s, vp.y *= s, vp.width *= s, vp.height *= s;
        rec_CmdSetViewport(cb, 0, 1, &vp);
    }
    if (PL_NEWM(sc)) {
        int32_t x0 = (int32_t)floorf(q->sc.offset.x * s), y0 = (int32_t)floorf(q->sc.offset.y * s);
        int32_t x1 = (int32_t)ceilf((q->sc.offset.x + (float)q->sc.extent.width) * s), y1 = (int32_t)ceilf((q->sc.offset.y + (float)q->sc.extent.height) * s);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int32_t)w) x1 = (int32_t)w;
        if (y1 > (int32_t)h) y1 = (int32_t)h;
        VkRect2D sc = {{x0, y0}, {(uint32_t)(x1 > x0 ? x1 - x0 : 0), (uint32_t)(y1 > y0 ? y1 - y0 : 0)}};
        rec_CmdSetScissor(cb, 0, 1, &sc);
    }
#undef PL_NEW
#undef PL_NEWM
    bool same_layout = pd && pd->layout == d->layout;
    if (!same_layout || pd->sets[0] != d->sets[0] || pd->sets[1] != d->sets[1] || pd->ndyn != d->ndyn ||
        memcmp(pd->dyn, d->dyn, d->ndyn * sizeof d->dyn[0]))
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d->layout, 0, 2, d->sets, d->ndyn, d->ndyn ? d->dyn : NULL);
    if (d->gmem) {
        bool same = same_layout && pd->gmem && pd->gset == d->gset && pd->gindex == d->gindex;
        if (!same) rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d->layout, d->gindex, 1, &d->gset, 0, NULL);
        if (d->gdirect && !(same && pd->gdirect && !memcmp(pd->gd, d->gd, sizeof d->gd)))
            rec_CmdPushConstants(cb, d->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof d->gd, d->gd);
    }
    if ((d->dc.kind == 1 || (d->dc.kind == 2 && d->dc.indexed)) && (!f || e->ib != q->ib || e->io != q->io || e->it != q->it)) {
        rec_CmdBindIndexBuffer(cb, q->ib, q->io, q->it);
        e->ib = q->ib, e->io = q->io, e->it = q->it;
    }
    for (int i = 0; i < 17; i++) {
        if (!(d->streams & (1u << i))) continue;
        if (f && (e->vb_known & (1u << i)) && e->vb[i] == q->vb[i] && e->vo[i] == q->vo[i]) continue;
        rec_CmdBindVertexBuffers(cb, (uint32_t)i, 1, &q->vb[i], &q->vo[i]);
        e->vb_known |= 1u << i, e->vb[i] = q->vb[i], e->vo[i] = q->vo[i];
    }
    if (d->dc.kind == 2) rec_CmdDrawIndirect(cb, d->dc.buf, d->dc.off, 1, d->dc.a, d->dc.indexed);
    else if (d->dc.kind == 1) rec_CmdDrawIndexed(cb, d->dc.a, d->dc.b, 0, d->dc.d, d->dc.e);
    else rec_CmdDraw(cb, d->dc.a, d->dc.b, d->dc.c, d->dc.e);
    e->prev = d;
}

// ================================================================== per-object motion vectors (DLAA)
// The temporal anti-aliasing's motion vectors follow the camera only (fsr2_mv.frag): a character that moves on its own
// gets the camera's motion, and DLSS / FSR keep its history where it was - a trail behind NPCs gesturing or walking.
// Z-A skins its characters with transform feedback (one program, model-space positions into an arena the draws read
// as vertex stream 0), at the same arena address every frame, and their draws then place them with constant buffers
// (camera and object). Each such draw in the scene pass is kept (as planar_capture keeps the G-buffer's), with a second
// vertex set made around last frame's copies of its constant buffers (kept per arena address); after the camera's
// motion pass the draws are drawn again with a variant of their vertex shader that runs the original twice - with
// last frame's positions (a copy of the arena taken at the end of last frame) and constant buffers, then with this
// frame's - and writes the difference into the motion image where the scene's depth shows the same surface. Measured
// walking down a street (LARECOMP_OBJMV_CHECK below): warping the last frame by the motion, the error on the characters
// went from 15.4 (camera motion) to 3.4 (the rest of the picture: 2.5), and standing NPCs got the camera's motion within
// 0.2 px. Only what is skinned this way: particles, effects and objects moved without bones keep the camera's motion.
// And the grass and other plants in the wind (objmv_sways): their vertex shaders bend the blades by a wind texture that the
// scene's constants (buffer 4) move along. The mesh and its instances stay as they are, so last frame's blade is the same
// draw with last frame's buffers 4 (wind), 5 (camera) and 6, one copy for all of them. With the camera's motion alone,
// blades next to the player were up to 10 pixels off at 4K from one frame to the next, and Frame generation drew them twice.
// Only while it makes frames. The built-in engine takes the motion as it is - with DLSS or DLAA the upscaler reads the same
// motion image, so the game's own frames get the plants' motion then too. DLSS Frame Generation gets it calmed, in an image of
// its own (fg_plants), and the upscaler goes on without. LARECOMP_WINDMV=0: off, 2: as it is, wherever the characters' is.
// With DLAA only; LARECOMP_OBJMV=0: off. LARECOMP_OBJMV_EPS: the depth match (relative, default 1e-4).
typedef struct {
    Prog *pr;
    Pipe *pp;
    uint32_t streams;
    __typeof__(ss) s;
    VkDescriptorSet sets[2];  // this frame's vertex set, last frame's
    uint32_t ndyn, dyn[4 * MAX_BIND];
    uint32_t off;             // stream 0's offset in the arena (the mirror), bytes
    bool wind;                // a plant in the wind, not a character
    PlDrawCall dc;
} MvDraw;
static struct {
    MvDraw *d;
    int n, cap;
    uint64_t frame, seq;
    uint64_t lo, hi;          // the arena range this frame's captured draws read (copied to the previous-frame arena)
    uint64_t plo, phi;        // last frame's
    VkBuffer prev;            // the previous frame's arena (as large as the mirror)
    VmaAllocation prev_mem;
    uint64_t prev_frame;      // the frame whose arena is in prev
    uint32_t prev_moves;      // xm_moves when it was copied (the mirror's window moved since: its offsets are stale)
    int captured, wind, no_prev, replayed, failed, built;  // (the frame's counts, logged; wind: the plants among the captured)
} mo;

// last frame's constant buffers, per arena address (one entry per character mesh)
typedef struct { uint64_t key, size, frame[2]; uint32_t mask, len[2][18], cap[2][18]; uint8_t *data[2][18]; } MvCbuf;
static MvCbuf mo_cb[2048];

// With DLAA only (FSR 2 / 3.1 read the same motion image but weren't tried with it), and for DLSS Frame Generation, which
// then gets an image of its own (fsr2_copy); LARECOMP_OBJMV=0: off
static int objmv_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = ENV("LARECOMP_OBJMV"); on = !e || atoi(e) != 0; }
    return on && (taa_kind() == TAA_DLAA || vk_fg_wants_motion());
}

// An entry not drawn in the last 2 frames is taken for a new mesh. Without that, the table filled up after travelling
// to a few areas, and from then on no new character got its motion (a 256-entry test build, walking to another area:
// ~47 characters' draws a frame drawn again instead of ~147).
static MvCbuf *mo_cbuf(uint64_t key, uint64_t f) {
    uint32_t i = (uint32_t)(key ^ (key >> 21)) & 2047;
    MvCbuf *stale = NULL;
    for (int k = 0; k < 2048; k++, i = (i + 1) & 2047) {
        MvCbuf *e = &mo_cb[i];
        if (e->key == key) return e;
        if (!e->key) { if (!stale) stale = e; break; }
        uint64_t last = e->frame[0] > e->frame[1] ? e->frame[0] : e->frame[1];
        if (!stale && last + 2 < f) stale = e;
    }
    if (!stale) return NULL;
    stale->key = key, stale->size = 0, stale->frame[0] = stale->frame[1] = 0;  // (its buffers are kept, for reuse)
    return stale;
}

// The draw's positions are the skinning pass's, as a character's are (stream 0 in the arena)
static bool objmv_skinned(const Prog *pr) {
    if (!st.nstream || ss.vb[0] != xm_buf || !(ss.vb_known & 1) || st.stream[0][0] != 12 || st.stream[0][1]) return false;
    if ((st.attrib[0] & 0xFF) != 0x22 || (st.attrib[0] >> 8 & 0x1F) != 0 || (st.attrib[0] >> 13) != 0) return false;
    return (pr->vi->attr_mask & 1) && st.vbuf[0].addr && st.vbuf[0].size;
}
// The plants' motion in this frame: 0 not wanted, 1 into the motion image as it is, 2 for DLSS Frame Generation (fg_plants;
// 0 while the built-in engine stands in for it, as always in handheld mode)
static int objmv_plants(void) {
    extern uint64_t renderer_exec_frame(void);
    static uint64_t at = ~0ull;
    static int on = -1, now;
    if (on < 0) on = ENV("LARECOMP_WINDMV") ? atoi(ENV("LARECOMP_WINDMV")) : 1;
    if (on != 1) return on > 1;
    uint64_t f = renderer_exec_frame();
    if (at == f) return now;  // (the same for all of a frame's draws)
    int n = vk_fg_n();
    at = f;
    return now = n <= 1 ? 0 : !vk_fg_dlss(n) ? 1 : vk_fg_engine_now() != FG_ENGINE_BUILTIN ? 2 : 0;
}
// Its vertex shader bends the mesh in the wind: it reads a texture (the wind's) and the constant buffers 4, 5 and 6, and not
// through an index the variant below couldn't follow
enum { WIND_CBUFS = 7u << 4 };
static bool objmv_sways(const Prog *pr) {
    if (!objmv_plants()) return false;
    const ShaderInfo *vi = pr->vi;
    if (!vi->ntex || (vi->cbuf_mask & WIND_CBUFS) != WIND_CBUFS) return false;
    static struct { const Prog *pr; bool yes; } seen[256];
    uint32_t h = (uint32_t)((uintptr_t)pr >> 6) & 255;
    if (seen[h].pr != pr)
        seen[h].pr = pr, seen[h].yes = !strstr(vi->msl, "cbr(cb4,") && !strstr(vi->msl, "cbr(cb5,") && !strstr(vi->msl, "cbr(cb6,");
    return seen[h].yes;
}

// It is drawn with the camera the motion is made for (mv_note_draw's of this frame): all plants share one copy of their
// constants, so a draw of another view mustn't be the one that sets it
static bool objmv_main_view(void) {
    extern uint64_t vk_frame_counter(void);
    Range c = st.ubuf[0][2];
    return mv_frame[0] == vk_frame_counter() && c.addr && c.size >= sizeof mv_vp[0] && !memcmp((const void *)(uintptr_t)c.addr, mv_vp[0], sizeof mv_vp[0]);
}

// The program that writes and lays out a variant's second vertex set, last frame's: pr itself, as long as its dynamic
// uniform buffers fit twice in the device's limit for a pipeline layout (mark_dynamic: NVIDIA 15, AMD 16). Else a copy
// of it with none in that set: a new set for each such draw instead of one bound again.
static Prog *objmv_prev(Prog *pr) {
    if (pr->mv_prev) return pr->mv_prev;
    uint32_t n = 0, lim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic;
    for (int i = 0; i < pr->nbinds; i++) n += pr->binds[i].set == 0 && pr->binds[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    Prog *q = pr;
    if (n * 2 > lim) {
        if (!(q = malloc(sizeof *q))) return NULL;
        memcpy(q, pr, sizeof *q);
        q->reuse = false, q->scache[0] = q->scache[1] = NULL;
        for (int i = 0; i < q->nbinds; i++)
            if (q->binds[i].set == 0 && q->binds[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) q->binds[i].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        q->set_layout[0] = vk_set_layout(q->binds, q->nbinds, 0, VK_SHADER_STAGE_VERTEX_BIT);
        static int nl;
        if (nl++ < 4) LOG("[objmv] vertex shader %llx: %u dynamic uniform buffers, twice is over the device's %u: none in last frame's set\n",
                          (unsigned long long)pr->hash[0], n, lim);
    }
    return pr->mv_prev = q;
}

static void objmv_capture(Prog *pr, Pipe *pp, uint32_t streams, const VkDescriptorSet sets[2], uint32_t ndyn, const uint32_t *dyn,
                          uint32_t nv_dyn, bool gmem, const PlDrawCall *dc) {
    if (!objmv_on() || gmem || !xm_buf || !fsr2_scene_pass() || raster_discard) return;
    if (!pr->vi || !pr->vi->msl || pp->k.samples != 1) return;
    const bool wind = !objmv_skinned(pr);
    if (wind && (!objmv_sways(pr) || !objmv_main_view())) return;
    Range v0 = st.vbuf[0];
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (mo.frame != f) {
        mv_unpin(), mo.n = 0;  // (last frame's draws, if never drawn again)
        mo.frame = f, mo.seq = submit_seq, mv_lost = false;
        mo.plo = mo.lo, mo.phi = mo.hi;
        mo.lo = ~0ull, mo.hi = 0;
        mo.captured = mo.no_prev = mo.wind = 0;
    }
    if (mv_lost) return;
    uint64_t off = wind ? 0 : ss.vo[0];
    if (!wind && off < mo.lo) mo.lo = off;
    if (!wind && off + v0.size > mo.hi) mo.hi = off + v0.size;
    // this frame's constant buffers kept for the next; last frame's, if this mesh was drawn then
    MvCbuf *e = mo_cbuf(wind ? 1 : v0.addr, f);  // (1: no address, all the plants')
    if (!e) {
        static int nl;
        if (nl++ < 5) LOG("[objmv] frame %llu: no room for another mesh (2048 drawn in the last 2 frames)\n", (unsigned long long)f);
        return;
    }
    // (constant buffer k is the state's slot k - 3, as cbuf_info finds it; 0-2 are the driver's own: not the game's)
    uint32_t mask = pr->vi->cbuf_mask & (wind ? WIND_CBUFS : 0x3FFF8u);
    int cur = (int)(f & 1), prv = !cur;
    static uint64_t wind_at[3];  // (this frame's: a plant drawn with others can't use that copy)
    bool copied = wind && e->frame[cur] == f;
    for (int i = 0; wind && i < 3; i++) {
        if (copied && wind_at[i] != st.ubuf[0][i + 1].addr) return;
        wind_at[i] = st.ubuf[0][i + 1].addr;
    }
    e->frame[cur] = f;
    for (int i = 0; i < 18 && !copied; i++) {
        if (!(mask >> i & 1)) continue;
        Range r = st.ubuf[0][i - 3];
        uint32_t len = r.addr && r.size ? (uint32_t)(r.size < 65536 ? r.size : 65536) : 0;
        if (len > e->cap[cur][i]) {
            uint8_t *nd = realloc(e->data[cur][i], len);
            if (!nd) return;
            e->data[cur][i] = nd, e->cap[cur][i] = len;
        }
        if (len) memcpy(e->data[cur][i], (const void *)(uintptr_t)r.addr, len);
        e->len[cur][i] = len;
    }
    mo.captured++, mo.wind += wind;
    bool have_prev = e->frame[prv] + 1 == f && (wind || (e->size == v0.size && mo.prev_frame + 1 == f && mo.prev_moves == xm_moves));
    e->size = wind ? 0 : v0.size, e->mask = mask;
    if (!have_prev) { mo.no_prev++; return; }
    if (!mv_pin) mv_pin = vk_pending_seq(), mv_pin_frame = f, mo.seq = submit_seq;  // (its copies stay until objmv_replay)
    // the vertex set again around last frame's copies
    Prog *pq = objmv_prev(pr);
    if (!pq) return;
    Range keep[18];
    memcpy(keep, st.ubuf[0], sizeof keep);
    for (int i = 0; i < 18; i++) {
        if (!(mask >> i & 1) || !e->len[prv][i]) continue;
        st.ubuf[0][i - 3].addr = (uint64_t)(uintptr_t)e->data[prv][i], st.ubuf[0][i - 3].size = e->len[prv][i];
    }
    uint32_t pdyn[2 * MAX_BIND], pn = 0;
    VkDescriptorSet pset = stage_set(pq, pq->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, pdyn, &pn);
    memcpy(st.ubuf[0], keep, sizeof keep);
    if (!pset || pn != (pq == pr ? nv_dyn : 0) || nv_dyn + pn > 4 * MAX_BIND) return;
    if (mo.n == mo.cap) {
        int cap = mo.cap ? mo.cap * 2 : 512;
        MvDraw *d = realloc(mo.d, (size_t)cap * sizeof *d);
        if (!d) return;
        mo.d = d, mo.cap = cap;
    }
    MvDraw *d = &mo.d[mo.n++];
    d->pr = pr, d->pp = pp, d->streams = streams, d->s = ss;
    d->sets[0] = sets[0], d->sets[1] = pset;
    d->ndyn = nv_dyn + pn;
    memcpy(d->dyn, dyn, nv_dyn * sizeof *dyn);
    memcpy(d->dyn + nv_dyn, pdyn, pn * sizeof *pdyn);
    d->off = (uint32_t)off;
    d->wind = wind;
    d->dc = *dc;
    (void)ndyn;
}

// ---- the variant vertex shader (from the translator's GLSL)
static bool mo_ident(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
typedef struct { char *s; size_t n, cap; } MoStr;
static void mo_put(MoStr *o, const char *p, size_t n) {
    if (o->n + n + 1 > o->cap) { o->cap = (o->n + n + 1) * 2; o->s = realloc(o->s, o->cap); }
    memcpy(o->s + o->n, p, n);
    o->n += n;
    o->s[o->n] = 0;
}
static void mo_puts(MoStr *o, const char *p) { mo_put(o, p, strlen(p)); }

static char *objmv_glsl(const char *src, uint32_t mask, bool wind) {  // (wind: the mesh itself is last frame's too)
    if (strstr(src, "push_constant") || strstr(src, "location = 30)") || strstr(src, "location = 31)")) return NULL;
    const char *m = strstr(src, "\nvoid main()");
    if (!m) return NULL;
    m++;
    MoStr o = {0};
    mo_put(&o, src, (size_t)(m - src));
    // last frame's constant buffers: the same blocks in set 1
    for (const char *l = src; l < m;) {
        const char *e = strchr(l, '\n');
        if (!e || e > m) e = m;
        int b, n, k;
        if (sscanf(l, "layout(std140, set = 0, binding = %d) uniform CB%d { uvec4 cb%*d[%d]; };", &b, &n, &k) == 3 && b == n &&
            b >= 0 && b < 18 && (mask >> b & 1)) {
            char line[160];
            snprintf(line, sizeof line, "layout(std140, set = 1, binding = %d) uniform PCB%d { uvec4 pcb%d[%d]; };\n", b, b, b, k);
            mo_puts(&o, line);
        }
        l = e + (e < m);
    }
    mo_puts(&o, "layout(std430, set = 2, binding = 0) readonly buffer MvPrevPos { float mvpp_[]; };\n"
                "layout(push_constant) uniform MvPc { uint off; float w, h, eps; } mvpc;\n"
                "layout(location = 30) out vec4 mv_prev_;\n"
                "layout(location = 31) out vec4 mv_cur_;\n"
                "vec4 pa0;\n");
    // this frame's: main as it was
    const char *body = m + strlen("void main()");
    mo_puts(&o, "void mv_cur_main()");
    mo_puts(&o, body);
    mo_puts(&o, "\n");
    // last frame's: a0 and the constant buffers renamed
    mo_puts(&o, "void mv_prev_main()");
    const char *p = body;
    bool first_brace = true;
    while (*p) {
        if (*p == '{' && first_brace) {
            first_brace = false;
            mo_puts(&o, wind ? "{\n  pa0 = a0;\n" : "{\n  uint mvi_ = mvpc.off / 4u + uint(gl_VertexIndex) * 3u;\n"
                        "  pa0 = vec4(mvpp_[mvi_], mvpp_[mvi_ + 1u], mvpp_[mvi_ + 2u], 1.0);\n");
            p++;
            continue;
        }
        if (mo_ident(*p) && (p == body || !mo_ident(p[-1]))) {
            const char *q = p;
            while (mo_ident(*q)) q++;
            size_t n = (size_t)(q - p);
            int idx;
            char tail;
            if (n == 2 && p[0] == 'a' && p[1] == '0') mo_puts(&o, "pa0");
            else if (n >= 3 && n <= 4 && p[0] == 'c' && p[1] == 'b' && sscanf(p + 2, "%d%c", &idx, &tail) == 2 && idx >= 0 && idx < 18 &&
                     (mask >> idx & 1) && *q == '[') {
                mo_puts(&o, "p");
                mo_put(&o, p, n);
            } else mo_put(&o, p, n);
            p = q;
            continue;
        }
        mo_put(&o, p, 1);
        p++;
    }
    mo_puts(&o, "\nvoid main() {\n  mv_prev_main();\n  vec4 p_ = gl_Position;\n  mv_cur_main();\n"
                "  mv_prev_ = p_;\n  mv_cur_ = gl_Position;\n}\n");
    return o.s;
}

static const char *objmv_frag_src =
    "#version 450\n"
    "layout(location = 30) in vec4 mp;\n"
    "layout(location = 31) in vec4 mc;\n"
    "layout(set = 2, binding = 1) uniform sampler2D sdepth;\n"
    "layout(push_constant) uniform MvPc { uint off; float w, h, eps; mat4 to_prev; float own; } mvpc;\n"
    "layout(location = 0) out vec2 mv;\n"
    "void main() {\n"
    "  float z = texelFetch(sdepth, ivec2(gl_FragCoord.xy), 0).r;\n"
    "  if (abs(z - gl_FragCoord.z) > max(1e-7, abs(gl_FragCoord.z) * mvpc.eps)) discard;\n"
    "  if (mp.w <= 0.0 || mc.w <= 0.0) discard;\n"
    "  mv = (mp.xy / mp.w - mc.xy / mc.w) * 0.5 * vec2(mvpc.w, -mvpc.h);\n"  // (y: as the camera pass's, fsr2_mv.frag)
    "  if (mvpc.own > 0.0) {\n"  // (a plant for fg_plants: only what it does besides the camera's motion, and nothing where that is none)
    "    vec4 c = mvpc.to_prev * vec4(mc.xy / mc.w, gl_FragCoord.z, 1.0);\n"
    "    vec2 cam = c.w > 0.0 ? (c.xy / c.w - mc.xy / mc.w) * 0.5 * vec2(mvpc.w, -mvpc.h) : vec2(0.0);\n"
    "    mv -= cam;\n"
    "    float l = length(mv);\n"  // (a tenth of the picture: a blade that was right at the camera, its place then means nothing)
    "    if (!(l > 0.03 + 0.002 * length(cam) && l < 0.1 * mvpc.w)) discard;\n"
    "  }\n"
    "}\n";

typedef struct { uint32_t off; float w, h, eps, to_prev[16], own; } MoPc;
static VkDescriptorSetLayout mo_set_layout;
// The variants are built on threads of their own (a vertex shader's: ~5 ms to translate and compile; a pipeline: 30-45
// ms on an RTX 4060): until a draw's is ready it keeps the camera's motion, as without these. state: 0 building, 1
// ready, 2 failed.
typedef struct { Prog *pr; bool wind; VkShaderModule vs; VkPipelineLayout layout; _Atomic int state; } MoProg;
static MoProg mo_progs[256];
typedef struct { Pipe *pp; MoProg *mp; VkPipeline pipe; _Atomic int state; } MoPipe;
static MoPipe mo_pipes[1024];
static int mo_nprogs, mo_npipes;
static VkShaderModule mo_fs;
static pthread_once_t mo_fs_once = PTHREAD_ONCE_INIT;

static void mo_layout_init(void) {
    if (mo_set_layout) return;
    VkDescriptorSetLayoutBinding bd[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
                                          {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bd};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &mo_set_layout));
}

static void *mo_build_prog(void *arg) {
    MoProg *mp = arg;
    Prog *pr = mp->pr;
    char *src = objmv_glsl(pr->vi->msl, pr->vi->cbuf_mask & (mp->wind ? WIND_CBUFS : 0x3FFF8u), mp->wind);
    if (!src) {
        LOG("[objmv] vertex shader %llx: not one the variant can be made of\n", (unsigned long long)pr->code[0]);
        atomic_store(&mp->state, 2);
        return NULL;
    }
    size_t nw = 0;
    uint32_t *spv = vk_glsl_to_spirv(src, STAGE_VERTEX, "objmv vs", &nw);
    if (ENV("LARECOMP_OBJMV_DUMP")) {
        mkdir("build/glsl", 0755);
        char path[96];
        snprintf(path, sizeof path, "build/glsl/objmv_%llx.vert", (unsigned long long)(uintptr_t)mp);
        FILE *fo = fopen(path, "w");
        if (fo) { fputs(src, fo); fclose(fo); }
    }
    free(src);
    if (!spv) {
        LOG("[objmv] vertex shader %llx: the variant didn't compile\n", (unsigned long long)pr->code[0]);
        atomic_store(&mp->state, 2);
        return NULL;
    }
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = spv};
    VkResult r = vkCreateShaderModule(g_vk.dev, &mi, NULL, &mp->vs);
    free(spv);
    VkDescriptorSetLayout sl[3] = {pr->set_layout[0], ((Prog *)pr->mv_prev)->set_layout[0], mo_set_layout};  // (set by the capture)
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(MoPc)};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 3, .pSetLayouts = sl,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
    if (r != VK_SUCCESS || vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &mp->layout) != VK_SUCCESS) {
        LOG("[objmv] vertex shader %llx: no module or pipeline layout for the variant\n", (unsigned long long)pr->code[0]);
        atomic_store(&mp->state, 2);
        return NULL;
    }
    mo.built++;
    atomic_store(&mp->state, 1);
    return NULL;
}

static void mo_fs_init(void) {
    size_t nw = 0;
    uint32_t *spv = vk_glsl_to_spirv(objmv_frag_src, STAGE_FRAGMENT, "objmv fs", &nw);
    if (!spv) return;
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = spv};
    if (vkCreateShaderModule(g_vk.dev, &mi, NULL, &mo_fs) != VK_SUCCESS) mo_fs = VK_NULL_HANDLE;
    free(spv);
}

static void *mo_build_pipe(void *arg) {
    MoPipe *e = arg;
    pthread_once(&mo_fs_once, mo_fs_init);
    PipeCI c;
    pipe_ci_fill(&c, &e->pp->k);
    if (!mo_fs || c.nstages != 2) { atomic_store(&e->state, 2); return NULL; }
    c.stages[0].module = e->mp->vs, c.stages[0].pName = "main", c.stages[0].pSpecializationInfo = NULL;
    c.stages[1].module = mo_fs, c.stages[1].pName = "main", c.stages[1].pSpecializationInfo = NULL;
    static const VkFormat rg = VK_FORMAT_R16G16_SFLOAT;
    c.ri.colorAttachmentCount = 1, c.ri.pColorAttachmentFormats = &rg;
    c.ri.depthAttachmentFormat = VK_FORMAT_UNDEFINED, c.ri.stencilAttachmentFormat = VK_FORMAT_UNDEFINED;
    c.cba[0] = (VkPipelineColorBlendAttachmentState){.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT};
    c.cb.attachmentCount = 1;
    c.ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT, c.ms.alphaToCoverageEnable = VK_FALSE;
    c.pi.layout = e->mp->layout;
    uint64_t t0 = SDL_GetTicksNS();
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &c.pi, NULL, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    static _Atomic int nlog;
    if (atomic_fetch_add(&nlog, 1) < 12)
        LOG("[objmv] pipeline %s in %.1f ms (in the background)\n", pipe ? "built" : "FAILED", (SDL_GetTicksNS() - t0) / 1e6);
    e->pipe = pipe;
    atomic_store(&e->state, pipe ? 1 : 2);
    return NULL;
}

static void mo_spawn(void *(*fn)(void *), void *arg) {
    pthread_t th;
    if (!pthread_create(&th, NULL, fn, arg)) pthread_detach(th);
    else fn(arg);
}

static MoProg *objmv_prog(Prog *pr, bool wind) {
    for (int i = 0; i < mo_nprogs; i++) if (mo_progs[i].pr == pr && mo_progs[i].wind == wind) return &mo_progs[i];
    if (mo_nprogs == 256) return NULL;
    mo_layout_init();
    MoProg *mp = &mo_progs[mo_nprogs++];
    mp->pr = pr, mp->wind = wind, mp->vs = VK_NULL_HANDLE, mp->layout = VK_NULL_HANDLE;
    atomic_store(&mp->state, 0);
    mo_spawn(mo_build_prog, mp);
    return mp;
}

// VK_NULL_HANDLE until it is built (it is asked for then)
static VkPipeline objmv_pipe(MoProg *mp, Pipe *pp) {
    if (atomic_load(&mp->state) != 1) return VK_NULL_HANDLE;
    for (int i = 0; i < mo_npipes; i++)
        if (mo_pipes[i].pp == pp && mo_pipes[i].mp == mp) return atomic_load(&mo_pipes[i].state) == 1 ? mo_pipes[i].pipe : VK_NULL_HANDLE;
    if (mo_npipes == 1024) return VK_NULL_HANDLE;
    MoPipe *e = &mo_pipes[mo_npipes++];
    e->pp = pp, e->mp = mp, e->pipe = VK_NULL_HANDLE;
    atomic_store(&e->state, 0);
    mo_spawn(mo_build_pipe, e);
    return VK_NULL_HANDLE;
}

// After the camera's motion pass (fsr2_copy, outside any pass): the kept draws into mvb (this frame's motion, render
// size w x h) where the scene depth (zv) shows them; then this frame's arena range copied for the next frame. With own, the
// plants go there instead, without the camera's motion (to_prev: fsr2_copy's); true: there are some
static bool objmv_replay(TexBackend *mvb, VkImageView zv, uint32_t w, uint32_t h, TexBackend *own, const float *to_prev) {
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (!objmv_on() || !xm_buf) return false;
    bool plants = false;
    VkCommandBuffer cb = vk_cmd();
    int n = mo.frame == f ? mo.n : 0;
    mo.n = 0;
    mo.replayed = mo.failed = 0;
    if (n && submit_seq - mo.seq < SUBS - 4 && mo.prev) {
        static float eps = -1;
        if (eps < 0) eps = ENV("LARECOMP_OBJMV_EPS") ? (float)atof(ENV("LARECOMP_OBJMV_EPS")) : 1e-4f;
        mo_layout_init();
        VkDescriptorSet set2 = vk_alloc_set(mo_set_layout);
        if (set2) {
            VkDescriptorBufferInfo bi = {mo.prev, 0, XM_SIZE};
            VkDescriptorImageInfo ii = {vk_default_sampler(false), zv, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wr[2] = {
                {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set2, .dstBinding = 0, .descriptorCount = 1,
                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi},
                {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set2, .dstBinding = 1, .descriptorCount = 1,
                 .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii}};
            rec_UpdateDescriptorSets(2, wr);
            vk_full_barrier(cb);
            const bool calm = own || objmv_plants() == 2;  // (at a cut without own: they keep the camera's motion, like the rest)
            if (g_gpuprof_frame) gp_mark(cb, "motion of characters%s: %d draws", own ? " and plants" : "", n);
            for (int pass = 0; pass < (own ? 2 : 1); pass++) {
                VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(pass ? own : mvb),
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = pass ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                                .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
                VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                                      .colorAttachmentCount = 1, .pColorAttachments = &ca};
                rec_CmdBeginRendering(cb, &ri);
                for (int k = 0; k < n; k++) {
                    MvDraw *d = &mo.d[k];
                    if (d->wind ? calm && !pass : pass) continue;
                    MoProg *mp = objmv_prog(d->pr, d->wind);
                    VkPipeline pipe = mp && mp->state == 1 ? objmv_pipe(mp, d->pp) : VK_NULL_HANDLE;
                    if (!pipe) { mo.failed++; continue; }
                    const __typeof__(ss) *q = &d->s;
                    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
                    if (g_vk.vids) set_vertex_input(cb, &q->vi);
                    rec_CmdSetDepthTestEnable(cb, VK_FALSE);
                    rec_CmdSetDepthWriteEnable(cb, VK_FALSE);
                    rec_CmdSetDepthCompareOp(cb, q->dop);
                    rec_CmdSetStencilTestEnable(cb, VK_FALSE);
                    for (int fc = 0; fc < 2; fc++) {
                        VkStencilFaceFlags face = fc ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
                        const uint32_t *v = q->sface[fc];
                        rec_CmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
                        rec_CmdSetStencilCompareMask(cb, face, v[4]);
                        rec_CmdSetStencilWriteMask(cb, face, v[5]);
                        rec_CmdSetStencilReference(cb, face, v[6]);
                    }
                    rec_CmdSetBlendConstants(cb, q->bc);
                    rec_CmdSetCullMode(cb, q->cull);
                    rec_CmdSetFrontFace(cb, q->ff);
                    rec_CmdSetPrimitiveTopology(cb, q->topo);
                    rec_CmdSetPrimitiveRestartEnable(cb, q->pre);
                    rec_CmdSetDepthBiasEnable(cb, q->dbe);
                    rec_CmdSetDepthBias(cb, q->db[1], q->db[2], q->db[0]);
                    rec_CmdSetViewport(cb, 0, 1, &q->vp);
                    rec_CmdSetScissor(cb, 0, 1, &q->sc);
                    VkDescriptorSet sets[3] = {d->sets[0], d->sets[1], set2};
                    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mp->layout, 0, 3, sets, d->ndyn, d->ndyn ? d->dyn : NULL);
                    MoPc pc = {.off = d->off, .w = (float)w, .h = (float)h, .eps = eps, .own = pass ? 1.0f : 0.0f};
                    if (pass) memcpy(pc.to_prev, to_prev, sizeof pc.to_prev), plants = true;
                    rec_CmdPushConstants(cb, mp->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
                    if (d->dc.kind == 1 || (d->dc.kind == 2 && d->dc.indexed)) rec_CmdBindIndexBuffer(cb, q->ib, q->io, q->it);
                    for (int i = 0; i < 17; i++)
                        if (d->streams & (1u << i)) rec_CmdBindVertexBuffers(cb, (uint32_t)i, 1, &q->vb[i], &q->vo[i]);
                    if (d->dc.kind == 2) rec_CmdDrawIndirect(cb, d->dc.buf, d->dc.off, 1, d->dc.a, d->dc.indexed);
                    else if (d->dc.kind == 1) rec_CmdDrawIndexed(cb, d->dc.a, d->dc.b, 0, d->dc.d, d->dc.e);
                    else rec_CmdDraw(cb, d->dc.a, d->dc.b, d->dc.c, d->dc.e);
                    mo.replayed++;
                }
                rec_CmdEndRendering(cb);
            }
            vk_full_barrier(cb);
            ss_forget();
        }
    }
    // this frame's arena, for the next frame's motion (after the draws above read last frame's)
    if (!mo.prev) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = XM_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &mo.prev, &mo.prev_mem, NULL) != VK_SUCCESS) mo.prev = VK_NULL_HANDLE;
    }
    if (mo.prev && mo.frame == f && mo.hi > mo.lo && mo.hi <= XM_SIZE) {
        vk_full_barrier(cb);
        VkBufferCopy c = {mo.lo, mo.lo, mo.hi - mo.lo};
        rec_CmdCopyBuffer(cb, xm_buf, mo.prev, 1, &c);
        vk_full_barrier(cb);
        mo.prev_frame = f, mo.prev_moves = xm_moves;
    }
    mv_unpin();  // (the copies kept for the draws: until this submission is done)
    static int nlog;
    static uint64_t last_log;
    uint64_t now = SDL_GetTicksNS();
    if (nlog < 2 || now - last_log > 60000000000ull) {
        nlog++, last_log = now;
        LOG("[objmv] frame %llu: %d draws kept (%d of them plants in the wind; %d without last frame's), %d drawn again, %d without a variant; "
            "arena %llx-%llx copied; %d variants built\n", (unsigned long long)f, mo.captured, mo.wind, mo.no_prev, mo.replayed, mo.failed,
            (unsigned long long)mo.lo, (unsigned long long)mo.hi, mo.built);
    }
    return plants;
}

// ---- the plants' motion for DLSS Frame Generation
// DLSS takes a pixel's vector for the few pixels around it too. With the camera's motion alone it draws a swaying blade twice;
// with the plants' as it is it draws most of them once, but tears some that were whole. So what a plant does of its own (own,
// from objmv_replay) goes over the camera's motion only
// - from 4 % (none of it) to 8 % (all) of the camera's motion there: in a fast turn it did nothing but harm;
// - with the camera at rest, from 0.5 to 1.5 pixels: less than that only cost sharpness;
// - averaged over the plants around it at its distance, where one within 4 pixels moves otherwise by 2 (none) to 6 pixels
//   (all of the average): blades that cross pull at the same pixels. (These and the 16 below: in a picture of 2160 lines);
// - further than 16 pixels from a character (stencil 0x30-0x3F).
// Against the real frame in between (every second frame made, 4K, DLSS at 50 %, three places, 100 frames), grass off by over
// 60 of 255: 0.111 -> 0.068, 0.267 -> 0.249 and 0.314 -> 0.241 % of its pixels; everything else as before.
static VkPipeline fg_plants_pipe(VkDescriptorSetLayout *dsl, VkPipelineLayout *layout) {
    static VkPipeline pipe;
    static VkPipelineLayout l;
    static VkDescriptorSetLayout d;
    if (!pipe) pipe = pv_pipeline("fg_plants.frag", 3, true, &(VkFormat){VK_FORMAT_R16G16_SFLOAT}, 1, &d, &l);
    if (dsl) *dsl = d, *layout = l;
    return pipe;
}
static void fg_plants(TexBackend *mvb, TexBackend *own, VkImageView zv, VkImageView sv, const float *u, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) {
    VkPipelineLayout layout;
    VkDescriptorSetLayout dsl;
    VkPipeline pipe = fg_plants_pipe(&dsl, &layout);
    struct { float to_prev[16], jit[4], px[4]; int32_t step[4]; } k = {0};
    memcpy(k.to_prev, u, sizeof k.to_prev), memcpy(k.jit, u + 16, sizeof k.jit);
    const float shown = (float)ow / (float)w, size = (float)oh / 2160.0f, step = size / shown;  // (shown: pixels of the shown picture to one here)
    k.px[0] = shown, k.px[1] = 2 * size, k.px[2] = 6 * size;
    for (int i = 0; i < 3; i++) { int n = (int)((float)(2 << i) * step + 0.5f); k.step[i] = n > 1 ? n : 1; }  // (5 x 5 reads each: 4, 8 and 16 pixels)
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    if (g_gpuprof_frame) gp_mark(cb, "plants' motion for DLSS %ux%u", w, h);
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkDescriptorBufferInfo bi = ubo_span(vk_transient_copy(&k, sizeof k, 256), sizeof k);
    VkImageView in[3] = {post_view(own), zv, sv}, out = post_view(mvb);
    pv_set_images(set, in, 3, &bi);
    pv_draw(cb, pipe, layout, set, &out, 1, w, h, true);
    vk_full_barrier(cb);
    ss_forget();
}


// (check) LARECOMP_OBJMV_CHECK=<frame>: that frame's and the next one's picture (the scene drawn, before the temporal
// anti-aliasing) and motion image, raw, to build/objmv_chk<0|1>_{color,mv}.bin (tools: warp the first by the second's
// motion and compare with the second)
static void objmv_check(TexBackend *sb, TexBackend *mvb, uint32_t w, uint32_t h, bool cam) {
    static long at = -2;
    if (at == -2) at = ENV("LARECOMP_OBJMV_CHECK") ? atol(ENV("LARECOMP_OBJMV_CHECK")) : -1;
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (at < 0 || (f != (uint64_t)at && f != (uint64_t)at + 1)) return;
    int k = (int)(f - (uint64_t)at);
    TexBackend *img[2] = {sb, mvb};
    const char *nm[2] = {"color", cam ? "mvcam" : "mv"};  // (cam: the camera's motion alone, before objmv_replay)
    for (int i = cam ? 1 : 0; i < 2; i++) {
        uint32_t bpp = i ? 4 : (img[i]->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4);
        VkSpan rb = vk_readback((uint64_t)w * h * bpp);
        VkBufferImageCopy c = {.bufferOffset = rb.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        rec_CmdCopyImageToBuffer(cb, img[i]->image, VK_IMAGE_LAYOUT_GENERAL, rb.buf, 1, &c);
        renderer_flush();
        char path[96];
        snprintf(path, sizeof path, "build/objmv_chk%d_%s.bin", k, nm[i]);
        FILE *fo = fopen(path, "wb");
        if (fo) { fwrite(rb.ptr, 1, (size_t)w * h * bpp, fo); fclose(fo); }
    }
    LOG("[objmv] check frame %llu (%d): %ux%u, picture format %d, jitter %.4f %.4f\n", (unsigned long long)f, k, w, h,
        (int)sb->format, fsr2_jx, fsr2_jy);
}

static void planar_replay_pending(void) {
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (ring_pin && pl.frame != f) ring_unpin(), pl.n = 0;  // (a frame's draws that never got drawn again)
    if (!pl.n || pl.done == pl.frame || pl.frame != f) return;
    if (planar_gbuf_target() == pl.rt0) return;  // (a new pass on the same targets: still the G-buffer)
    int n = pl.n;
    pl.n = 0;
    if (ring_lost) return;
    // (the G-buffer pass spans submissions: its copies are pinned in the ring - ring_pin -, and its descriptor sets
    // live as long as their submission's pool, until SUBS submissions later)
    if (submit_seq - pl.seq >= SUBS - 4) {
        if (pl.dropped++ < 10) LOG("[planar] frame %llu: %llu submissions during the G-buffer pass, no reflection\n",
                                   (unsigned long long)pl.frame, (unsigned long long)(submit_seq - pl.seq));
        ring_unpin();
        return;
    }
    float s = pl.scale > 0.05f && pl.scale <= 1 ? pl.scale : 0.5f;
    uint32_t w = (uint32_t)(pl.w * s), h = (uint32_t)(pl.h * s);
    if (w < 8 || h < 8 || pl.depth == VK_FORMAT_UNDEFINED) { ring_unpin(); return; }
    VkRenderingAttachmentInfo ca[8] = {0}, da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    for (uint32_t i = 0; i < pl.ncolor; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        if (pl.color[i] == VK_FORMAT_UNDEFINED) continue;
        TexBackend *b = planar_image((int)i, pl.color[i], w, h);
        if (!b) { ring_unpin(); return; }
        ca[i].imageView = post_view(b), ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    TexBackend *db = planar_image(8, pl.depth, w, h);
    TexBackend *zd = planar_image(12, VK_FORMAT_R32_SFLOAT, w, h);  // (planar_light_pending; made here, outside any pass)
    if (!db || !zd) { ring_unpin(); return; }
    static const VkComponentMapping id = {0};
    da.imageView = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, db->aspect);
    da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // (cleared to 0: reversed, far)
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = pl.ncolor, .pColorAttachments = ca, .pDepthAttachment = &da,
                          .pStencilAttachment = pl.stencil != VK_FORMAT_UNDEFINED ? &da : NULL};
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    rec_CmdBeginRendering(cb, &ri);
    PlEmit em = {0};
    for (int k = 0; k < n; k++) planar_emit(cb, &pl.d[k], s, w, h, true, &em);
    rec_CmdEndRendering(cb);
    ss_forget();
    vk_full_barrier(cb);
    ring_unpin();  // (its copies: until this submission is done)
    pl.done = pl.frame;  // (only now: planar_light lights what this drew, not a dropped frame's old images)
    static int nlog;
    if (nlog++ < 3) LOG("[planar] frame %llu: %d draws mirrored in y = %.3f into %ux%u (%u targets, %llu submissions since the first)\n",
                        (unsigned long long)pl.frame, n, pl.y, w, h, pl.ncolor, (unsigned long long)(submit_seq - pl.seq));
    static long dump = -2;
    if (dump == -2) dump = getenv("LARECOMP_PLANAR_DUMP") ? atol(getenv("LARECOMP_PLANAR_DUMP")) : -1;
    if (dump >= 0 && pl.frame == (uint64_t)dump)
        for (uint32_t i = 0; i < pl.ncolor; i++) {
            if (!pl.img[i].image) continue;
            char path[64];
            snprintf(path, sizeof path, "build/planar_%u.png", i);
            renderer_save_texture_tex(&pl.img[i], path);
        }
}

// The deferred lighting draw again (draw_, right after the game's, with what it bound), onto the mirrored G-buffer:
// its textures that are the G-buffer's targets swapped for planar_replay_pending's images, its camera (fragment
// constant buffer 2: rows 12-15 the depth -> world matrix, row 19 the eye - gtao_before_lighting) for the mirrored
// one's - the depth was drawn with pl.vpm, so its inverse gives back the real point; the eye is under the water, where
// the light the mirror shows leaves from. Into images like the lighting pass's targets (9-11), the mirrored depth
// attached when the pass has the scene's. Its light volumes and later passes aren't drawn again.
static void mul4(const float *a, const float *b, float *out) {  // (by columns: out = a x b)
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++)
            out[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
}

// (planar_light) fragment slot i reads this image now, not the one texture_info found: rscale_limits needs its size
static void slot_image(int i, const TexBackend *b) { tex_im[i][0] = b->width, tex_im[i][1] = b->height; }

// (kept by planar_light until its pass ends: ended right after the draw, the next draw's begin_pass would apply the
// AO and SSGI in the middle of the lighting pass)
static struct { bool pending; PlDraw d; uint32_t ncolor; VkFormat color[3], depth, stencil; uint64_t seq; } pl_l;

static void planar_light(Prog *pr, Pipe *pp, const VkDescriptorImageInfo *fii, VkDescriptorSet vset, const uint32_t *dyn,
                         uint32_t nv_dyn, const float rs0[4], const float *tint, uint32_t streams, const PlDrawCall *dc) {
    extern uint64_t renderer_exec_frame(void);
    if (pl.done != pl.frame || pl.frame != renderer_exec_frame() || pl.lit_done == pl.frame || pl_l.pending || !pl.img[8].image ||
        !pl.img[12].image) return;
    Range c2 = st.ubuf[1][2];
    if (!c2.addr || c2.size < 22 * 16 || pass_ncolor > 3) return;
    int nt = pr->fi->ntex < 64 ? pr->fi->ntex : 64, nrep = 0;
    VkDescriptorImageInfo alt[64];
    memcpy(alt, fii, (size_t)nt * sizeof alt[0]);
    static const VkComponentMapping id = {0};
    // the lighting turns its depth into distances with the game's projection (fog, the shadows' cascades): not the
    // clipping depth the mirror was drawn with: image 12 instead (planar_light_pending)
    for (int i = 0; i < nt; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t) continue;
        if (t == pl.gdepth) {
            // (the lighting reads this one twice, as depth and as stencil - its material bits: the stencil read through
            // the depth image gave a dotted picture)
            NvnTexEntry *e = gtao_tex_entry(pr->fi, i);
            bool sten = e && (e->has_view && (e->view.setmask & 16) ? e->view.ds_mode : e->tex->ds_mode) == 1;
            alt[i].imageView = sten ? vk_image_view(&pl.img[8], VK_IMAGE_VIEW_TYPE_2D, pl.img[8].format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_STENCIL_BIT)
                                    : post_view(&pl.img[12]);
            slot_image(i, &pl.img[sten ? 8 : 12]);
            nrep++;
            continue;
        }
        for (int k = 0; k < 8; k++)
            if (pl.gtex[k] && t == pl.gtex[k] && pl.img[k].image) { alt[i].imageView = post_view(&pl.img[k]); slot_image(i, &pl.img[k]); nrep++; break; }
    }
    if (nrep < 3) {
        static int nlog;
        if (nlog++ < 3) LOG("[planar] a lighting draw reading %d of the G-buffer's images: not drawn again\n", nrep);
        return;
    }
    uint64_t size = c2.size > sizeof pl.lcb ? sizeof pl.lcb : c2.size;
    memcpy(pl.lcb, (const void *)(uintptr_t)c2.addr, size);
    // (rows 12-15, G: the game's own (ndc, depth) -> world, in its conventions - its y sign... VP x G is that convention
    // alone, so inverse(mirrored VP) x VP x G is the same reconstruction for the mirrored depth)
    if (mv_frame[0] == pl.frame) {
        float inv[16], t[16], g[16];
        memcpy(g, pl.lcb + 12 * 4, sizeof g);
        inv4(pl.vpm_std, inv);
        mul4(mv_vp[0], g, t);
        mul4(inv, t, pl.lcb + 12 * 4);
    } else inv4(pl.vpm_std, pl.lcb + 12 * 4);
    pl.lcb[19 * 4 + 1] = 2 * pl.y - pl.lcb[19 * 4 + 1];
    st.ubuf[1][2].addr = (uint64_t)(uintptr_t)pl.lcb, st.ubuf[1][2].size = size;
    uint32_t fdyn[2 * MAX_BIND], nf = 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, alt, fdyn, &nf);
    st.ubuf[1][2] = c2;
    if (nv_dyn + nf > 2 * MAX_BIND) return;
    PlDraw *d = &pl_l.d;
    memset(d, 0, sizeof *d);
    d->pp = pp, d->layout = pr->layout, d->streams = streams, d->s = ss, d->dc = *dc;
    d->sets[0] = vset, d->sets[1] = fset;
    d->ndyn = nv_dyn + nf;
    memcpy(d->dyn, dyn, nv_dyn * sizeof dyn[0]);
    memcpy(d->dyn + nv_dyn, fdyn, nf * sizeof fdyn[0]);
    if (gc_shift && (pr->vi->uses_gmem || pr->fi->uses_gmem))
        d->gmem = true, d->gset = gm_last.set, d->gindex = gm_last.index, d->gdirect = gm_last.direct, memcpy(d->gd, gm_last.gd, sizeof d->gd);
    pl_l.ncolor = pass_ncolor, pl_l.depth = pass_depth, pl_l.stencil = pass_stencil, pl_l.seq = submit_seq;
    memcpy(pl_l.color, pass_color, pass_ncolor * sizeof pass_color[0]);
    pl_l.pending = true;
}

static void planar_light_pending(void) {
    extern uint64_t renderer_exec_frame(void);
    if (!pl_l.pending) return;
    pl_l.pending = false;
    // (a submission since its draw: the ring may have taken back what its sets point at. That frame has no reflection)
    if (pl.frame != renderer_exec_frame() || pl_l.seq != submit_seq) return;
    PlDraw *d = &pl_l.d;
    TexBackend *zd = &pl.img[12];
    uint32_t w = pl.img[8].width, h = pl.img[8].height;
    float s = (float)w / (float)pl.w;
    static const VkComponentMapping id = {0};
    VkRenderingAttachmentInfo ca[3] = {0}, da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    for (uint32_t i = 0; i < pl_l.ncolor; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        if (pl_l.color[i] == VK_FORMAT_UNDEFINED) continue;
        TexBackend *b = planar_image(9 + (int)i, pl_l.color[i], w, h);
        if (!b) return;
        ca[i].imageView = post_view(b), ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    bool with_depth = pl_l.depth != VK_FORMAT_UNDEFINED && pl_l.depth == pl.img[8].format;
    if (!with_depth && (pl_l.depth != VK_FORMAT_UNDEFINED || pl_l.stencil != VK_FORMAT_UNDEFINED)) return;  // (another depth: no image like it)
    if (with_depth) {
        da.imageView = vk_image_view(&pl.img[8], VK_IMAGE_VIEW_TYPE_2D, pl.img[8].format, 0, 1, 0, 1, id, pl.img[8].aspect);
        da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    {   // (planar_depth.frag: back to the world with the clipping camera's inverse, forward with the unclipped one)
        float m[32];
        inv4(pl.vpm, m);
        // (the scene drawn in the top-left part of its images, with a jitter: a pixel's place in the whole image -> in
        // that part, without it)
        const VkViewport *v = &d->s.vp;
        float fx = fminf(1, v->width / (float)pl.w), fy = fminf(1, fabsf(v->height) / (float)pl.h), ju = 0, jv = 0;
        scene_jitter(&ju, &jv);
        if (fx > 0 && fy > 0)
            for (int r = 0; r < 4; r++) {
                float a = m[r], b = m[4 + r];
                m[r] = a / fx, m[4 + r] = b / fy, m[12 + r] += a * (1 / fx - 1 - 2 * ju) + b * (1 - 1 / fy + 2 * jv);
            }
        memcpy(m + 16, pl.vpm_std, sizeof pl.vpm_std);
        post_pc_big = m;
        VkImageView in[1] = {vk_image_view(&pl.img[8], VK_IMAGE_VIEW_TYPE_2D, pl.img[8].format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT)};
        post_pass_ex(vk_cmd(), "planar_depth.frag", in, 1, zd, NULL, false, NULL, 0);
        post_pc_big = NULL;
    }
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = pl_l.ncolor, .pColorAttachments = ca, .pDepthAttachment = with_depth ? &da : NULL,
                          .pStencilAttachment = with_depth && pl_l.stencil != VK_FORMAT_UNDEFINED ? &da : NULL};
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    rec_CmdBeginRendering(cb, &ri);
    PlEmit em = {0};
    planar_emit(cb, d, s, w, h, false, &em);
    rec_CmdEndRendering(cb);
    ss_forget();
    vk_full_barrier(cb);
    pl.lit_done = pl.frame;
    static long dump = -2;
    if (dump == -2) dump = getenv("LARECOMP_PLANAR_DUMP") ? atol(getenv("LARECOMP_PLANAR_DUMP")) : -1;
    if (dump >= 0 && pl.frame == (uint64_t)dump && pl.img[9].image) renderer_save_texture_tex(&pl.img[9], "build/planar_lit.png");
}

// ================================================================== screen-space planar reflections
// The planar reflection's picture without drawing anything again (Remi Genin, "Screen Space Planar Reflections in Ghost
// Recon Wildlands", 2017): every pixel of the scene above the water's plane, its depth and lit colour from before the
// water, is mirrored in the plane and projected; sspr_project.comp writes where it came from at the half-size pixel it
// lands on (imageAtomicMax on row << 16 | column, so of the pixels that land together the one lowest on the screen wins:
// nearest the water, and the same one each frame). sspr_resolve.frag then fetches those colours, single-pixel cracks
// filled from a neighbour; its alpha is the distance from the camera for the ripples. No temporal fill or stretch at the
// picture's edges as in the article: what's left empty goes to the water shader's screen search, then the cube.
// Sees only what the picture shows, like that search, but exactly and at one cost. One plane: the commonest level
// (planar_level_probe); other water keeps the search. F1 > Reflection method: Mirrored picture (LARECOMP_WATER_MODE=1).
// tb: the lit image; wpc: the water pass's constants, whose [24], [25] become the part of the image *out it fills, [31] the plane
static bool sspr_run(VkImageView dpre, VkImageView cpre, const TexBackend *tb, float *wpc, VkImageView *out) {
    if (water_mode() != 1 || !pl_lv.have) return false;
    static VkPipeline pipe;
    static VkPipelineLayout layout;
    static VkDescriptorSetLayout dsl;
    if (!pipe) {
        VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                             {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &dsl));
        VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 128};
        VkPipelineLayoutCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
                                         .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &pi, NULL, &layout));
        VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                    .module = vk_builtin_shader("sspr_project.comp"), .pName = "main"}};
        VK_CHECK(vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipe));
    }
    uint32_t sw = (uint32_t)wpc[26], sh = (uint32_t)wpc[27], w = sw / 2, h = sh / 2;
    // (the picture alone; where its size follows the load, images for the largest one: made again at each step they would stall)
    const bool moves = vk_taa_dynamic() || (!vk_taa_upscaling() && g_settings.up_dynamic);
    const uint32_t iw = moves ? tb->width / 2 : w, ih = moves ? tb->height / 2 : h;
    TexBackend *hb = planar_image(13, VK_FORMAT_R32_UINT, iw, ih), *cb2 = planar_image(14, VK_FORMAT_R16G16B16A16_SFLOAT, iw, ih);
    if (!hb || !cb2) return false;
    // the projection's constants: the mirror as one matrix from the picture's (ndc, depth) to its own clip space
    // (VP x mirror x VP^-1), and the two rows of VP^-1 that give the world height
    float vp[16], t[16], u[32];
    const float mirror[16] = {1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 2 * pl.y, 0, 1};
    inv4(wpc, vp);
    mul4(mirror, wpc, t);
    mul4(vp, t, u);
    for (int c = 0; c < 4; c++) u[16 + c] = wpc[c * 4 + 1], u[20 + c] = wpc[c * 4 + 3];
    // (a point a metre higher: further down the image's rows or up? - the image can be upside down: the hash's order
    // follows)
    float cen[4], up[4];
    for (int r = 0; r < 4; r++) cen[r] = wpc[8 + r] * 0.5f + wpc[12 + r];
    for (int r = 0; r < 4; r++) up[r] = vp[r] * cen[0] / cen[3] + vp[4 + r] * (cen[1] / cen[3] + 1) + vp[8 + r] * cen[2] / cen[3] + vp[12 + r];
    bool flip = up[1] / up[3] * wpc[22] > 0;
    u[24] = wpc[22], u[25] = pl.y, u[26] = flip ? (float)(sh - 1) : -1, u[27] = 0;
    u[28] = (float)sw, u[29] = (float)sh, u[30] = u[31] = 0;  // (the picture's part of the depth)
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    static const VkClearColorValue zero = {0};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    rec_CmdClearColorImage(cb, hb->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    vk_full_barrier(cb);
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkDescriptorImageInfo ii[2] = {{vk_default_sampler(false), dpre, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, post_view(hb), VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[2];
    for (uint32_t k = 0; k < 2; k++)
        wr[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = k, .descriptorCount = 1,
                                       .descriptorType = k ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .pImageInfo = &ii[k]};
    rec_UpdateDescriptorSets(2, wr);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    rec_CmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof u, u);
    rec_CmdDispatch(cb, (sw + 7) / 8, (sh + 7) / 8, 1);
    float pc[32];
    memcpy(pc, wpc, sizeof pc);
    pc[28] = u[26], pc[31] = pl.y;
    const float *water_pc = post_pc_big;  // (the water pass's, in the middle of setting up)
    post_pc_big = pc, post_nearest_first = true;
    VkImageView in[3] = {post_view(hb), cpre, dpre};
    post_area_w = w, post_area_h = h;
    post_pass_ex(cb, "sspr_resolve.frag", in, 3, cb2, NULL, true, NULL, 0);
    post_area_w = post_area_h = 0;
    post_pc_big = water_pc, post_nearest_first = false;
    *out = post_view(cb2), wpc[24] = (float)w / (float)iw, wpc[25] = (float)h / (float)ih, wpc[31] = pl.y;
    return true;
}

static void gtao_forget(NvnTexture *t) {
    if (gtao.target == t) gtao.target = NULL;
    if (soft.mask == t || soft.of == t) soft.mask = soft.of = NULL, soft.depth = VK_NULL_HANDLE;  // (between its draw and the pass' end)
    if (water.target == t || water.depth == t) water.pending = false, water.target = water.depth = NULL;
}

// (vk_present_draw: how far right / down the window's crop of the image reaches, as fractions - Z-A's handheld frame
// is the top-left 1280x720 of 1920x1080 targets, 2/3. SMAA's passes stop there, LARECOMP_POST_CROP_AREA=0: the whole)
static float post_crop_w = 1, post_crop_h = 1;

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, float fx, float fy, double ow_d, double oh_d, bool *upscaled) {
    VkImageView v = raw_view(b);
    bool smaa = g_settings.antialias == AA_SMAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    uint32_t cw = (uint32_t)lroundf(b->width * fx), ch = (uint32_t)lroundf(b->height * fy);  // (the contents' size)
    bool fsr = g_settings.upscaler == UPSCALE_FSR1 && (ow > cw + 1 || oh > ch + 1);  // (an upscale only)
    *upscaled = fsr;
    // Internal resolution above the window's: the present's one bilinear tap reads at most 2 x 2 source texels per
    // window pixel - all of them at 2x, 1 in 9 at 3x (its centre: no anti-aliasing at all), 4 in 16 at 4x - so the
    // higher resolutions looked worse than 2x. A box filter over each window pixel's whole footprint instead.
    bool down = !fsr && ow && oh && (ow + 1 < cw || oh + 1 < ch);
    *upscaled = fsr || down;  // (the result fills the window: no contents' scale left for the present)
    // F1 Sharpening (FSR 1's RCAS, settings.h SHARPEN_*): RCAS's strength in stops (0: strongest; < 0: none). Auto:
    // AMD's default 0.2 after an FSR upscale only, as before; Low / Medium / High also after the box downscale or on
    // the image at its own size.
    static const float stops[SHARPEN_N] = {0.2f, -1, 1.0f, 0.5f, 0.1f};
    int sm = g_settings.sharpen >= 0 && g_settings.sharpen < SHARPEN_N ? g_settings.sharpen : SHARPEN_AUTO;
    float sharp = sm == SHARPEN_AUTO && !fsr ? -1 : stops[sm];
    if (!smaa && !fsr && !down && sharp < 0) return v;
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        // Dynamic resolution: only the contents' part, and 64 pixels past it (the edge searches reach 2 x 16 pixels, so
        // the contents' pixels never read past it) - the window step's cost then scales with the factor like the game's
        // (and only the window's crop of it: post_crop_w / _h)
        post_area_w = (uint32_t)ceilf(cw * post_crop_w) + 64, post_area_h = (uint32_t)ceilf(ch * post_crop_h) + 64;
        // (g_vk.smaa_stencil, integrated GPUs) the weights only where the edge pass found edges (its shader discards
        // the others), as SMAA's reference integration does with a stencil
        TexBackend *sten = g_vk.smaa_stencil ? smaa_stencil_image(cb, b->width, b->height) : NULL;
        VkImageView in[3] = {v};
        post_pass_ex(cb, "smaa_edge.frag", in, 1, edges, m, true, sten, 1);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass_ex(cb, "smaa_weight.frag", wi, 3, weights, m, true, sten, 2);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        post_area_w = post_area_h = 0;
        v = post_view(out);
    }
    if (fsr) {
        float iw = (float)cw, ih = (float)ch;  // (EASU fetches texels of the contents: a larger texture needs no uv scale)
        TexBackend *e = post_image(3, ow, oh), *r = post_image(4, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        v = post_view(e);
        if (sharp >= 0) {
            float pr[8] = {exp2f(-sharp), 0, 0, 0, (float)ow, (float)oh};
            VkImageView ri_[3] = {v};
            post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
            v = post_view(r);
        }
    }
    if (down) {
        float pd[8] = {(float)cw / ow, (float)ch / oh, (float)cw, (float)ch};  // (the contents: Dynamic resolution)
        TexBackend *d = post_image(5, ow, oh);
        VkImageView di[3] = {v};
        post_pass(cb, "boxdown.frag", di, 1, d, pd, false);
        v = post_view(d);
    }
    if (sharp >= 0 && !fsr) {  // (after the box downscale: at the window's size; else the contents' part of the image)
        uint32_t sw = down ? ow : cw, sh = down ? oh : ch;
        TexBackend *r = down ? post_image(4, ow, oh) : post_image(6, b->width, b->height);
        float pr[8] = {exp2f(-sharp), 0, 0, 0, (float)sw, (float)sh};  // (RCAS reads clamped to the contents)
        VkImageView ri_[3] = {v};
        post_area_w = sw, post_area_h = sh;
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        post_area_w = post_area_h = 0;
        v = post_view(r);
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1, pdn = -1;
        static float psh = -2;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs || down != pdn || sharp != psh)
            LOG("[post] %ux%u%s%s%s -> %ux%u, sharpening %.1f\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : "",
                down ? " box" : "", ow, oh, sharp);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr; pdn = down; psh = sharp;
    }
    return v;
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    // Dynamic: the image occupies the top-left part of the texture; FSR maps that part to its whole output, otherwise
    // the present samples the part
    float fx = b->scalable && b->ax > 0 ? b->sx / b->ax : 1, fy = b->scalable && b->ay > 0 ? b->sy / b->ay : 1;
    if (g_vk.hdr) {  // (vk_hdr_encode: where the game image is, to find its HUD)
        hdr_game = b;
        float g[12] = {vx, vy, vw > 0 ? 1 / vw : 0, vh > 0 ? 1 / vh : 0, pv[4] * fx, pv[5] * fy, pv[6] * fx, pv[7] * fy, pv[0]};
        memcpy(hdr_place, g, sizeof hdr_place);
    }
    bool upscaled = false;
    static int crop_area = -1;
    if (crop_area < 0) crop_area = !ENV("LARECOMP_POST_CROP_AREA") || atoi(ENV("LARECOMP_POST_CROP_AREA")) != 0;
    post_crop_w = crop_area && pv[6] > 0 ? fminf(1, fmaxf(0, pv[4]) + pv[6]) : 1;
    post_crop_h = crop_area && pv[7] > 0 ? fminf(1, fmaxf(0, pv[5]) + pv[7]) : 1;
    VkImageView src = post_process(cb, b, fx, fy, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh, &upscaled);
    float pvc[8];
    memcpy(pvc, pv, sizeof pvc);
    if (!upscaled) { pvc[4] *= fx; pvc[5] *= fy; pvc[6] *= fx; pvc[7] *= fy; }
    pv = pvc;
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    float pc[12];
    memcpy(pc, pv, 32);
    screen_filter_params(pc + 8);
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &full);
}

// (hdr_snaps above) t's image now -> its copy: the copy keeps t's format, read raw like t (raw_view)
static void hdr_snapshot(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (!b->image || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || b->levels != 1 || b->layers != 1 || b->samples > 1) return;
    static int next;
    int k = hdr_snaps[0].shown == t ? 0 : hdr_snaps[1].shown == t ? 1 : !hdr_snaps[0].shown ? 0 : !hdr_snaps[1].shown ? 1 : (next ^= 1);
    hdr_snaps[k].shown = t;
    hdr_snaps[k].frame = vk_frame_counter();
    TexBackend *d = &hdr_snaps[k].img;
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    if (d->image && (d->width != b->width || d->height != b->height || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {b->width, b->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return; }
        d->format = f; d->width = b->width; d->height = b->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    gp_mark(cb, "the picture kept from before the HUD %ux%u", b->width, b->height);
    vk_full_barrier(cb);
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .extent = {b->width, b->height, 1}};
    rec_CmdCopyImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
}

// HDR output (F1 > Video > HDR; device.c vk_frame_end): the window's SDR image (sdr; base: its copy from before the
// overlay, or none) -> the window's HDR image (dst, g_vk.hdr_format) through hdr.frag. Its push constants: the game
// image's place in the window and its uv crop (vk_present_draw), paper white / 80, peak / paper white, the knee
// (LARECOMP_HDR_KNEE, linear; 0.45), and the flags. Without the game's picture before its HUD (the start screen, no
// snapshot yet) nothing is brightened: all of it at paper white.
void vk_hdr_encode(VkCommandBuffer cb, VkImageView sdr, VkImageView base, VkImageView dst) {
    static VkPipelineLayout layout;
    static VkDescriptorSetLayout dsl;
    static VkPipeline pipe;
    static VkFormat pipe_fmt;
    if (!layout) {
        VkDescriptorSetLayoutBinding bd[4];
        for (uint32_t i = 0; i < 4; i++)
            bd[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = bd};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &dsl));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &layout));
    }
    if (!pipe || pipe_fmt != g_vk.hdr_format) {  // (an old one may still be in flight: kept, a few per session at most)
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("post.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("hdr.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                                   .pAttachments = &cba};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &g_vk.hdr_format};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                           .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                           .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = layout};
        VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipe));
        pipe_fmt = g_vk.hdr_format;
    }
    TexBackend *game = hdr_game;
    hdr_game = NULL;  // (this frame's only: the start screen draws no game image)
    TexBackend *sb = game ? hdr_snap_of(game) : NULL;
    VkImageView shown_v = sb ? raw_view(game) : VK_NULL_HANDLE, scene_v = shown_v ? post_view(sb) : VK_NULL_HANDLE;
    static float knee = -1;
    if (knee < 0) knee = ENV("LARECOMP_HDR_KNEE") ? (float)atof(ENV("LARECOMP_HDR_KNEE")) : 0.45f;
    if (knee < 0 || knee > 0.95f) knee = 0.45f;
    float paper = (float)g_settings.hdr_paper, peak = (float)g_settings.hdr_peak;
    float pc[16];
    memcpy(pc, hdr_place, 8 * sizeof(float));
    pc[8] = paper / 80, pc[9] = peak > paper ? peak / paper : 1, pc[10] = knee, pc[11] = 0;
    pc[12] = g_vk.hdr_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT, pc[13] = base != VK_NULL_HANDLE, pc[14] = scene_v != VK_NULL_HANDLE;
    pc[15] = hdr_place[8] > 0.5f;
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkSampler lin = vk_default_sampler(true);
    VkDescriptorImageInfo ii[4] = {{lin, sdr, VK_IMAGE_LAYOUT_GENERAL}, {lin, base ? base : sdr, VK_IMAGE_LAYOUT_GENERAL},
                                   {lin, scene_v ? shown_v : sdr, VK_IMAGE_LAYOUT_GENERAL},
                                   {lin, scene_v ? scene_v : sdr, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[4];
    for (uint32_t i = 0; i < 4; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i]};
    rec_UpdateDescriptorSets(4, wr);
    VkExtent2D ext = g_vk.sc_extent;
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dst,
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, ext}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)ext.width, (float)ext.height, 0, 1};
    VkRect2D sc = {{0, 0}, ext};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    rec_CmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// Only the part its contents occupy (Dynamic resolution: the top-left part; the rest holds older frames).
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    // (the game's picture as it is shown: without what the window's shape cuts off, with the screen filter)
    bool player = !strncmp(path, "screenshots/", 12), shown = player || strstr(path, "frame_");
    if (shown) memcpy(crop, vk_shot_crop(), sizeof crop);
    float fx = (float)content_extent((int)b->width, b->scalable, b->sx, b->ax) / (float)b->width;
    float fy = (float)content_extent((int)b->height, b->scalable, b->sy, b->ay) / (float)b->height;
    crop[0] *= fx; crop[1] *= fy; crop[2] *= fx; crop[3] *= fy;
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    // (an sRGB texture sampled decodes to linear: written back through an sRGB target, the PNG holds its own bytes -
    // what a texture dump / HD pack wants. RGBA8 sRGB images are read raw already: raw_view.)
    VkFormat of = vk_format_is_srgb(b->format) && b->format != VK_FORMAT_R8G8B8A8_SRGB && b->format != VK_FORMAT_B8G8R8A8_SRGB
                ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = of,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = of, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline_ex(of, strstr(path, "textures/") != NULL);  // (dumps keep their alpha)
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &wr);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float pv[12] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    if (shown) screen_filter_params(pv + 8);
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pv);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    if (player) vk_save_png_later(path, out.ptr, w, h, false);  // (F10, the game's photos)
    else vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
// The records come from the threads that wrote them, a cache line at a time: waiting for the next one was a tenth of this
// thread's time in a busy street (83000 records a frame in 4700 lists there). They lie one after another, and an address
// past the end is only a hint, never read.
static void rec_ahead(uint64_t p, int from, int to) {
    for (int o = from; o < to; o += 64) __builtin_prefetch((const uint8_t *)(uintptr_t)p + o);
}
static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle, rt_rec = 0;  // (rt_rec: the last CMD_SET_RENDER_TARGETS of this list, no call since)
    rec_ahead(p, 0, 512);
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        rec_ahead(p, 512, 640);
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if (xm_open && !xm_keeps(r)) xm_end_shared(xm_back_n);
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP:
            p = r->x[0];
            rec_ahead(p, 0, 512);
            continue;
        case CMD_CALL: {
            vs_hist_add(r, depth);
            const uint64_t *h = x;
            rt_rec = 0;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) {
                if (i + 1 < r->x[0]) rec_ahead(h[i + 1], 0, 512);
                if (i + 2 < r->x[0]) rec_ahead(h[i + 2], 0, 256);
                list_at[depth + 1] = (ListAt){h, i + 1, r->x[0], r->x[6], r->x[5] != 0};
                exec_list(h[i], depth + 1);
            }
            break;
        }
        case CMD_BIND_PROGRAM: {  // (program, NVNshaderStageBits): a game may bind its stages from several programs
            vs_hist_add(r, depth);
            NvnProgram *p = (NvnProgram *)(uintptr_t)r->x[0];
            uint32_t m = (uint32_t)r->x[1] & 0x3F;
            if (!m) m = 0x3F;
            if (ENV("LARECOMP_LOG_BINDPROG")) {
                static int n;
                if (n++ < 40) LOG("[bindprog] %p stages %#x (program has %#x)\n", (void *)p, m, p ? p->stage_mask : 0);
            }
            for (int i = 0; i < 6; i++) {
                if (!(m >> i & 1)) continue;
                if (p && (p->stage_mask >> i & 1)) {
                    st.comp.stages[i] = p->stages[i];
                    st.comp.stage_mask |= 1u << i;
                } else {
                    memset(&st.comp.stages[i], 0, sizeof st.comp.stages[i]);
                    st.comp.stage_mask &= ~(1u << i);
                }
            }
            st.program = st.comp.stage_mask ? &st.comp : NULL;
            break;
        }
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB:
            vs_hist_add(r, depth);
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            break;
        case CMD_BIND_VERTEX_STREAM:
            vs_hist_add(r, depth);
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            vs_hist_add(r, depth);
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8), tex_dirty[r->x[0]] |= 1u << (r->x[1] + i);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            rt_of(r, &st.rt);
            rt_rec = p;
            static int always = -1;
            if (always < 0) always = ENV("LARECOMP_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) st.rt_dirty = true;
            // (the clothing screen's character image left: DLAA resolves it - its depth is still the one it was drawn with)
            if (pv_cur.tex && !pv_cur.done && pv_cur.frame == vk_frame_counter() && prev.color[0] == pv_cur.tex &&
                st.rt.color[0] != pv_cur.tex)
                pv_resolve();
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_DEPTH_CLAMP: st.depth_clamp = r->x[0] & 1; break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            if (render_skip(r)) break;
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (ENV("LARECOMP_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            clear_rec = p, clear_rt = rt_rec, clear_deep = depth;
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            clear_rec = 0;
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            if (render_skip(r)) break;
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear_rec = p, clear_rt = rt_rec, clear_deep = depth;
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
                clear_rec = 0;
            }
            break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: draw_age(r); if (!render_skip(r)) draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw_age(r); ib_note(r, false); pw_draw_note(r, r->op, r->x[3], "execute"); if (!render_skip(r)) draw(r, true); break;
        case CMD_BEGIN_XFB: xfb_on = true; stat_xfb_sessions++; xm_before = xm_back_n; break;
        case CMD_END_XFB: {
            xfb_on = false;
            // the mirror's output, to the heap right away: shaders read it there as storage (e.g. the characters'
            // shading - left for the submission's end, cutscenes drew them black and scenery vanished)
            // sessions that follow each other: after the last of them
            if (xm_back_n && xm_batch_on()) xm_open = true;
            else if (xm_back_n) xm_end_shared(xm_back_n);
            static int nlog = -1;  // (debug) LARECOMP_LOG_XFB_DATA=<n>: the first entries of n sessions' buffers, as written
            if (nlog < 0) nlog = ENV("LARECOMP_LOG_XFB_DATA") ? atoi(ENV("LARECOMP_LOG_XFB_DATA")) : 0;
            if (nlog > 0 && renderer_present_count() > 600 && gmem_buf) {
                nlog--;
                if (xm_back_n) xm_end_shared(xm_back_n);
                vk_end_pass();
                for (int b = 0; b < 3; b++) {
                    uint64_t a = xfb_addr[b];
                    if (!a || !GM_IN(a, 64)) continue;
                    VkSpan rb = vk_readback(64);
                    VkBufferCopy bc = {GM_OFF(a), rb.off, 64};
                    vk_full_barrier(vk_cmd());
                    rec_CmdCopyBuffer(vk_cmd(), gmem_buf, rb.buf, 1, &bc);
                    renderer_flush();
                    const float *f = rb.ptr;
                    const uint32_t *u = rb.ptr;
                    LOG("[xfb] buffer %d %llx: %g %g %g %g %g %g | %08x %08x %08x %08x\n", b, (unsigned long long)a, f[0], f[1], f[2], f[3], f[4],
                        f[5], u[0], u[1], u[2], u[3]);
                }
            }
            break;
        }
        case CMD_BIND_XFB_BUFFER:
            pw_op("transform feedback buffer", r->x[1], r->x[2]);
            if (r->x[0] < 4) { xfb_addr[r->x[0]] = r->x[1]; xfb_size[r->x[0]] = r->x[2]; }
            break;
        case CMD_BIND_XFB_BUFFERS: {
            const uint64_t *b = x;
            for (uint64_t i = 0; i < r->x[1] && i < 4 && r->x[0] + i < 4; i++) {
                xfb_addr[r->x[0] + i] = b[2 * i];
                xfb_size[r->x[0] + i] = b[2 * i + 1];
                pw_op("transform feedback buffer", b[2 * i], b[2 * i + 1]);
            }
            break;
        }
        case CMD_SET_RASTERIZER_DISCARD: raster_discard = r->x[0] & 1; break;
        case CMD_SET_RENDER_ENABLE: {
            static int nlog;
            if (nlog++ < 16) LOG("[render-enable] SetRenderEnable %llu\n", (unsigned long long)r->x[0]);
            render_off = render_enable_on() && !(r->x[0] & 1);
            break;
        }
        case CMD_SET_RENDER_ENABLE_CONDITIONAL: {  // (mode: 0 render if equal, 1 if not equal; two 16-byte counter reports)
            const uint64_t *v = (const uint64_t *)(uintptr_t)r->x[1];
            bool eq = v && v[0] == v[2], on = r->x[0] == 0 ? eq : !eq;
            static int nlog;
            if (nlog++ < 32) LOG("[render-enable] Conditional mode %llu at %llx: %llx vs %llx -> %s\n", (unsigned long long)r->x[0],
                                 (unsigned long long)r->x[1], v ? (unsigned long long)v[0] : 0ull, v ? (unsigned long long)v[2] : 0ull,
                                 on ? "on" : "OFF");
            render_off = render_enable_on() && v && !on;
            break;
        }
        case CMD_DRAW_XFB: {
            static int nlog;
            if (nlog++ < 4) LOG("[xfb] DrawTransformFeedback mode %llu control %llx\n", (unsigned long long)r->x[0], (unsigned long long)r->x[1]);
            break;
        }
        case CMD_DRAW_ARRAYS_INDIRECT: case CMD_DRAW_ELEMENTS_INDIRECT:
        case CMD_MULTI_DRAW_ARRAYS_INDIRECT_COUNT: case CMD_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT:
            draw_age(r);
            if (r->op == CMD_DRAW_ELEMENTS_INDIRECT) ib_note(r, false);
            if (r->op == CMD_DRAW_ELEMENTS_INDIRECT || r->op == CMD_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT) pw_draw_note(r, r->op, r->x[2], "execute");
            if (!render_skip(r)) draw_indirect(r);
            break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            pw_op("UpdateUniformBuffer", r->x[0] + r->x[2], r->x[3]);
            {   // (test) LARECOMP_UBO_FLUSH=1: the GPU work recorded before runs first - on the console the update is
                // in GPU order, here it lands in guest memory at once, under shaders that read it directly
                static int fl = -1;
                if (fl < 0) fl = ENV("LARECOMP_UBO_FLUSH") ? 1 : 0;
                if (fl) { wait_why = "UpdateUniformBuffer (test)"; renderer_flush(); }
            }
            memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
            break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = ENV("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            list_fenced = true;
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            gw_note("report counter", (uint64_t)(uintptr_t)out, 16, type);
            out[0] = 0;
            // SAMPLES_PASSED (occlusion queries: Pokémon Z-A tests its objects with point draws and skips those that
            // pass no samples): no occlusion queries here, so a count that always grows - every object visible
            static uint64_t samples;
            if (type == 1) out[0] = samples += 1u << 20;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            // (overlap) the game reads this pair before its GPU work is done: the end counter reports the latest
            // completed pair's GPU span after this pair's start (the frame before, as a frame-late measurement)
            if (mode == 2 && overlap_on() && prev_out && out - prev_out == 2) out[1] = prev_out[1] + atomic_load(&g_last_gpu_frame_ticks);
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = ENV("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(ENV("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: pw_op("CopyTextureToBuffer", r->x[3], 0); copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            pw_op("CopyBufferToBuffer", r->x[1], r->x[2]);
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            gw_note("buffer copy (CPU, at translation)", r->x[1], r->x[2], r->x[0]);
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            args_trace("copy", r->x[0]);
            break;
        default: break;
        }
        p += r->size;
    }
}

// submit: end the submission after this list (else it goes on into the next list's)
static void execute_one(uint64_t handle, bool submit) {
    extern void plat_sample_focus(void);  // (runtime/platform.h: LARECOMP_SAMPLE_EXEC samples this thread)
    plat_sample_focus();
    exec_gen++;
    uint64_t t0 = SDL_GetTicksNS();
    pw_check("before a submission");
    args_trace("cpu (before submission)", handle);
    exec_list(handle, 0);
    uint64_t dt = SDL_GetTicksNS() - t0;
    cum_exec += dt;
    if (prof) prof_exec += dt;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = ENV("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    static long batch_draws = -1;
    if (batch_draws < 0) batch_draws = ENV("LARECOMP_VK_BATCH_DRAWS") ? atol(ENV("LARECOMP_VK_BATCH_DRAWS")) : 400;
    if (sync_submit) renderer_flush();
    else if (submit || list_fenced || cum_draws - submit_draws >= (uint64_t)batch_draws) renderer_submit();
    else if (xm_back_n && !xm_open) xm_end_shared(xm_back_n);  // (as a submission's end does: a later list may read it)
    list_fenced = false;
}

void backend_execute(uint64_t handle) {
    vk_rfx_render_start();
    list_at[0] = (ListAt){0};
    execute_one(handle, true);
}

// The game hands its command lists over a frame at a time (Pokémon Z-A: ~100 in one nvnQueueSubmitCommands): they go
// to the GPU in a few submissions instead of one each. ~80 submissions a frame cost ~20 % of the render thread
// (vkQueueSubmit, a new command buffer and its state, the vertex cache's write-tracking query, a ring slot each).
// A submission still ends after a list with a fence in it (a waiter on another thread must not find it pending, as
// before), after LARECOMP_VK_BATCH_DRAWS draws (default 400: the GPU starts on the frame while the rest is
// translated), and with the call. LARECOMP_VK_SUBMIT_EACH=1: one submission per list, as before.
void backend_execute_batch(const uint64_t *handles, int n) {
    static int each = -1;
    if (each < 0) each = ENV("LARECOMP_VK_SUBMIT_EACH") != NULL;
    vk_rfx_render_start();
    for (int i = 0; i < n; i++) {
        list_at[0] = (ListAt){handles, (uint64_t)i + 1, (uint64_t)n, 0, false};
        execute_one(handles[i], each || i == n - 1);
    }
}

// A device fault's address owner (device.c ab_explain): which of this file's buffers (or the guest window import's
// memory) the handle is, NULL when none. Called after the device is lost - only reads the tables.
const char *vk_exec_buffer_kind(uint64_t handle) {
    VkBuffer b = (VkBuffer)(uintptr_t)handle;
    if (!b) return NULL;
    static char tmp[96];
    if (b == gmem_buf || (VkDeviceMemory)(uintptr_t)handle == gmem_mem) {
        snprintf(tmp, sizeof tmp, "guest window import: guest %llx + %llu MB", (unsigned long long)(gwin_base + gmem_lo),
                 (unsigned long long)(gmem_size >> 20));
        return tmp;
    }
    if (b == xm_buf) return "transform feedback mirror";
    if (b == gfast_buf) return "GMEM_FAST compute copy";
    if (b == gorig_buf) return "GMEM_FAST merge twin";
    if (b == gc_dummy) return "guest heap chunk placeholder";
    if (b == gc_miss_buf) return "guest heap miss counters";
    for (int k = 0; k < gc_n; k++)
        if (b == gc[k].buf || (VkDeviceMemory)(uintptr_t)handle == gc[k].mem) { snprintf(tmp, sizeof tmp, "guest heap chunk %d", k); return tmp; }
    for (int i = 0; i < nchunks; i++)
        if (b == chunks[i].buf) { snprintf(tmp, sizeof tmp, "transient ring chunk %d", i); return tmp; }
    for (int i = 0; i < VC_TAB; i++)
        if (b == vc_tab[i].buf) {
            snprintf(tmp, sizeof tmp, "vertex cache: guest %llx + %llu KB", (unsigned long long)(gwin_base + vc_tab[i].lo),
                     (unsigned long long)((vc_tab[i].hi - vc_tab[i].lo) >> 10));
            return tmp;
        }
    return NULL;
}

// The [mem] line's counts (device.c): what grows over a long session shows next to the process size (#70).
void vk_exec_counts(uint32_t *progs, uint32_t *pipes, uint32_t *cs) { *progs = prog_kv.n; *pipes = pipe_kv.n; *cs = cs_content_kv.n; }
// (the code addresses those compute programs were met at: they grow as areas stream in, the programs stay few - the
// [mem] line shows both; with a fixed 256-address table this filled after ~20 min and every dispatch rebuilt, 6c7005d)
uint32_t vk_exec_cs_addresses(void) { return cs_kv.n; }

// nvnTextureReadTexels[Strided] (objects.c, on the translating thread): copy_texture_to_buffer with the call's strides
// in place of the command buffer's (nvnCommandBufferSetCopyStrides) - the GPU's copy, waited for, into data.
void backend_texture_read(NvnTexture *t, const void *view, const int32_t region[6], void *data, uint64_t row_stride,
                          uint64_t image_stride) {
    TexRefRec ref = {.tex = (uint64_t)(uintptr_t)t};
    if (view) { ref.has_view = 1; memcpy(&ref.view, view, sizeof ref.view); }
    memcpy(ref.region, region, sizeof ref.region);
    uint64_t row = st.copy_row_stride, img = st.copy_image_stride;
    st.copy_row_stride = row_stride, st.copy_image_stride = image_stride;
    copy_texture_to_buffer(&ref, (uint64_t)(uintptr_t)data);
    st.copy_row_stride = row, st.copy_image_stride = img;
}
