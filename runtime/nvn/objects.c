// NVN objects, builders, and state objects (everything except command recording).
#include <pthread.h>
#include <stdatomic.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel.h"
#include "nvn.h"
#include "shader_prep.h"
#include "rqueue.h"
#include "../settings.h"

void renderer_sync(void);

static uint64_t next_debug_id = 1;

// ================================================================== device
// NVNdeviceInfo -> value
static uint32_t device_integer(uint32_t which) {
    static const uint32_t v[] = {
        [0] = 53, [1] = 207,           // API version
        [2] = 14, [3] = 65536, [4] = 256, [5] = 8, [6] = 16, [7] = 4, [8] = 16, [9] = 32,
        [10] = 16, [11] = 4, [12] = 4, [13] = 4, [14] = 16, [15] = 32, [16] = 32,
        [17] = 256, [18] = 256,        // reserved texture / sampler descriptors
        [19] = 4, [20] = 8, [21] = 0x10000, [22] = 0x1000,
        [23] = 256, [24] = 256, [25] = 4096, [26] = 0x20000, [27] = 16,
        [28] = 1536, [29] = 1024, [30] = 64, [31] = 1536,
        [32] = 0x7FFFFFFF, [33] = 65535, [34] = 65535,
        [35] = 8, [36] = 1048576, [37] = 4096, [38] = 16, [39] = 0x10000,
        [40] = 1, [41] = 1, [42] = 1,  // min/max filtering, stencil8, ASTC
        [43] = 0x40000, [44] = 15, [45] = 2048,
        [46] = 1, [47] = 5, [48] = 1, [49] = 15,
        [50] = 256, [51] = 1, [52] = 0, [53] = 0, [54] = 0, [55] = 256, [56] = 1, [57] = 0x1000,
        [58] = 1, [59] = 1, [60] = 1, [61] = 1, [62] = 1, [63] = 1, [64] = 1,
    };
    return which < sizeof v / sizeof *v ? v[which] : 0;
}

NVN(nvnDeviceBuilderSetDefaults) { G(uint32_t, A(0), 0) = 0; }
NVN(nvnDeviceBuilderSetFlags) { G(uint32_t, A(0), 0) = (uint32_t)A(1); }
NVN(nvnDeviceBuilderGetFlags) { RET(G(uint32_t, A(0), 0)); }
NVN(nvnDeviceInitialize) {
    static bool once;
    if (!once) {
        once = true;
        rq_hang_watch_start();  // (before anything of the renderer can hang: rqueue.c)
        backend_init();
    }
    extern void shader_prep_boot(const char *romfs);
    shader_prep_boot(g_romfs_dir);  // (once, and again after a reboot that cut it short. LARECOMP_SHADER_PREP=1, tests: what the start screen's setup does)
    LOG("[nvn] device initialized\n");
    extern void distances_boot(void);
    distances_boot();  // (Pokémon Z-A: more memory for models, before the game makes its pools)
    RET(1);
}
NVN(nvnDeviceFinalize) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnDeviceFinalize\n"); }
NVN(nvnDeviceSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnDeviceSetDebugLabel\n"); }
NVN(nvnDeviceGetInteger) { *(int32_t *)AP(2) = (int32_t)device_integer((uint32_t)A(1)); }
NVN(nvnDeviceGetCurrentTimestampInNanoseconds) {
    RET(plat_now_ns());
}
NVN(nvnDeviceGetTimestampInNanoseconds) {  // counter.timestamp: Switch GPU ticks (614.4 MHz, as the counters are written)
    RET((uint64_t)((unsigned __int128)G(uint64_t, A(1), 8) * 625 / 384));
}
NVN(nvnDeviceSetIntermediateShaderCache) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnDeviceSetIntermediateShaderCache\n"); }
NVN(nvnDeviceGetTextureHandle) { RET((A(1) & 0xFFFFF) | ((A(2) & 0xFFF) << 20)); }
NVN(nvnDeviceGetTexelFetchHandle) { RET(A(1) & 0xFFFFF); }
NVN(nvnDeviceGetImageHandle) { RET(A(1) & 0xFFFFF); }
NVN(nvnDeviceGetSeparateTextureHandle) { RET(A(1) & 0xFFFFF); }
NVN(nvnDeviceGetSeparateSamplerHandle) { RET((A(1) & 0xFFF) << 20); }
NVN(nvnDeviceInstallDebugCallback) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnDeviceInstallDebugCallback\n"); }
NVN(nvnDeviceGenerateDebugDomainId) { RET(1); }
static uint32_t window_origin, depth_mode;
RT_ON_RESET(nvn_device_reset) { window_origin = depth_mode = 0; }  // (the next boot sets its own)
NVN(nvnDeviceSetWindowOriginMode) { window_origin = (uint32_t)A(1); LOG("[nvn] window origin mode %u\n", window_origin); }
uint32_t nvn_window_origin(void) { return window_origin; }
uint32_t nvn_depth_mode(void) { return depth_mode; }
NVN(nvnDeviceGetWindowOriginMode) { RET(window_origin); }
NVN(nvnDeviceSetDepthMode) { depth_mode = (uint32_t)A(1); LOG("[nvn] depth mode %u\n", depth_mode); }
NVN(nvnDeviceGetDepthMode) { RET(depth_mode); }
NVN(nvnDeviceRegisterFastClearColor) { RET(1); }
NVN(nvnDeviceRegisterFastClearColori) { RET(1); }
NVN(nvnDeviceRegisterFastClearColorui) { RET(1); }
NVN(nvnDeviceRegisterFastClearDepth) { RET(1); }
NVN(nvnDeviceApplyDeferredFinalizes) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnDeviceApplyDeferredFinalizes\n"); }
NVN(nvnDeviceFinalizeCommandHandle) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnDeviceFinalizeCommandHandle\n"); }
NVN(nvnDeviceIsExternalDebuggerAttached) { RET(0); }
NVN(nvnDeviceWalkDebugDatabase) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnDeviceWalkDebugDatabase\n"); }

// ================================================================== queue
// QueueBuilder layout: device@0 flags@8 cmd@0xC compute@0x10 control@0x14 mem@0x18 memsize@0x20
//                      flush@0x28 priority@0x2C
NVN(nvnQueueBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnQueueBuilderSetDefaults) {
    memset(AP(0), 0, 0x30);
    G(uint32_t, A(0), 0x0C) = 0x10000;
    G(uint32_t, A(0), 0x10) = 0x40000;
    G(uint32_t, A(0), 0x14) = 0x4000;
    G(uint32_t, A(0), 0x28) = 0x8000;
    G(uint32_t, A(0), 0x2C) = 1;
}
NVN(nvnQueueBuilderSetFlags) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetCommandMemorySize) { G(uint32_t, A(0), 0x0C) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetComputeMemorySize) { G(uint32_t, A(0), 0x10) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetControlMemorySize) { G(uint32_t, A(0), 0x14) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetQueueMemory) { G(uint64_t, A(0), 0x18) = A(1); G(uint64_t, A(0), 0x20) = A(2); }
NVN(nvnQueueBuilderSetCommandFlushThreshold) { G(uint32_t, A(0), 0x28) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetQueuePriority) { G(uint32_t, A(0), 0x2C) = (uint32_t)A(1); }
NVN(nvnQueueBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnQueueBuilderGetFlags) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnQueueBuilderGetCommandMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x0C); RET(1); }
NVN(nvnQueueBuilderGetComputeMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x10); RET(1); }
NVN(nvnQueueBuilderGetControlMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x14); RET(1); }
NVN(nvnQueueBuilderGetCommandFlushThreshold) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x28); RET(1); }
NVN(nvnQueueBuilderGetQueuePriority) { RET(G(uint32_t, A(0), 0x2C)); }
NVN(nvnQueueBuilderGetMemorySize) { RET(0x10000); }  // required queue memory
NVN(nvnQueueBuilderGetQueueMemorySize) { RET(G(uint64_t, A(0), 0x20)); }
NVN(nvnQueueBuilderGetMemory) { RET(G(uint64_t, A(0), 0x18)); }

NVN(nvnQueueInitialize) { RET(1); }
NVN(nvnQueueFinalize) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnQueueFinalize\n"); }
NVN(nvnQueueSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnQueueSetDebugLabel\n"); }
NVN(nvnQueueGetError) { RET(0); }
NVN(nvnQueueGetTotalCommandMemoryUsed) { RET(0); }
NVN(nvnQueueGetTotalControlMemoryUsed) { RET(0); }
NVN(nvnQueueGetTotalComputeMemoryUsed) { RET(0); }
NVN(nvnQueueResetMemoryUsageCounts) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnQueueResetMemoryUsageCounts\n"); }
// (Render thread off) A texture finalized on one game thread while another thread's nvnQueueSubmitCommands runs a list that reads it
// through the texture pool was freed under it (its backend pointer then garbage: a crash in vk_view_int_kind, a few
// times in a dozen runs). The two take turns; recursive, as executing a list may end up finalizing.
static pthread_mutex_t exec_lock;
static pthread_once_t exec_lock_once = PTHREAD_ONCE_INIT;
static void exec_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&exec_lock, &a);
    pthread_mutexattr_destroy(&a);
}
static void exec_lock_take(void) { pthread_once(&exec_lock_once, exec_lock_init); pthread_mutex_lock(&exec_lock); }
static void exec_lock_give(void) { pthread_mutex_unlock(&exec_lock); }

// What the game presents: the crop it set on the window (nvnWindowSetCrop: x, y, w, h in texels) and the size of the window texture, in the game's own
// units (before the render scale). Handheld mode presents a 1280x720 part of a 1920x1080 texture; the backend shows only that part.
int g_present_crop[4];

static void present_pace_submit(void);
NVN(nvnQueueSubmitCommands) {
#ifndef __APPLE__
    extern void vk_rfx_submitted(void);
    vk_rfx_submitted();  // (NVIDIA Reflex: the game's own part of the frame ends here)
#endif
    present_pace_submit();
    int n = (int)A(1);
    const uint64_t *handles = AP(2);
    bool rq = rq_on();
    uint64_t t0 = plat_now_ns();
    if (rq) {
        rq_submit_lists(handles, n);  // the render thread translates them (rqueue.c)
    } else {
        exec_lock_take();
        backend_execute_batch(handles, n);
        exec_lock_give();
    }
    g_submit_ns += plat_now_ns() - t0;
}
__thread uint64_t g_submit_ns, g_gpu_wait_ns;
NVN(nvnQueueFlush) { (void)c; }
NVN(nvnQueueFinish) {
    (void)c;
    if (rq_on()) rq_drain();
    uint64_t t0 = plat_now_ns();
    rq_watch("QueueFinish: the GPU", 0);
    renderer_sync();
    rq_watch(NULL, 0);
    g_gpu_wait_ns += plat_now_ns() - t0;
}

static NvnSync *sync_of(uint64_t guest) {
    NvnSync *s = HOST(NvnSync, guest);
    if (!s) { s = calloc(1, sizeof *s); SET_HOST(guest, s); }
    return s;
}
uint64_t renderer_fence_seq(void);
void renderer_wait_seq(uint64_t seq);
// A fence's seq: the render thread's item number when it's on (rqueue.c), else the backend's submission number.
NVN(nvnQueueFenceSync) { NvnSync *s = sync_of(A(1)); s->signaled = 1; s->seq = rq_on() ? rq_fence_seq() : renderer_fence_seq(); }
void nvn_sync_set_seq(uint64_t guest, uint64_t seq) {
    // (the render thread: the list's number was set when it was queued; the game may have placed this sync again in
    // a later list since, and that number must stay)
    if (rq_current_item()) return;
    NvnSync *s = sync_of(guest);
    s->signaled = 1;
    s->seq = seq;
}
NVN(nvnQueueWaitSync) { RET(1); }

// ================================================================== sync / event
NVN(nvnSyncInitialize) { SET_HOST(A(0), calloc(1, sizeof(NvnSync))); RET(1); }
NVN(nvnSyncFinalize) { free(HOST(NvnSync, A(0))); SET_HOST(A(0), 0); }
NVN(nvnSyncSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnSyncSetDebugLabel\n"); }
void renderer_flush(void);
NVN(nvnSyncWait) {  // NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED
    static int flush = -1;
    static uint64_t n;
    if (flush < 0) flush = ENV("LARECOMP_SYNC_FLUSH") ? 1 : 0;
    if (ENV("LARECOMP_LOG_SYNC") && n++ % 60 == 0) LOG("[nvn] SyncWait #%llu (lr %llx)\n", (unsigned long long)n, (unsigned long long)c->x[30]);
    static int whole = -1;  // LARECOMP_SYNC_ALL=1: old behaviour, wait for all submitted work
    if (whole < 0) whole = getenv("LARECOMP_SYNC_ALL") ? 1 : 0;
    uint64_t t0 = 0;
    if (flush) { if (rq_on()) rq_flush(); else { t0 = plat_now_ns(); renderer_flush(); } }
    else if (whole) { if (rq_on()) rq_drain(); t0 = plat_now_ns(); rq_watch("SyncWait (all): the GPU", 0); renderer_sync(); }
    else {  // only the submission that holds this fence
        uint64_t seq = sync_of(A(0))->seq, q = seq;
        static int stats = -1;  // (LARECOMP_LOG_PACE: which fences the game waits on, and how long)
        if (stats < 0) stats = getenv("LARECOMP_LOG_PACE") != NULL;
        uint64_t behind = 0, w0 = 0;
        bool cur = false, untranslated = false;
        if (seq && rq_on()) {
            if (stats) { cur = rq_fence_info(seq, &behind, &untranslated); w0 = plat_now_ns(); }
            seq = rq_wait_item(seq);  // translated and submitted; then its GPU work
        }
        t0 = plat_now_ns();
        rq_watch("SyncWait: the GPU, submission", seq);
        renderer_wait_seq(seq);
        static long tr_at = -1;  // (debug, rqueue.c LARECOMP_RQ_TRACE) the game thread's fence waits in those frames
        if (tr_at < 0) tr_at = getenv("LARECOMP_RQ_TRACE") ? atol(getenv("LARECOMP_RQ_TRACE")) : 0;
        extern uint64_t renderer_present_count(void);
        if (tr_at && renderer_present_count() >= (uint64_t)tr_at && renderer_present_count() < (uint64_t)tr_at + 4)
        {
            extern uint64_t rq_trace_t0;
            LOG("[rq-trace] game frame %llu: fence wait item %llu (gpu %llu) from %.3f, translation %.3f ms, GPU %.3f ms\n",
                (unsigned long long)renderer_present_count(), (unsigned long long)q, (unsigned long long)seq,
                ((w0 ? w0 : t0) - rq_trace_t0) / 1e6, w0 ? (t0 - w0) / 1e6 : 0.0, (plat_now_ns() - t0) / 1e6);
        }
        if (stats && q && rq_on()) {
            static struct { uint64_t n, untranslated, behind, rq_ns, gpu_ns, tr_ns, head_ns; } st[2];
            static uint64_t total;
            uint64_t t1 = plat_now_ns(), tr, head;
            extern void rq_fence_times(uint64_t wait_start, uint64_t *translate_ns, uint64_t *head_ns);
            rq_fence_times(w0, &tr, &head);
            st[cur].n++, st[cur].untranslated += untranslated, st[cur].behind += behind;
            st[cur].rq_ns += t0 - w0, st[cur].gpu_ns += t1 - t0, st[cur].tr_ns += tr, st[cur].head_ns += head;
            if (++total % 600 == 0) {
                for (int k = 1; k >= 0; k--)
                    if (st[k].n)
                        LOG("[rq] fence waits (%s frame): %llu, not translated yet %llu, avg %.1f items queued after it, "
                            "avg wait for translation %.3f ms, for the GPU %.3f ms; its list: queued to translated %.3f ms, "
                            "translated %.3f ms before the wait\n", k ? "this" : "an earlier",
                            (unsigned long long)st[k].n, (unsigned long long)st[k].untranslated, (double)st[k].behind / st[k].n,
                            st[k].rq_ns / 1e6 / st[k].n, st[k].gpu_ns / 1e6 / st[k].n, st[k].tr_ns / 1e6 / st[k].n,
                            st[k].head_ns / 1e6 / st[k].n);
                memset(st, 0, sizeof st);
            }
        }
    }
    rq_watch(NULL, 0);
    if (t0) g_gpu_wait_ns += plat_now_ns() - t0;
    RET(0);
}
NVN(nvnSyncCreateGLSync) { RET(0); }
NVN(nvnSyncInitializeFromFencedGLSync) { RET(0); }

// EventBuilder: pool@0 offset@8 ; Event: storage address (u32 value lives in guest memory)
NVN(nvnEventBuilderSetDefaults) { G(uint64_t, A(0), 0) = 0; G(uint64_t, A(0), 8) = 0; }
NVN(nvnEventBuilderSetStorage) { G(uint64_t, A(0), 0) = A(1); G(uint64_t, A(0), 8) = A(2); }
NVN(nvnEventBuilderGetStorage) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnEventBuilderGetMemoryPool) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnEventBuilderGetMemoryOffset) { RET(G(uint64_t, A(0), 8)); }
static uint64_t event_addr(uint64_t ev) { return G(uint64_t, ev, 0); }
NVN(nvnEventInitialize) {
    uint64_t pool = G(uint64_t, A(1), 0), off = G(uint64_t, A(1), 8);
    G(uint64_t, A(0), 0) = HOST(NvnPool, pool)->storage + off;
    G(uint64_t, A(0), 8) = pool;
    G(uint64_t, A(0), 16) = off;
    RET(1);
}
NVN(nvnEventFinalize) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnEventFinalize\n"); }
NVN(nvnEventGetValue) { RET(*(uint32_t *)(uintptr_t)event_addr(A(0))); }
NVN(nvnEventSignal) { *(uint32_t *)(uintptr_t)event_addr(A(0)) = (uint32_t)A(2); }
NVN(nvnEventGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnEventGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }

// ================================================================== memory pools
// Builder: device@0 flags@8 storage@0x10 size@0x18
NVN(nvnMemoryPoolBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnMemoryPoolBuilderSetDefaults) { memset(AP(0), 0, 0x20); G(uint32_t, A(0), 8) = 0x9; }
NVN(nvnMemoryPoolBuilderSetFlags) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnMemoryPoolBuilderSetStorage) { G(uint64_t, A(0), 0x10) = A(1); G(uint64_t, A(0), 0x18) = A(2); }
NVN(nvnMemoryPoolBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnMemoryPoolBuilderGetFlags) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnMemoryPoolBuilderGetMemory) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnMemoryPoolBuilderGetSize) { RET(G(uint64_t, A(0), 0x18)); }

enum { POOLS = 256, BIG = 8 << 20 };
static NvnPool pools[POOLS];
static int npools;
static pthread_mutex_t pools_lock = PTHREAD_MUTEX_INITIALIZER;  // (the game makes pools on several threads, the render thread looks them up)
NVN(nvnMemoryPoolInitialize) {
    NvnPool *p = calloc(1, sizeof *p);
    p->storage = G(uint64_t, A(1), 0x10);
    p->size = G(uint64_t, A(1), 0x18);
    p->flags = G(uint32_t, A(1), 8);
    {   static int n;  // (pool kinds: flags; virtual pools have no storage of their own)
        if (n++ < 200 && ENV("LARECOMP_LOG_POOLS"))
            LOG("[nvn] MemoryPool %llx flags %#x storage %llx size %#llx\n", (unsigned long long)A(0), p->flags,
                (unsigned long long)p->storage, (unsigned long long)p->size);
    }
    SET_HOST(A(0), p);
    if (getenv("LARECOMP_LOG_BINDS")) LOG("[pool] %llx + %llu KB flags %#x\n", (unsigned long long)p->storage, (unsigned long long)(p->size >> 10), p->flags);
    // (nvn_pool_flags_at; full after the first scene: a big pool the shaders may read, as those of distances.c more_make,
    // takes the smallest one's place)
    pthread_mutex_lock(&pools_lock);
    if (npools == POOLS && p->size >= BIG) {
        int k = 0;
        for (int i = 1; i < POOLS; i++) if (pools[i].size < pools[k].size) k = i;
        memmove(&pools[k], &pools[k + 1], (size_t)(POOLS - 1 - k) * sizeof *pools);
        pools[POOLS - 1] = *p;
    } else if (npools < POOLS) pools[npools++] = *p;
    pthread_mutex_unlock(&pools_lock);
    RET(1);
}
// (debug) the flags of the pool holding a guest address (-1: none): CPU_NO_ACCESS 1, CPU_UNCACHED 2, CPU_CACHED 4,
// GPU_NO_ACCESS 8, GPU_UNCACHED 0x10, GPU_CACHED 0x20, SHADER_CODE 0x40, COMPRESSIBLE 0x80, PHYSICAL 0x100, VIRTUAL 0x200
int nvn_pool_flags_at(uint64_t addr) {
    int flags = -1;
    pthread_mutex_lock(&pools_lock);
    for (int i = npools - 1; i >= 0 && flags < 0; i--)
        if (addr >= pools[i].storage && addr < pools[i].storage + pools[i].size) flags = (int)pools[i].flags;
    pthread_mutex_unlock(&pools_lock);
    return flags;
}
NVN(nvnMemoryPoolFinalize) {
    NvnPool *p = HOST(NvnPool, A(0));
    pthread_mutex_lock(&pools_lock);
    for (int i = 0; p && p->size >= BIG && i < npools; i++)  // (its memory is somebody else's now)
        if (pools[i].storage == p->storage && pools[i].size == p->size) pools[i].size = 0;
    pthread_mutex_unlock(&pools_lock);
    free(p);
    SET_HOST(A(0), 0);
}
NVN(nvnMemoryPoolSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnMemoryPoolSetDebugLabel\n"); }
NVN(nvnMemoryPoolMap) { RET(HOST(NvnPool, A(0))->storage); }
NVN(nvnMemoryPoolGetBufferAddress) { RET(HOST(NvnPool, A(0))->storage); }  // GPU address == CPU address
NVN(nvnMemoryPoolGetSize) { RET(HOST(NvnPool, A(0))->size); }
NVN(nvnMemoryPoolGetFlags) { RET(HOST(NvnPool, A(0))->flags); }
NVN(nvnMemoryPoolFlushMappedRange) {
    NvnPool *p = HOST(NvnPool, A(0));
    backend_pool_written(p->storage + A(1), A(2));
}
NVN(nvnMemoryPoolInvalidateMappedRange) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnMemoryPoolInvalidateMappedRange\n"); }
NVN(nvnMemoryPoolMapVirtual) {
    static int n;
    if (n++ < 20) LOG("[nvn] MemoryPoolMapVirtual (not emulated): pool %llx count %llu requests %llx\n", (unsigned long long)A(0),
                      (unsigned long long)A(1), (unsigned long long)A(2));
    RET(1);
}

// ================================================================== buffers
// Builder: device@0 pool@8 offset@0x10 size@0x18. Buffer: address@0 pool@8 offset@0x10 size@0x18 id@0x20
NVN(nvnBufferBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnBufferBuilderSetDefaults) { memset(AP(0) + 8, 0, 0x18); }
NVN(nvnBufferBuilderSetStorage) {
    G(uint64_t, A(0), 8) = A(1); G(uint64_t, A(0), 0x10) = A(2); G(uint64_t, A(0), 0x18) = A(3);
}
NVN(nvnBufferBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferBuilderGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnBufferBuilderGetMemoryOffset) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnBufferBuilderGetSize) { RET(G(uint64_t, A(0), 0x18)); }
NVN(nvnBufferInitialize) {
    uint64_t pool = G(uint64_t, A(1), 8), off = G(uint64_t, A(1), 0x10);
    G(uint64_t, A(0), 0) = HOST(NvnPool, pool)->storage + off;
    G(uint64_t, A(0), 8) = pool;
    G(uint64_t, A(0), 0x10) = off;
    G(uint64_t, A(0), 0x18) = G(uint64_t, A(1), 0x18);
    G(uint64_t, A(0), 0x20) = __atomic_fetch_add(&next_debug_id, 1, __ATOMIC_RELAXED);
    RET(1);
}
NVN(nvnBufferFinalize) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnBufferFinalize\n"); }
NVN(nvnBufferSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnBufferSetDebugLabel\n"); }
NVN(nvnBufferMap) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferGetAddress) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnBufferGetMemoryOffset) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnBufferGetSize) { RET(G(uint64_t, A(0), 0x18)); }
NVN(nvnBufferGetDebugID) { RET(G(uint64_t, A(0), 0x20)); }
NVN(nvnBufferFlushMappedRange) { backend_pool_written(G(uint64_t, A(0), 0) + A(1), A(2)); }
NVN(nvnBufferInvalidateMappedRange) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnBufferInvalidateMappedRange\n"); }

// ================================================================== textures
// TextureBuilder: device@0 flags@8 target@0xC width@0x10 height@0x14 depth@0x18 levels@0x1C
//   format@0x20 samples@0x24 swizzle@0x28 dsmode@0x2C stride@0x30 pool@0x38 offset@0x40
//   packaged@0x48 layout@0x50 glname@0x58
#define TB(T, off) G(T, A(0), off)
NVN(nvnTextureBuilderSetDevice) { TB(uint64_t, 0) = A(1); }
NVN(nvnTextureBuilderSetDefaults) {
    memset(AP(0) + 8, 0, 0x58);
    TB(uint32_t, 0xC) = 1;  // 2D
    TB(uint32_t, 0x10) = TB(uint32_t, 0x14) = TB(uint32_t, 0x18) = 1;
    TB(uint32_t, 0x1C) = 1;
    TB(uint8_t, 0x28) = 2; TB(uint8_t, 0x29) = 3; TB(uint8_t, 0x2A) = 4; TB(uint8_t, 0x2B) = 5;
}
NVN(nvnTextureBuilderSetFlags) { TB(uint32_t, 8) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetTarget) { TB(uint32_t, 0xC) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetWidth) { TB(uint32_t, 0x10) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetHeight) { TB(uint32_t, 0x14) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetDepth) { TB(uint32_t, 0x18) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSize1D) { TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = 1; TB(uint32_t, 0x18) = 1; }
NVN(nvnTextureBuilderSetSize2D) { TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = (uint32_t)A(2); TB(uint32_t, 0x18) = 1; }
NVN(nvnTextureBuilderSetSize3D) {
    TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = (uint32_t)A(2); TB(uint32_t, 0x18) = (uint32_t)A(3);
}
NVN(nvnTextureBuilderSetLevels) { TB(uint32_t, 0x1C) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetFormat) { TB(uint32_t, 0x20) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSamples) { TB(uint32_t, 0x24) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSwizzle) {
    TB(uint8_t, 0x28) = (uint8_t)A(1); TB(uint8_t, 0x29) = (uint8_t)A(2);
    TB(uint8_t, 0x2A) = (uint8_t)A(3); TB(uint8_t, 0x2B) = (uint8_t)A(4);
}
NVN(nvnTextureBuilderSetDepthStencilMode) { TB(uint32_t, 0x2C) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetStride) { TB(uint64_t, 0x30) = A(1); }
NVN(nvnTextureBuilderSetStorage) { TB(uint64_t, 0x38) = A(1); TB(uint64_t, 0x40) = A(2); }
NVN(nvnTextureBuilderSetPackagedTextureData) { TB(uint64_t, 0x48) = A(1); }
NVN(nvnTextureBuilderSetPackagedTextureLayout) { TB(uint64_t, 0x50) = A(1) ? LD64(A(1)) : 0; }
NVN(nvnTextureBuilderSetGLTextureName) { TB(uint32_t, 0x58) = (uint32_t)A(1); }
NVN(nvnTextureBuilderGetDevice) { RET(TB(uint64_t, 0)); }
NVN(nvnTextureBuilderGetFlags) { RET(TB(uint32_t, 8)); }
NVN(nvnTextureBuilderGetTarget) { RET(TB(uint32_t, 0xC)); }
NVN(nvnTextureBuilderGetWidth) { RET(TB(uint32_t, 0x10)); }
NVN(nvnTextureBuilderGetHeight) { RET(TB(uint32_t, 0x14)); }
NVN(nvnTextureBuilderGetDepth) { RET(TB(uint32_t, 0x18)); }
NVN(nvnTextureBuilderGetLevels) { RET(TB(uint32_t, 0x1C)); }
NVN(nvnTextureBuilderGetFormat) { RET(TB(uint32_t, 0x20)); }
NVN(nvnTextureBuilderGetSamples) { RET(TB(uint32_t, 0x24)); }
NVN(nvnTextureBuilderGetSwizzle) {
    for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = TB(uint8_t, 0x28 + i);
}
NVN(nvnTextureBuilderGetDepthStencilMode) { RET(TB(uint32_t, 0x2C)); }
NVN(nvnTextureBuilderGetStride) { RET(TB(uint64_t, 0x30)); }
NVN(nvnTextureBuilderGetMemoryPool) { RET(TB(uint64_t, 0x38)); }
NVN(nvnTextureBuilderGetMemoryOffset) { RET(TB(uint64_t, 0x40)); }
NVN(nvnTextureBuilderGetPackagedTextureData) { RET(TB(uint64_t, 0x48)); }
NVN(nvnTextureBuilderGetPackagedTextureLayout) { RET(0); }
NVN(nvnTextureBuilderGetGLTextureName) { RET(TB(uint32_t, 0x58)); }
NVN(nvnTextureBuilderGetSparseTileLayout) { RET(0); }
NVN(nvnTextureBuilderGetZCullStorageSize) { RET(0); }
NVN(nvnTextureBuilderGetStorageClass) { RET(0); }
NVN(nvnTextureBuilderGetRawStorageClass) { RET(0); }

static bool target_is_array(uint32_t t) { return t == 3 || t == 4 || t == 6 || t == 8 || t == 9; }

static void builder_layout(uint64_t b, TexLayout *t) {
    uint32_t target = G(uint32_t, b, 0xC);
    t->fmt = nvn_format_info(G(uint32_t, b, 0x20));
    t->width = G(uint32_t, b, 0x10);
    t->height = target == 0 || target == 3 ? 1 : G(uint32_t, b, 0x14);
    if (target == 3) {  // 1D array: height is the layer count
        t->layers = G(uint32_t, b, 0x14);
    }
    t->depth = target == 2 ? G(uint32_t, b, 0x18) : 1;
    if (target_is_array(target) && target != 3) t->layers = G(uint32_t, b, 0x18);
    if (target == 8) t->layers = 6;
    if (!t->layers) t->layers = 1;
    t->levels = G(uint32_t, b, 0x1C) ? G(uint32_t, b, 0x1C) : 1;
    tegra_layout_init(t);
    // Packaged textures (BNTX) were swizzled offline with their own block height, which can differ
    // from the driver default: NVNpackagedTextureLayout's low word is log2(GOBs per block).
    uint64_t pl = G(uint64_t, b, 0x50);
    if (pl && (uint32_t)pl <= 5) t->block_height_log2 = (uint32_t)pl;
    if (pl && ENV("LARECOMP_LOG_PACKAGED")) {
        static int n;
        if (n++ < 4000) LOG("[nvn] packaged layout %016llx fmt %#x %ux%u lv %u -> default bh %u\n", (unsigned long long)pl, G(uint32_t, b, 0x20), t->width, t->height, t->levels, t->block_height_log2);
    }
}

static bool is_linear(uint64_t b) { return (G(uint32_t, b, 8) & 0x10) || G(uint32_t, b, 0xC) == 10; }

static uint64_t builder_storage_size(uint64_t b) {
    if (G(uint32_t, b, 0xC) == 10) {  // buffer texture
        return (uint64_t)G(uint32_t, b, 0x10) * nvn_format_info(G(uint32_t, b, 0x20))->bpb;
    }
    if (is_linear(b)) return G(uint64_t, b, 0x30) * G(uint32_t, b, 0x14);
    TexLayout t = {0};
    builder_layout(b, &t);
    return tegra_total_size(&t);
}
NVN(nvnTextureBuilderGetStorageSize) { RET(builder_storage_size(A(0))); }
NVN(nvnTextureBuilderGetStorageAlignment) { RET(is_linear(A(0)) ? 32 : 512); }

static NvnTexture *texture_from_builder(uint64_t b) {
    NvnTexture *t = calloc(1, sizeof *t);
    t->target = G(uint32_t, b, 0xC);
    t->flags = G(uint32_t, b, 8);
    t->width = G(uint32_t, b, 0x10);
    t->height = G(uint32_t, b, 0x14);
    t->depth = G(uint32_t, b, 0x18);
    t->levels = G(uint32_t, b, 0x1C) ? G(uint32_t, b, 0x1C) : 1;
    t->format = G(uint32_t, b, 0x20);
    t->samples = G(uint32_t, b, 0x24);
    memcpy(t->swizzle, (void *)(uintptr_t)(b + 0x28), 4);
    t->ds_mode = G(uint32_t, b, 0x2C);
    t->stride = G(uint64_t, b, 0x30);
    uint64_t pool = G(uint64_t, b, 0x38);
    t->pool = pool ? HOST(NvnPool, pool) : NULL;
    t->pool_offset = G(uint64_t, b, 0x40);
    t->addr = t->pool ? t->pool->storage + t->pool_offset : 0;
    builder_layout(b, &t->layout);
    t->debug_id = __atomic_fetch_add(&next_debug_id, 1, __ATOMIC_RELAXED);
    return t;
}

// The NvnTextures that exist (#70: an RTX 3090 crashed after 1-2 h in textures.c's live list, on a texture whose backend
// pointer was garbage - freed under the list, most likely finalized twice through two copies of the game's NVNtexture,
// which both hold our pointer). Each is in this set from nvnTextureInitialize to its destruction: 1 live, 2 finalized
// (its destruction queued on the render thread). A second finalize of the same object is ignored and logged, and
// textures.c asks here before it touches an NvnTexture it only has a pointer to.
static struct { NvnTexture *t; int state; } *tex_set;
static uint32_t tex_cap, tex_n, tex_used;  // (used: filled slots, tombstones included)
static pthread_mutex_t tex_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t tex_slot(NvnTexture *t) {  // its slot, or the empty one it would take (callers hold tex_lock)
    uint32_t h = (uint32_t)(((uintptr_t)t >> 4) * 0x9E3779B1u) & (tex_cap - 1), tomb = ~0u;
    while (tex_set[h].t) {
        if (tex_set[h].t == t && tex_set[h].state) return h;
        if (!tex_set[h].state && tomb == ~0u) tomb = h;
        h = (h + 1) & (tex_cap - 1);
    }
    return tomb != ~0u ? tomb : h;
}
static void tex_set_put(NvnTexture *t, int state) {
    pthread_mutex_lock(&tex_lock);
    if ((tex_used + 1) * 2 > tex_cap) {  // grow (and drop tombstones)
        uint32_t oc = tex_cap;
        __typeof__(tex_set) old = tex_set;
        tex_cap = oc ? (tex_n * 4 > oc ? oc * 2 : oc) : 4096;
        tex_set = calloc(tex_cap, sizeof *tex_set);
        tex_used = 0;
        for (uint32_t i = 0; i < oc; i++)
            if (old[i].t && old[i].state) { tex_set[tex_slot(old[i].t)] = old[i]; tex_used++; }
        free(old);
    }
    uint32_t h = tex_slot(t);
    if (!(tex_set[h].t == t && tex_set[h].state)) { if (!tex_set[h].t) tex_used++; tex_n++; }
    tex_set[h].t = t;
    tex_set[h].state = state;
    pthread_mutex_unlock(&tex_lock);
}
static int tex_set_get(NvnTexture *t) {
    pthread_mutex_lock(&tex_lock);
    int s = 0;
    if (tex_cap) { uint32_t h = tex_slot(t); if (tex_set[h].t == t) s = tex_set[h].state; }
    pthread_mutex_unlock(&tex_lock);
    return s;
}
static void tex_set_drop(NvnTexture *t) {
    pthread_mutex_lock(&tex_lock);
    if (tex_cap) { uint32_t h = tex_slot(t); if (tex_set[h].t == t && tex_set[h].state) { tex_set[h].state = 0; tex_n--; } }
    pthread_mutex_unlock(&tex_lock);
}
bool nvn_texture_exists(NvnTexture *t) { return t && tex_set_get(t) != 0; }
uint32_t nvn_textures_count(void) { return tex_n; }

NVN(nvnTextureInitialize) {
    NvnTexture *t = texture_from_builder(A(1));
    tex_set_put(t, 1);
    if (t->flags & 2)
        LOG("[nvn] video texture %p: %ux%u fmt %#x flags %#x target %u addr %llx stride %llu\n", t, t->width, t->height,
            t->format, t->flags, t->target, (unsigned long long)t->addr, (unsigned long long)t->stride);
    SET_HOST(A(0), t);
    RET(1);
}
static void pool_entries_forget(NvnTexture *t);
// The end of a finalized texture: its texture pool slots emptied (pool_entries_forget), the backend's copy, the host
// object. With the render thread, it runs there in queue order (rq_destroy_texture): lists queued before the
// finalize still sample it through its slots, as they did when they were translated at submit; lists queued after
// it see the slots empty, as without the render thread. (The NvnTexture stays allocated until then, so no other
// texture can take its address while a slot still names it.)
void nvn_texture_destroy(NvnTexture *t) {
    pool_entries_forget(t);
    backend_texture_destroyed(t);
    tex_set_drop(t);
    free(t);
}
NVN(nvnTextureFinalize) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    if (t && tex_set_get(t) != 1) {  // (finalized already, or never ours: its memory may be gone - not touched)
        static int nlog;
        if (nlog++ < 20) LOG("[nvn] texture %p finalized again (or not one of ours): ignored\n", (void *)t);
        t = NULL;
    }
    if (t) {
        tex_set_put(t, 2);
        if (rq_on()) rq_destroy_texture(t);  // after the queued lists that refer to it
        else { exec_lock_take(); nvn_texture_destroy(t); exec_lock_give(); }  // (not while a list on another thread reads it)
    }
    SET_HOST(A(0), 0);
}
NVN(nvnTextureSetDebugLabel) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    if (t && A(1)) strncpy(t->label, (const char *)AP(1), sizeof t->label - 1);
}
#define TEX HOST(NvnTexture, A(0))
NVN(nvnTextureGetFlags) { RET(TEX->flags); }
NVN(nvnTextureGetTarget) { RET(TEX->target); }
NVN(nvnTextureGetWidth) { RET(TEX->width); }
NVN(nvnTextureGetHeight) { RET(TEX->height); }
NVN(nvnTextureGetDepth) { RET(TEX->depth); }
NVN(nvnTextureGetLevels) { RET(TEX->levels); }
NVN(nvnTextureGetFormat) { RET(TEX->format); }
NVN(nvnTextureGetSamples) { RET(TEX->samples); }
NVN(nvnTextureGetSwizzle) { for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = TEX->swizzle[i]; }
NVN(nvnTextureGetDepthStencilMode) { RET(TEX->ds_mode); }
NVN(nvnTextureGetStride) { RET(TEX->stride); }
NVN(nvnTextureGetTextureAddress) { RET(TEX->addr); }
NVN(nvnTextureGetMemoryPool) { RET(0); }
NVN(nvnTextureGetMemoryOffset) { RET(TEX->pool_offset); }
NVN(nvnTextureGetStorageSize) { RET(tegra_total_size(&TEX->layout)); }
NVN(nvnTextureGetDebugID) { RET(TEX->debug_id); }
NVN(nvnTextureGetViewOffset) { RET(0); }
NVN(nvnTextureGetStorageClass) { RET(0); }
NVN(nvnTextureGetRawStorageClass) { RET(0); }
NVN(nvnTextureGetSparseTileLayout) { RET(0); }
NVN(nvnTextureGetZCullStorageSize) { RET(0); }
// Whether two textures are the same texture for the hardware (shape, format, swizzle, storage): NVN compares the
// objects' state, not their addresses. An engine that rebuilds a texture object keeps its texture pool slot when the
// new one compares equal; comparing addresses gave every rebuild a new slot and freed the old one, which whatever
// had taken the slot id went on sampling after the allocator handed it to another texture - in Savage Wind Recomp
// (the same runtime, Breath of the Wild) trees thrown across the sky (its commit bc8a3746, #16 / #44). Pokemon Z-A's
// stretched flags, banners and ground sheets look the same.
NVN(nvnTextureCompare) {
    const NvnTexture *a = A(0) ? HOST(NvnTexture, A(0)) : NULL, *b = A(1) ? HOST(NvnTexture, A(1)) : NULL;
    static int nlog;
    if (nlog++ < 3) LOG("[nvn] nvnTextureCompare %llx %llx\n", (unsigned long long)A(0), (unsigned long long)A(1));
    if (a == b) { RET(a || A(0) == A(1)); return; }  // (copies of one texture; or two objects never initialized)
    if (!a || !b) { RET(0); return; }
    RET(a->target == b->target && a->format == b->format && a->flags == b->flags && a->width == b->width &&
        a->height == b->height && a->depth == b->depth && a->levels == b->levels && a->samples == b->samples &&
        a->ds_mode == b->ds_mode && !memcmp(a->swizzle, b->swizzle, sizeof a->swizzle) && a->stride == b->stride &&
        a->addr == b->addr && a->pool == b->pool && a->pool_offset == b->pool_offset &&
        a->layout.layers == b->layout.layers && a->layout.block_height_log2 == b->layout.block_height_log2 &&
        a->layout.block_depth_log2 == b->layout.block_depth_log2);
}
NVN(nvnTextureFlushTexels) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnTextureFlushTexels\n"); }
NVN(nvnTextureInvalidateTexels) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnTextureInvalidateTexels\n"); }

// Texture views (our layout inside the guest struct: only our fields are written - Pokémon Legends Z-A keeps
// views in 32-byte pool slots, and clearing 0x28 bytes broke the next slot's free-list link)
#define TV(T, off) G(T, A(0), off)
NVN(nvnTextureViewSetDefaults) { memset(AP(0), 0, sizeof(NvnTextureView)); }
NVN(nvnTextureViewSetLevels) { TV(uint32_t, 0) |= 1; TV(uint16_t, 4) = (uint16_t)A(1); TV(uint16_t, 6) = (uint16_t)A(2); }
NVN(nvnTextureViewSetLayers) { TV(uint32_t, 0) |= 2; TV(uint16_t, 8) = (uint16_t)A(1); TV(uint16_t, 10) = (uint16_t)A(2); }
NVN(nvnTextureViewSetFormat) { TV(uint32_t, 0) |= 4; TV(uint32_t, 12) = (uint32_t)A(1); }
NVN(nvnTextureViewSetSwizzle) {
    NvnTextureView *v = AP(0);
    v->setmask |= 8;
    v->swizzle[0] = (uint8_t)A(1); v->swizzle[1] = (uint8_t)A(2); v->swizzle[2] = (uint8_t)A(3); v->swizzle[3] = (uint8_t)A(4);
}
NVN(nvnTextureViewSetDepthStencilMode) { NvnTextureView *v = AP(0); v->setmask |= 16; v->ds_mode = (uint32_t)A(1); }
NVN(nvnTextureViewSetTarget) { NvnTextureView *v = AP(0); v->setmask |= 32; v->target = (uint32_t)A(1); }
NVN(nvnTextureViewGetLevels) { *(int32_t *)AP(1) = TV(uint16_t, 4); *(int32_t *)AP(2) = TV(uint16_t, 6); RET(TV(uint32_t, 0) & 1); }
NVN(nvnTextureViewGetLayers) { *(int32_t *)AP(1) = TV(uint16_t, 8); *(int32_t *)AP(2) = TV(uint16_t, 10); RET(!!(TV(uint32_t, 0) & 2)); }
NVN(nvnTextureViewGetFormat) { *(uint32_t *)AP(1) = TV(uint32_t, 12); RET(!!(TV(uint32_t, 0) & 4)); }
NVN(nvnTextureViewGetSwizzle) { NvnTextureView *v = AP(0); for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = v->swizzle[i]; RET(!!(v->setmask & 8)); }
NVN(nvnTextureViewGetDepthStencilMode) { NvnTextureView *v = AP(0); *(uint32_t *)AP(1) = v->ds_mode; RET(!!(v->setmask & 16)); }
NVN(nvnTextureViewGetTarget) { NvnTextureView *v = AP(0); *(uint32_t *)AP(1) = v->target; RET(!!(v->setmask & 32)); }
NVN(nvnTextureViewCompare) { RET(memcmp(AP(0), AP(1), 0x1C) == 0); }

// Linear data into a texture's block-linear storage: a region (texels) of the view's first level; the z of an array or
// a cube is its layer. (Only whole textures were written: Lumiose Online sends its font a strip at a time, and all it
// draws with it stayed invisible, #582.)
static void texture_write(uint64_t tex, uint64_t view, uint64_t region, uint64_t data, uint64_t row, uint64_t img) {
    NvnTexture *t = tex ? HOST(NvnTexture, tex) : NULL;
    if (!t || !data || !region || !t->addr || !t->layout.fmt) return;
    const NvnTextureView *v = view ? (const NvnTextureView *)(uintptr_t)view : NULL;
    const int32_t *r = (const int32_t *)(uintptr_t)region;  // xoffset, yoffset, zoffset, width, height, depth
    const uint32_t level = v && (v->setmask & 1) ? v->base_level : 0, bw = t->layout.fmt->bw, bh = t->layout.fmt->bh;
    const uint32_t bpb = t->layout.fmt->bpb, layers = t->layout.layers ? t->layout.layers : 1;
    if (level >= t->layout.levels || r[0] < 0 || r[1] < 0 || r[2] < 0 || r[3] <= 0 || r[4] <= 0) return;
    const LevelLayout l = tegra_level(&t->layout, level);
    uint32_t at[3] = {(uint32_t)r[0] / bw, (uint32_t)r[1] / bh, (uint32_t)r[2]};
    uint32_t size[3] = {((uint32_t)r[3] + bw - 1) / bw, ((uint32_t)r[4] + bh - 1) / bh, r[5] > 0 ? (uint32_t)r[5] : 1};
    if (!row) row = (uint64_t)size[0] * bpb;
    if (!img) img = row * size[1];
    if (layers > 1 && v && (v->setmask & 2)) at[2] += v->min_layer;
    const uint32_t end[3] = {l.wb, l.hb, layers > 1 ? layers : l.d};
    for (int i = 0; i < 3; i++) {
        if (at[i] >= end[i]) return;
        if (size[i] > end[i] - at[i]) size[i] = end[i] - at[i];
    }
    const uint8_t *src = (const uint8_t *)(uintptr_t)data;
    uint8_t *dst = (uint8_t *)(uintptr_t)t->addr + l.offset;
    if ((t->flags & 0x10) || t->target == 10) {  // (linear, or a buffer: rows one after the other, no levels or layers)
        if (level || at[2]) return;
        for (uint32_t y = 0; y < size[1]; y++)
            memcpy(dst + (at[1] + y) * t->stride + (uint64_t)at[0] * bpb, src + y * row, (size_t)size[0] * bpb);
    } else if (layers > 1) {
        const uint64_t layer = tegra_layer_size(&t->layout);
        const uint32_t n = size[2], first = at[2];
        at[2] = 0, size[2] = 1;
        for (uint32_t i = 0; i < n; i++) tegra_swizzle_region(src + i * img, row, img, dst + (first + i) * layer, &l, bpb, at, size);
    } else {
        tegra_swizzle_region(src, row, img, dst, &l, bpb, at, size);
    }
    backend_pool_written(t->addr, (t->flags & 0x10) ? t->stride * t->height : tegra_total_size(&t->layout));
}
NVN(nvnTextureWriteTexels) { texture_write(A(0), A(1), A(2), A(3), 0, 0); }
NVN(nvnTextureWriteTexelsStrided) { texture_write(A(0), A(1), A(2), A(3), A(4), A(5)); }
// The CPU reading a texture (#64: Royale Z-A's profile photo stayed black - a picture the game draws and then reads back
// to keep; both were no-ops, the second one silent). The contents live in the backend's image, not in the texture's
// pool memory: read there, on the render thread after the lists queued so far (the game waits for its GPU work
// before reading), at the game's size (render-scaled targets filtered down: copy_texture_to_buffer).
typedef struct { NvnTexture *t; const void *view; int32_t region[6]; void *data; uint64_t row, img; } TexRead;
static void texture_read_run(void *p) {
    TexRead *r = p;
    backend_texture_read(r->t, r->view, r->region, r->data, r->row, r->img);
}
static void texture_read(uint64_t tex, uint64_t view, uint64_t region, uint64_t data, uint64_t row, uint64_t img, const char *fn) {
    NvnTexture *t = tex ? HOST(NvnTexture, tex) : NULL;
    if (!t || !data) return;
    TexRead r = {.t = t, .view = view ? (const void *)(uintptr_t)view : NULL, .data = (void *)(uintptr_t)data, .row = row, .img = img};
    if (region) memcpy(r.region, (const void *)(uintptr_t)region, sizeof r.region);
    static int nlog;
    if (nlog++ < 8)
        LOG("[nvn] %s: %ux%u fmt %#x (%s), region %d,%d %dx%d, strides %llu / %llu\n", fn, t->width, t->height, t->format,
            t->label[0] ? t->label : "no label", r.region[0], r.region[1], r.region[3], r.region[4], (unsigned long long)row,
            (unsigned long long)img);
    if (rq_on()) rq_call(texture_read_run, &r);
    else { exec_lock_take(); texture_read_run(&r); exec_lock_give(); }
}
NVN(nvnTextureReadTexels) { texture_read(A(0), A(1), A(2), A(3), 0, 0, "ReadTexels"); }
NVN(nvnTextureReadTexelsStrided) { texture_read(A(0), A(1), A(2), A(3), A(4), A(5), "ReadTexelsStrided"); }

// ================================================================== samplers
// SamplerBuilder: device@0 then an NvnSamplerDesc at 8
#define SD ((NvnSamplerDesc *)(AP(0) + 8))
NVN(nvnSamplerBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnSamplerBuilderSetDefaults) {
    NvnSamplerDesc *d = SD;
    memset(d, 0, sizeof *d);
    d->min_filter = 0; d->mag_filter = 0;
    d->wrap[0] = d->wrap[1] = d->wrap[2] = 1;  // REPEAT
    d->lod_min = 0; d->lod_max = 1000.0f; d->max_aniso = 1.0f;
    d->compare_func = 4;
}
NVN(nvnSamplerBuilderSetMinMagFilter) { SD->min_filter = (uint32_t)A(1); SD->mag_filter = (uint32_t)A(2); }
NVN(nvnSamplerBuilderSetWrapMode) { SD->wrap[0] = (uint32_t)A(1); SD->wrap[1] = (uint32_t)A(2); SD->wrap[2] = (uint32_t)A(3); }
NVN(nvnSamplerBuilderSetLodClamp) { SD->lod_min = AF(0); SD->lod_max = AF(1); }
NVN(nvnSamplerBuilderSetLodBias) { SD->lod_bias = AF(0); }
NVN(nvnSamplerBuilderSetCompare) { SD->compare_mode = (uint32_t)A(1); SD->compare_func = (uint32_t)A(2); }
NVN(nvnSamplerBuilderSetBorderColor) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetBorderColori) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetBorderColorui) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetMaxAnisotropy) { SD->max_aniso = AF(0); }
NVN(nvnSamplerBuilderSetReductionFilter) { SD->reduction = (uint32_t)A(1); }
NVN(nvnSamplerBuilderSetLodSnap) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnSamplerBuilderSetLodSnap\n"); }
NVN(nvnSamplerBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnSamplerBuilderGetMinMagFilter) { *(uint32_t *)AP(1) = SD->min_filter; *(uint32_t *)AP(2) = SD->mag_filter; }
NVN(nvnSamplerBuilderGetWrapMode) { for (int i = 0; i < 3; i++) *(uint32_t *)AP(1 + i) = SD->wrap[i]; }
NVN(nvnSamplerBuilderGetLodClamp) { *(float *)AP(1) = SD->lod_min; *(float *)AP(2) = SD->lod_max; }
NVN(nvnSamplerBuilderGetLodBias) { RETF(SD->lod_bias); }
NVN(nvnSamplerBuilderGetCompare) { *(uint32_t *)AP(1) = SD->compare_mode; *(uint32_t *)AP(2) = SD->compare_func; }
NVN(nvnSamplerBuilderGetBorderColor) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetBorderColori) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetBorderColorui) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetMaxAnisotropy) { RETF(SD->max_aniso); }
NVN(nvnSamplerBuilderGetReductionFilter) { RET(SD->reduction); }
NVN(nvnSamplerBuilderGetLodSnap) { RETF(0); }

NVN(nvnSamplerInitialize) {
    NvnSamplerDesc *d = malloc(sizeof *d);
    *d = *(NvnSamplerDesc *)(AP(1) + 8);
    SET_HOST(A(0), d);
    RET(1);
}
NVN(nvnSamplerFinalize) { free(HOST(NvnSamplerDesc, A(0))); SET_HOST(A(0), 0); }
NVN(nvnSamplerSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnSamplerSetDebugLabel\n"); }
#define SMP HOST(NvnSamplerDesc, A(0))
NVN(nvnSamplerGetMinMagFilter) { *(uint32_t *)AP(1) = SMP->min_filter; *(uint32_t *)AP(2) = SMP->mag_filter; }
NVN(nvnSamplerGetWrapMode) { for (int i = 0; i < 3; i++) *(uint32_t *)AP(1 + i) = SMP->wrap[i]; }
NVN(nvnSamplerGetLodClamp) { *(float *)AP(1) = SMP->lod_min; *(float *)AP(2) = SMP->lod_max; }
NVN(nvnSamplerGetLodBias) { RETF(SMP->lod_bias); }
NVN(nvnSamplerGetCompare) { *(uint32_t *)AP(1) = SMP->compare_mode; *(uint32_t *)AP(2) = SMP->compare_func; }
NVN(nvnSamplerGetBorderColor) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetBorderColori) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetBorderColorui) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetMaxAnisotropy) { RETF(SMP->max_aniso); }
NVN(nvnSamplerGetReductionFilter) { RET(SMP->reduction); }
NVN(nvnSamplerCompare) { RET(memcmp(HOST(NvnSamplerDesc, A(0)), HOST(NvnSamplerDesc, A(1)), sizeof(NvnSamplerDesc)) == 0); }
NVN(nvnSamplerGetDebugID) { RET(A(0)); }

// ================================================================== descriptor pools
NvnDescPool *g_texture_pools[64], *g_sampler_pools[64];
// Texture pool registrations (the game's threads) and the emptying of a finalized texture's slots (the render thread
// when it's on: nvn_texture_destroy) both change entries and pool_refs: this lock keeps them from crossing. (Reads by
// the translation take no lock: with the render thread on, registrations are applied by it in queue order -
// register_texture - and the emptying runs on the translating thread itself.)
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
RT_ON_RESET(desc_pools_reset) { memset(g_texture_pools, 0, sizeof g_texture_pools); memset(g_sampler_pools, 0, sizeof g_sampler_pools); }

uint32_t nvn_slot_gen = 1;  // (nvn.h)

static NvnDescPool *desc_pool_init(uint64_t guest, uint64_t pool, uint64_t off, int count, size_t entry, NvnDescPool **reg) {
    NvnDescPool *d = calloc(1, sizeof *d);
    d->addr = HOST(NvnPool, pool)->storage + off;
    d->count = count;
    d->entries = calloc(count, entry);
    SET_HOST(guest, d);
    G(uint64_t, guest, 8) = pool;
    G(uint64_t, guest, 16) = off;
    G(uint32_t, guest, 24) = (uint32_t)count;
    pthread_mutex_lock(&g_pool_lock);  // (pool_entries_forget walks the registry)
    for (int i = 0; i < 64; i++) if (!reg[i]) { reg[i] = d; break; }
    pthread_mutex_unlock(&g_pool_lock);
    nvn_slots_changed();  // (a new pool may take a freed one's address)
    return d;
}

NVN(nvnTexturePoolInitialize) {
    desc_pool_init(A(0), A(1), A(2), (int)A(3), sizeof(NvnTexEntry), g_texture_pools);
    RET(1);
}
NVN(nvnTexturePoolFinalize) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnTexturePoolFinalize\n"); }
NVN(nvnTexturePoolSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnTexturePoolSetDebugLabel\n"); }
NVN(nvnTexturePoolGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnTexturePoolGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }
NVN(nvnTexturePoolGetSize) { RET(G(uint32_t, A(0), 24)); }
// A registration takes effect in render-queue order: queued with the next item (rq_submit, a present, a texture's
// destruction...), so the lists submitted before it are translated with the slot as it was. The render thread runs
// about a frame behind the game, and Pokémon Z-A's UI registers another texture in the same slot from one frame to
// the next (a layout's texture pattern animation: the battle moves' type symbols all showed the first one, Normal's,
// whenever the translation saw the next frame's registration). LARECOMP_POOL_IMMEDIATE=1: applied at once, as before.
typedef struct { NvnDescPool *d; int id; NvnTexture *tex; bool has_view; NvnTextureView view; } PoolReg;
typedef struct { int n, cap; PoolReg r[]; } PoolRegs;
static PoolRegs *g_regs;  // (g_pool_lock) not queued yet
RT_ON_RESET(pool_regs_reset) { free(g_regs); g_regs = NULL; }

static void pool_reg_apply(const PoolReg *r) {  // (g_pool_lock held)
    NvnTexEntry *e = &((NvnTexEntry *)r->d->entries)[r->id];
    if (e->tex && e->tex->pool_refs) e->tex->pool_refs--;
    e->tex = r->tex;
    if (e->tex) e->tex->pool_refs++;
    e->dead_format = 0;
    e->has_view = r->has_view;
    if (r->has_view) e->view = r->view;
    nvn_slots_changed();
}
// rqueue.c enqueue: the registrations made so far, as one item ahead of the one being queued (NULL: none)
void *nvn_pool_regs_take(void) {
    pthread_mutex_lock(&g_pool_lock);
    PoolRegs *b = g_regs;
    g_regs = NULL;
    pthread_mutex_unlock(&g_pool_lock);
    return b;
}
void nvn_pool_regs_apply(void *arg) {  // (the render thread, in queue order)
    PoolRegs *b = arg;
    pthread_mutex_lock(&g_pool_lock);
    for (int i = 0; i < b->n; i++) pool_reg_apply(&b->r[i]);
    pthread_mutex_unlock(&g_pool_lock);
    free(b);
}

static void register_texture(Cpu *c) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id < 0 || id >= d->count) return;
    PoolReg r = {.d = d, .id = id, .tex = HOST(NvnTexture, A(2)), .has_view = A(3) != 0};
    if (r.has_view) memcpy(&r.view, AP(3), sizeof r.view);
    if (r.has_view) nvn_texture_note_view(r.tex, &r.view);
    static int immediate = -1;
    if (immediate < 0) immediate = ENV("LARECOMP_POOL_IMMEDIATE") != NULL;
    pthread_mutex_lock(&g_pool_lock);
    if (immediate || !rq_on()) pool_reg_apply(&r);
    else {
        if (!g_regs || g_regs->n == g_regs->cap) {
            int cap = g_regs ? g_regs->cap * 2 : 64;
            PoolRegs *b = realloc(g_regs, sizeof *b + sizeof b->r[0] * (size_t)cap);
            if (!b) FATAL("texture pool registrations: out of memory\n");
            if (!g_regs) b->n = 0;
            b->cap = cap;
            g_regs = b;
        }
        g_regs->r[g_regs->n++] = r;
    }
    pthread_mutex_unlock(&g_pool_lock);
    // Its data uploaded ahead of its first draw, on the render thread (textures.c backend_prefetch_texture). Not render
    // targets (NVN flags display 1, compressible 8, linear render target 0x40: the GPU fills those). The image flag (4)
    // is on nearly all of Pokémon Z-A's textures: kept - a GPU write after the upload replaces it, one before skips it.
    // (Queued after the lock: enqueue takes the registrations above with it.)
    static int prefetch = -1;
    // (F1 > Compatibility)
    if (prefetch < 0) gpu_compat_note(GPU_TEX_PREFETCH, prefetch = gpu_feature_on(GPU_TEX_PREFETCH, "LARECOMP_TEX_PREFETCH"));
    if (prefetch && r.tex && rq_on() && !(r.tex->flags & (0x1 | 0x8 | 0x40))) rq_prefetch_texture(r.tex);
}

// A finalized texture can stay registered: the game frees a room's textures on a level / room change and leaves
// their pool slots as they are until it registers something else there, and a draw can still name such a slot.
// Entries held its NvnTexture pointer, so the next texture allocated at the same address (another format) got the
// old entry's view: a BC4 / BC5 / BC1 texture viewed as RGBA8 or the reverse, a Metal assertion that stopped the
// game (about 1 in 6 long dungeon runs). Those entries are emptied (sampled as nothing, like an unregistered slot).
static void pool_entries_forget(NvnTexture *t) {
    pthread_mutex_lock(&g_pool_lock);
    if (!t->pool_refs) { pthread_mutex_unlock(&g_pool_lock); return; }
    int n = 0;
    for (int p = 0; p < 64 && t->pool_refs; p++) {
        NvnDescPool *d = g_texture_pools[p];
        if (!d) continue;
        NvnTexEntry *ents = (NvnTexEntry *)d->entries;
        for (int i = 0; i < d->count && t->pool_refs; i++)
            if (ents[i].tex == t) {
                ents[i].tex = NULL;
                ents[i].has_view = false;
                ents[i].dead_format = t->format + 1;
                t->pool_refs--;
                n++;
            }
    }
    if (n) nvn_slots_changed();
    pthread_mutex_unlock(&g_pool_lock);
    static int nlog;
    if (n && nlog++ < 8)
        LOG("[nvn] texture %ux%u fmt %#x finalized while in %d texture pool slot(s): emptied%s\n", t->width, t->height,
            t->format, n, nlog == 8 ? " (further ones not logged)" : "");
}
void nvn_dead_slot_sampled(const NvnTexEntry *e, uint32_t slot) {
    static int nlog;
    if (nlog < 8) {
        nlog++;
        LOG("[nvn] draw samples texture pool slot %u, whose texture (fmt %#x) was finalized: nothing bound%s\n", slot,
            e->dead_format - 1, nlog == 8 ? " (further ones not logged)" : "");
    }
}
NVN(nvnTexturePoolRegisterTexture) { register_texture(c); }
NVN(nvnTexturePoolRegisterImage) { register_texture(c); }

NVN(nvnSamplerPoolInitialize) {
    desc_pool_init(A(0), A(1), A(2), (int)A(3), sizeof(NvnSamplerDesc), g_sampler_pools);
    RET(1);
}
NVN(nvnSamplerPoolFinalize) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnSamplerPoolFinalize\n"); }
NVN(nvnSamplerPoolSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnSamplerPoolSetDebugLabel\n"); }
NVN(nvnSamplerPoolGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnSamplerPoolGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }
NVN(nvnSamplerPoolGetSize) { RET(G(uint32_t, A(0), 24)); }
NVN(nvnSamplerPoolRegisterSampler) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id >= 0 && id < d->count) ((NvnSamplerDesc *)d->entries)[id] = *HOST(NvnSamplerDesc, A(2));
}
NVN(nvnSamplerPoolRegisterSamplerBuilder) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id >= 0 && id < d->count) ((NvnSamplerDesc *)d->entries)[id] = *(NvnSamplerDesc *)(AP(2) + 8);
}

NvnDescPool *nvn_find_pool(NvnDescPool **reg, uint64_t guest_pool) {
    return guest_pool ? HOST(NvnDescPool, guest_pool) : NULL;
}

// ================================================================== programs
NVN(nvnProgramInitialize) { SET_HOST(A(0), calloc(1, sizeof(NvnProgram))); RET(1); }
NVN(nvnProgramFinalize) { free(HOST(NvnProgram, A(0))); SET_HOST(A(0), 0); }
NVN(nvnProgramSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnProgramSetDebugLabel\n"); }
NVN(nvnProgramSetSampleShading) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnProgramSetSampleShading\n"); }
NVN(nvnProgramSetSubroutineLinkage) { RET(1); }
static void set_shaders(Cpu *c, int stride) {
    NvnProgram *p = HOST(NvnProgram, A(0));
    int n = (int)A(1);
    const uint8_t *data = AP(2);  // NVNshaderData[n] = {u64 data (GPU addr), const void* control}
    memset(p->stages, 0, sizeof p->stages);
    p->stage_mask = 0;
    p->backend = NULL;
    for (int i = 0; i < n; i++) {
        uint64_t code = *(uint64_t *)(data + i * stride);
        const uint8_t *control = (const uint8_t *)(uintptr_t) * (uint64_t *)(data + i * stride + 8);
        // stage from the Maxwell shader program header (after the 0x30-byte NVN header)
        uint32_t sph0 = *(uint32_t *)(uintptr_t)(code + 0x30);
        uint32_t stage;
        switch ((sph0 >> 10) & 0xF) {
        case 1: stage = 0; break;  // vertex
        case 5: stage = 1; break;  // fragment
        case 4: stage = 2; break;  // geometry
        case 2: stage = 3; break;  // tess control
        case 3: stage = 4; break;  // tess eval
        default: stage = 5; break; // compute (no SPH)
        }
        if (*(uint32_t *)(uintptr_t)code != 0x12345678) stage = 5;
        p->stages[stage].stage = stage;
        p->stages[stage].code_addr = code;
        p->stages[stage].control = control;
        p->stages[stage].const_offset = *(const uint32_t *)(control + 0x700);
        p->stages[stage].const_size = *(const uint32_t *)(control + 0x6FC);
        p->stage_mask |= 1u << stage;
    }
    shader_prep_program(p);
    RET(1);
}

NVN(nvnProgramSetShaders) { set_shaders(c, 16); }    // NVNshaderData {data, control}
NVN(nvnProgramSetShadersExt) { set_shaders(c, 24); } // NVNshaderDataExt {data, control, debug hash}

// ================================================================== window
// WindowBuilder: device@0 native@8 num@0x10 textures@0x18 interval@0x20 active@0x24
NVN(nvnWindowBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnWindowBuilderSetDefaults) { memset(AP(0) + 8, 0, 0x20); G(uint32_t, A(0), 0x20) = 1; }
NVN(nvnWindowBuilderSetNativeWindow) { G(uint64_t, A(0), 8) = A(1); }
NVN(nvnWindowBuilderSetTextures) { G(uint32_t, A(0), 0x10) = (uint32_t)A(1); G(uint64_t, A(0), 0x18) = A(2); }
NVN(nvnWindowBuilderSetPresentInterval) { G(uint32_t, A(0), 0x20) = (uint32_t)A(1); }
NVN(nvnWindowBuilderSetNumActiveTextures) { G(uint32_t, A(0), 0x24) = (uint32_t)A(1); }
NVN(nvnWindowBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnWindowBuilderGetNativeWindow) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnWindowBuilderGetNumTextures) { RET(G(uint32_t, A(0), 0x10)); }
NVN(nvnWindowBuilderGetTexture) {
    int i = (int)A(1);
    RET(i < (int)G(uint32_t, A(0), 0x10) ? ((uint64_t *)(uintptr_t)G(uint64_t, A(0), 0x18))[i] : 0);
}
NVN(nvnWindowBuilderGetPresentInterval) { RET(G(uint32_t, A(0), 0x20)); }
NVN(nvnWindowBuilderGetNumActiveTextures) { RET(G(uint32_t, A(0), 0x24)); }

NVN(nvnWindowInitialize) {
    NvnWindow *w = calloc(1, sizeof *w);
    w->num = (int)G(uint32_t, A(1), 0x10);
    if (w->num > 8) w->num = 8;
    memcpy(w->textures, (void *)(uintptr_t)G(uint64_t, A(1), 0x18), w->num * 8);
    w->interval = (int)G(uint32_t, A(1), 0x20);
    w->active = G(uint32_t, A(1), 0x24) ? (int)G(uint32_t, A(1), 0x24) : w->num;
    SET_HOST(A(0), w);
    LOG("[nvn] window with %d textures\n", w->num);
    RET(1);
}
NVN(nvnWindowFinalize) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnWindowFinalize\n"); }
NVN(nvnWindowSetDebugLabel) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnWindowSetDebugLabel\n"); }
#define WIN HOST(NvnWindow, A(0))
NVN(nvnWindowGetNativeWindow) { RET(0); }
NVN(nvnWindowGetNumTextures) { RET(WIN->num); }
NVN(nvnWindowGetNumActiveTextures) { RET(WIN->active); }
NVN(nvnWindowSetNumActiveTextures) { WIN->active = (int)A(1); }
NVN(nvnWindowGetPresentInterval) { RET(WIN->interval); }
NVN(nvnWindowSetPresentInterval) {  // (the game's 60 / 30 fps mode: 1 / 2; LARECOMP_LOG_INTERVAL=1 logs each change)
    static int log = -1;
    if (log < 0) log = getenv("LARECOMP_LOG_INTERVAL") != NULL;
    if (log && WIN->interval != (int)A(1)) LOG("[nvn] present interval %d -> %d\n", WIN->interval, (int)A(1));
    WIN->interval = (int)A(1);
}
NVN(nvnWindowSetCrop) { int *cr = WIN->crop; cr[0] = (int)A(1); cr[1] = (int)A(2); cr[2] = (int)A(3); cr[3] = (int)A(4); }
NVN(nvnWindowGetCrop) { memcpy(AP(1), WIN->crop, 16); }
// The presents' fence numbers, newest last (nvnQueuePresentTexture), for the acquire's own wait below
static uint64_t pres_q[8];
static uint64_t pres_n;
// A fence number's wait: the render thread's item (translated and submitted), then its GPU work - as nvnSyncWait
static void fence_wait(uint64_t seq) {
    if (seq && rq_on()) seq = rq_wait_item(seq);
    renderer_wait_seq(seq);
}
NVN(nvnWindowAcquireTexture) {
    NvnWindow *w = WIN;
    // The console's acquire hands out a texture only once the display is done with it, and the display only after the
    // GPU finished the frame that drew it: the game is never more than a frame or two ahead of the GPU, and Z-A relies
    // on it - its culling counts into one of two halves picked by the frame's parity, and the CPU clears the half for
    // the frame after next. With the render thread and the recorder between them, the GPU could fall 2+ frames behind
    // (a slow GPU: AMD, #340 #345 #347 #210 #339 #336), the clear landed before the GPU's adds of two frames back, the
    // counts ran on over the indirect draws' parameters and the device was lost. Here the acquire waits for the GPU to
    // finish the frame presented LARECOMP_ACQUIRE_WAIT presents ago (default 1; 0: no wait). Reproduced on an RTX 4060 Ti
    // with the AMD paths forced (overlap, xfb mirror, dynamic vertex input off, 512 MB windows, compute by address):
    // 12 of 13 city replays broke within 4.5 min; 2 presents back, still 2 of 2; 1 back, 0 of 3 (45.6 fps either way,
    // and 59.6 against 59.5 at the default settings).
    static int depth = -1;
    if (depth < 0) depth = ENV("LARECOMP_ACQUIRE_WAIT") ? atoi(ENV("LARECOMP_ACQUIRE_WAIT")) : 1;
    if (depth > 0 && depth <= 8 && pres_n >= (uint64_t)depth) fence_wait(pres_q[(pres_n - (uint64_t)depth) % 8]);
    { static int n; if (!n++) LOG("[nvn] WindowAcquireTexture: waits for the GPU %d present(s) back\n", depth); }
    // The texture-available sync: on the console it signals once the GPU is done with the frame that last presented
    // this texture, which holds the game at most a couple of frames ahead of the GPU. Signalled at once, the CPU ran
    // ahead and rewrote per-frame buffers the GPU had yet to read (an indirect draw's instance count became a float:
    // 2 billion instances, device lost).
    if (A(1)) { NvnSync *s = sync_of(A(1)); s->signaled = 1; s->seq = w->next < 8 ? w->present_seq[w->next] : 0; }
    *(int32_t *)AP(2) = w->next;
    w->next = (w->next + 1) % (w->active ? w->active : 1);
    RET(0);  // NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS
}
NVN(nvnQueueAcquireTexture) {
    NvnWindow *w = HOST(NvnWindow, A(1));
    { static int n; if (!n++) LOG("[nvn] QueueAcquireTexture used\n"); }
    *(int32_t *)AP(2) = w->next;
    w->next = (w->next + 1) % (w->active ? w->active : 1);
    RET(0);
}
// F1 > Background limit: without the window's focus (minimised too) a frame every 1/30 or 1/5 s, waited for here as every
// other pacing. The game's clock sees longer frames, as on a slow PC, and never steps more than 1/30 s at once (framepace.c
// rate_step), so at 5 fps it runs at a sixth of its speed. What judges the PC by its frames asks background_fps first. The
// wait ends as soon as the focus is back.
// Not chosen in F1: 30 on 2.0.2, the version this was tried with, and none on older ones.
// LARECOMP_BACKGROUND_TEST=<s>: counts as in the background for <s> seconds, then not for as long, and so on
static int background_test;
static bool background_hidden;
static void background_init(void) {
    background_hidden = ENV("LARECOMP_HIDDEN") || ENV("LARECOMP_REPLAY");
    if (ENV("LARECOMP_BACKGROUND_TEST")) background_test = atoi(ENV("LARECOMP_BACKGROUND_TEST"));
}
int background_fps(void) {
    extern bool g_za_any_rate;
    const int fps = g_settings.background_fps >= 0 ? g_settings.background_fps : g_za_any_rate ? 30 : 0;
    if (!fps || g_game_is_la) return 0;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, background_init);
    extern bool ui_window_focused(void);
    return (background_test > 0 ? plat_now_ns() / 1000000000ull / (uint64_t)background_test % 2 : !background_hidden && !ui_window_focused()) ? fps : 0;
}
static bool background_wait(void) {  // (true: it is limited)
    static _Atomic uint64_t last;
    static _Atomic bool was;
    const int fps = background_fps();
    if (atomic_exchange(&was, fps != 0) != (fps != 0))
        LOG("[pace] %s\n", fps ? "in the background: limited" : "in front again");
    if (fps) {
        const uint64_t end = last + 1000000000ull / (uint64_t)fps;
        for (uint64_t now; (now = plat_now_ns()) < end && background_fps();) plat_sleep_until_ns(end - now > 20000000 ? now + 20000000 : end);
    }
    last = plat_now_ns();
    return fps != 0;
}

// The console presents once per `interval` vsyncs of its 60 Hz display (Pokémon Z-A: 2, 30 fps) and the game steps its
// world a fixed amount per frame, so presenting at the host's pace (mailbox, a 75 / 144 Hz monitor) sped it up.
// LARECOMP_PRESENT_INTERVAL=<n> overrides the game's interval (0: no pacing).
typedef struct { uint64_t at, most; } Turn;  // (at 0: none; most: below)
static int forced_interval(void) {  // turn_lock
    static int forced = -2;
    if (forced == -2) forced = ENV("LARECOMP_PRESENT_INTERVAL") ? atoi(ENV("LARECOMP_PRESENT_INTERVAL")) : -1;
    return forced;
}
static Turn present_turn(int interval, bool again) {  // the next frame's turn, taken once a frame (turn_lock). again: don't catch up
    static uint64_t next;
    int forced = forced_interval();
    if (forced >= 0) interval = forced;
    extern bool g_za_mode_dyn, g_za_mode_dyn_interval;  // (framepace.c: the game's 30 fps mode on frames that are behind -
    if (g_za_mode_dyn && !g_za_mode_dyn_interval && forced < 0 && interval > 1) interval = 1;  // paced as 60 unless =2)
    static int logged = -12345;
    if (interval != logged && !g_za_mode_dyn_interval) { logged = interval; LOG("[nvn] present interval %d\n", interval); }
    extern int g_out_present_interval;  // (output_scale.c: dynamic resolution's frame budget)
    g_out_present_interval = interval;
    extern int za_fps_target(void);  // (framepace.c)
    extern bool za_uncapped(void);
    extern uint64_t za_pace_turn(bool again, bool *even);
    extern double g_out_frame_vsyncs;
    int target = za_fps_target();
    extern uint64_t za_frame_period(void);
    extern volatile uint32_t g_display_any_mhz __attribute__((weak));  // (vulkan/device.c)
    // (dynamic resolution's target: the limit, with frame generation the lower one; uncapped the display's rate)
    double ms = target ? za_frame_period() / 1e6 : 0;
    if (target && za_uncapped()) ms = fmax(ms, &g_display_any_mhz && g_display_any_mhz > 1000 ? 1e6 / g_display_any_mhz : 1000 / 60.0);
    g_out_frame_vsyncs = ms * 60 / 1000;
    if (forced < 0 && target) {  // (fps_target: one present an update, its own pacing)
        bool even;
        next = 0;
        uint64_t at = za_pace_turn(again, &even);
        return (Turn){at, even ? 2 * za_frame_period() : 0};
    }
    if (interval <= 0) return (Turn){0};
    if (interval > 4) interval = 1;  // (not a sane interval: the console's default)
    uint64_t period = 16666667ull * (uint64_t)interval, now = plat_now_ns();
    bool even = next > now && next - now <= period;  // a background wait may be shorter than the game's interval
    if (!even) next = now;  // (first frame, or more than a period late: no catching up)
    next += period;
    return (Turn){next - period, even ? 2 * period : 0};
}

// The limit's wait. In the present alone, the next frame is made meanwhile and then waits for a turn of its own: at 60 fps
// a frame showed what was read from the controller two frames, 33 ms, before. So a frame waits for its turn where it starts,
// before the game reads the controller (framepace.c rt_za_frame_dt), and is shown `turn_lead` later: as long as the latest
// frames took until our render thread was done with them, so that they are shown as evenly as they start. That grows at once
// with a slower frame and shrinks slowly; at two periods (Turn.most) it is the old wait. There is none below the limit, where
// frames come as they can, nor with NVIDIA Reflex or AMD Anti-Lag 2 on, which show each as soon as it is done.
// The game's tick comes within 0.1 ms of the submission of the frame before, on either side of it, so up to two frames have
// a turn that isn't used yet. They are used in the order they were taken in: every present has the next one, whichever frame
// it shows. A present no frame start led to (a movie's) takes its own.
// Only on 2.0.2, the version it was tried with: on older ones the wait stays in the present, but for those two.
//   LARECOMP_PACE_START=0: the wait in the present alone, as before (with those two on, at the start all the same); =1: any version
static pthread_mutex_t turn_lock = PTHREAD_MUTEX_INITIALIZER;
static Turn turns[2], turn;         // (turn_lock) of the frames that started, and of the one whose lists are being submitted
static int nturns;
static bool resume_turn;  // the last background frame may still need a submission
static _Atomic uint64_t turn_lead;
static Turn turn_due[16];           // by present: handed to our render thread with it
static _Atomic int pace_interval = 1;
static bool shown_at_once(void) {
#ifndef __APPLE__
    extern bool vk_rfx_on(void), vk_alag_on(void);
    return vk_rfx_on() || vk_alag_on();
#else
    return false;
#endif
}
void present_pace_start(void) {  // (the game's frame thread, at its clock. A load's ticks, many for a present, don't wait)
    extern bool g_za_any_rate;
    static int set = -2;
    if (set == -2) set = ENV("LARECOMP_PACE_START") ? atoi(ENV("LARECOMP_PACE_START")) != 0 : -1;
    if (!(set >= 0 ? set : g_za_any_rate) && !shown_at_once()) return;
    // Only the presenter throttles background frames, including movies and loads.
    if (background_fps()) return;
    pthread_mutex_lock(&turn_lock);
    if (resume_turn) {
        Turn previous = present_turn(pace_interval, false);
        if (previous.at) turns[nturns++] = previous;
        resume_turn = false;
    }
    Turn t = nturns < 2 ? present_turn(pace_interval, false) : (Turn){0};
    if (t.at) turns[nturns++] = t;
    pthread_mutex_unlock(&turn_lock);
    if (t.at) {
        extern uint64_t g_limit_wait_ns;  // (limited.c: the frame limit's waits, here at the frame's start)
        uint64_t t0 = plat_now_ns();
        plat_sleep_until_ns(t.at);
        __atomic_fetch_add(&g_limit_wait_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
    }
}
static void present_pace_submit(void) {  // (the game's render thread from here on)
    static bool started;  // (the frame before had its turn at its start: then this one's comes before the next start's)
    pthread_mutex_lock(&turn_lock);
    if (!turn.at) {
        if (nturns == 2 && plat_now_ns() > turns[0].at + 100000000) turns[0] = turns[1], nturns = 1;  // (a load's)
        if (nturns) turn = turns[0], turns[0] = turns[1], nturns--, started = true;
        else if (!background_fps() && (started || resume_turn)) {
            turn = present_turn(pace_interval, false);
            resume_turn = false;
            started = false;
        }
    }
    pthread_mutex_unlock(&turn_lock);
}
// Our render thread is done with a frame's lists, at `done`
void present_pace_done(uint64_t frame, uint64_t done) {
    Turn t = turn_due[frame % 16];
    turn_due[frame % 16].at = 0;
    if (!t.at || done > t.at + 100000000) return;  // (no turn, a load)
    uint64_t need = done > t.at ? done - t.at + 500000 : 0, lead = turn_lead;
    if (!t.most || need > lead) lead = need;  // (below the limit it was shown at once: back at it, they go on from there)
    else lead -= (lead - need) / 256;
    turn_lead = t.most && lead > t.most ? t.most : lead;
}
static void present_pace_wait(int interval, uint64_t frame) {
    bool back = background_wait();
    pthread_mutex_lock(&turn_lock);
    if (back && background_fps()) nturns = 0, resume_turn = true;
    Turn t = turn;
    turn.at = 0;
    bool started = t.at != 0 && !back;
    if (!started) t = present_turn(interval, back);
    pthread_mutex_unlock(&turn_lock);
    if (shown_at_once()) t.most = 0;
    uint64_t lead = turn_lead;
    turn_due[frame % 16] = started ? t : (Turn){0};
    if (!rq_on()) present_pace_done(frame, plat_now_ns());
    plat_sleep_until_ns(t.at + (lead < t.most ? lead : t.most));
}
static void present_pace(int interval, uint64_t frame) {  // (with the limit's waits counted: limited.c, the FPS counter's bottleneck)
    extern uint64_t g_limit_wait_ns;
    uint64_t t0 = plat_now_ns();
    present_pace_wait(interval, frame);
    __atomic_fetch_add(&g_limit_wait_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
}

NVN(nvnQueuePresentTexture) {
    extern void hooks_poll(void);  // (hle/codehooks_rt.c: what a code mod wrote into the game's code since)
    if (g_nmodules > 2) hooks_poll();
    NvnWindow *w = HOST(NvnWindow, A(1));
    int i = (int)A(2);
    if (i >= 0 && i < w->num) {
        {   // [present] the size of what the game presents and its crop, logged when either changes
            static int lw, lh, lc[4];
            NvnTexture *pt = HOST(NvnTexture, w->textures[i]);
            if (pt && (lw != (int)pt->width || lh != (int)pt->height || memcmp(lc, w->crop, sizeof lc))) {
                lw = (int)pt->width, lh = (int)pt->height, memcpy(lc, w->crop, sizeof lc);
                LOG("[present] window texture %dx%d, crop %d,%d %dx%d, interval %d\n", lw, lh, lc[0], lc[1], lc[2], lc[3], (int)w->interval);
            }
            memcpy(g_present_crop, w->crop, sizeof g_present_crop);
            if (pt) memcpy(pt->crop, w->crop, sizeof pt->crop);  // (the render thread may still show the one before)
        }
        pace_interval = w->interval;
        extern uint64_t renderer_present_count(void);
        present_pace(w->interval, renderer_present_count());
        backend_present(HOST(NvnTexture, w->textures[i]));
        // (the fence number of this present: with the render thread an item number, as nvnQueueFenceSync's - the
        // backend's submission number here was read as an item long done, and the texture-available sync never held
        // the game back)
        uint64_t q = rq_on() ? rq_fence_seq() : renderer_fence_seq();
        if (i < 8) w->present_seq[i] = q;
        pres_q[pres_n++ % 8] = q;
    }
}

// ================================================================== small state objects
// BlendState (8): target, srcC, dstC, srcA, dstA, eqC, eqA, advanced
NVN(nvnBlendStateSetDefaults) {
    uint8_t *b = AP(0);
    b[0] = 0; b[1] = 2; b[2] = 1; b[3] = 2; b[4] = 1; b[5] = 1; b[6] = 1; b[7] = 0;
}
NVN(nvnBlendStateSetBlendTarget) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnBlendStateSetBlendFunc) {
    uint8_t *b = AP(0);
    b[1] = (uint8_t)A(1); b[2] = (uint8_t)A(2); b[3] = (uint8_t)A(3); b[4] = (uint8_t)A(4);
}
NVN(nvnBlendStateSetBlendEquation) { G(uint8_t, A(0), 5) = (uint8_t)A(1); G(uint8_t, A(0), 6) = (uint8_t)A(2); }
NVN(nvnBlendStateSetAdvancedMode) { G(uint8_t, A(0), 7) = (uint8_t)A(1); }
NVN(nvnBlendStateSetAdvancedOverlap) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnBlendStateSetAdvancedOverlap\n"); }
NVN(nvnBlendStateSetAdvancedPremultipliedSrc) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnBlendStateSetAdvancedPremultipliedSrc\n"); }
NVN(nvnBlendStateSetAdvancedNormalizedDst) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnBlendStateSetAdvancedNormalizedDst\n"); }
NVN(nvnBlendStateGetBlendTarget) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnBlendStateGetBlendFunc) {
    uint8_t *b = AP(0);
    for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = b[1 + i];
}
NVN(nvnBlendStateGetBlendEquation) { *(uint32_t *)AP(1) = G(uint8_t, A(0), 5); *(uint32_t *)AP(2) = G(uint8_t, A(0), 6); }
NVN(nvnBlendStateGetAdvancedMode) { RET(G(uint8_t, A(0), 7)); }
NVN(nvnBlendStateGetAdvancedOverlap) { RET(0); }
NVN(nvnBlendStateGetAdvancedPremultipliedSrc) { RET(1); }
NVN(nvnBlendStateGetAdvancedNormalizedDst) { RET(1); }

// ChannelMaskState (4): 4 bits per target
NVN(nvnChannelMaskStateSetDefaults) { G(uint32_t, A(0), 0) = 0xFFFFFFFF; }
NVN(nvnChannelMaskStateSetChannelMask) {
    int t = (int)A(1);
    uint32_t m = (A(2) ? 1 : 0) | (A(3) ? 2 : 0) | (A(4) ? 4 : 0) | (A(5) ? 8 : 0);
    G(uint32_t, A(0), 0) = (G(uint32_t, A(0), 0) & ~(0xFu << (t * 4))) | (m << (t * 4));
}
NVN(nvnChannelMaskStateGetChannelMask) {
    uint32_t m = G(uint32_t, A(0), 0) >> ((int)A(1) * 4);
    for (int i = 0; i < 4; i++) *(uint8_t *)AP(2 + i) = (m >> i) & 1;
}

// ColorState (4): blend enable mask, logic op, alpha test
NVN(nvnColorStateSetDefaults) { G(uint8_t, A(0), 0) = 0; G(uint8_t, A(0), 1) = 3; G(uint8_t, A(0), 2) = 8; }
NVN(nvnColorStateSetBlendEnable) {
    uint8_t m = G(uint8_t, A(0), 0), bit = (uint8_t)(1u << A(1));
    G(uint8_t, A(0), 0) = A(2) ? (m | bit) : (m & ~bit);
}
NVN(nvnColorStateSetLogicOp) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnColorStateSetAlphaTest) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnColorStateGetBlendEnable) { RET((G(uint8_t, A(0), 0) >> A(1)) & 1); }
NVN(nvnColorStateGetLogicOp) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnColorStateGetAlphaTest) { RET(G(uint8_t, A(0), 2)); }

// DepthStencilState (8): [0]=depthTest [1]=depthWrite [2]=depthFunc [3]=stencilTest
//   [4]=front func|back func<<4 [5..7]=ops (front fail,zfail,zpass / back) in 4-bit fields
NVN(nvnDepthStencilStateSetDefaults) {
    uint8_t *d = AP(0);
    d[0] = 0; d[1] = 1; d[2] = 2; d[3] = 0; d[4] = 0x88;
    d[5] = 0x11; d[6] = 0x11; d[7] = 0x11;
}
NVN(nvnDepthStencilStateSetDepthTestEnable) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetDepthWriteEnable) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetDepthFunc) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetStencilTestEnable) { G(uint8_t, A(0), 3) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetStencilFunc) {
    uint8_t *d = AP(0);
    int face = (int)A(1);  // 1 front, 2 back, 3 both
    if (face & 1) d[4] = (d[4] & 0xF0) | (A(2) & 0xF);
    if (face & 2) d[4] = (d[4] & 0x0F) | (uint8_t)((A(2) & 0xF) << 4);
}
NVN(nvnDepthStencilStateSetStencilOp) {
    uint8_t *d = AP(0);
    int face = (int)A(1);
    uint32_t ops = (uint32_t)((A(2) & 0xF) | (A(3) & 0xF) << 4 | (A(4) & 0xF) << 8);
    uint32_t packed = d[5] | d[6] << 8 | d[7] << 16;
    if (face & 1) packed = (packed & ~0xFFFu) | ops;
    if (face & 2) packed = (packed & 0xFFF) | ops << 12;
    d[5] = (uint8_t)packed; d[6] = (uint8_t)(packed >> 8); d[7] = (uint8_t)(packed >> 16);
}
NVN(nvnDepthStencilStateGetDepthTestEnable) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnDepthStencilStateGetDepthWriteEnable) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnDepthStencilStateGetDepthFunc) { RET(G(uint8_t, A(0), 2)); }
NVN(nvnDepthStencilStateGetStencilTestEnable) { RET(G(uint8_t, A(0), 3)); }
NVN(nvnDepthStencilStateGetStencilFunc) { RET((A(1) & 2) ? G(uint8_t, A(0), 4) >> 4 : G(uint8_t, A(0), 4) & 0xF); }
NVN(nvnDepthStencilStateGetStencilOp) {
    uint8_t *d = AP(0);
    uint32_t packed = d[5] | d[6] << 8 | d[7] << 16;
    if (A(1) & 2) packed >>= 12;
    for (int i = 0; i < 3; i++) *(uint32_t *)AP(2 + i) = (packed >> (4 * i)) & 0xF;
}

// MultisampleState (0x18): enable@0 samples@4 raster@8 a2c@0xC a2cdither@0xD cov2color@0xE output@0xF
NVN(nvnMultisampleStateSetDefaults) { memset(AP(0), 0, 0x18); G(uint8_t, A(0), 0) = 1; G(uint8_t, A(0), 0xD) = 1; }
NVN(nvnMultisampleStateSetMultisampleEnable) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetSamples) { G(uint32_t, A(0), 4) = (uint32_t)A(1); }
NVN(nvnMultisampleStateSetRasterSamples) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnMultisampleStateSetAlphaToCoverageEnable) { G(uint8_t, A(0), 0xC) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetAlphaToCoverageDither) { G(uint8_t, A(0), 0xD) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageToColorEnable) { G(uint8_t, A(0), 0xE) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageToColorOutput) { G(uint8_t, A(0), 0xF) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageModulationMode) { G(uint8_t, A(0), 0x10) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetSampleLocations) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnMultisampleStateSetSampleLocations\n"); }
NVN(nvnMultisampleStateSetSampleLocationsEnable) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnMultisampleStateSetSampleLocationsEnable\n"); }
NVN(nvnMultisampleStateSetSampleLocationsGridEnable) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnMultisampleStateSetSampleLocationsGridEnable\n"); }
NVN(nvnMultisampleStateGetMultisampleEnable) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnMultisampleStateGetSamples) { RET(G(uint32_t, A(0), 4)); }
NVN(nvnMultisampleStateGetRasterSamples) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnMultisampleStateGetAlphaToCoverageEnable) { RET(G(uint8_t, A(0), 0xC)); }
NVN(nvnMultisampleStateGetAlphaToCoverageDither) { RET(G(uint8_t, A(0), 0xD)); }
NVN(nvnMultisampleStateGetCoverageToColorEnable) { RET(G(uint8_t, A(0), 0xE)); }
NVN(nvnMultisampleStateGetCoverageToColorOutput) { RET(G(uint8_t, A(0), 0xF)); }
NVN(nvnMultisampleStateGetCoverageModulationMode) { RET(G(uint8_t, A(0), 0x10)); }
NVN(nvnMultisampleStateGetSampleLocationsEnable) { RET(0); }
NVN(nvnMultisampleStateGetSampleLocationsGrid) { (void)c; static int seen_; if (!seen_++ && ENV("LARECOMP_LOG_NOOP")) LOG("[nvn] no-op called: nvnMultisampleStateGetSampleLocationsGrid\n"); }
NVN(nvnMultisampleStateGetSampleLocationsGridEnable) { RET(0); }

// PolygonState (4): cull, front face, polygon mode, offset enables
NVN(nvnPolygonStateSetDefaults) { uint8_t *p = AP(0); p[0] = 0; p[1] = 1; p[2] = 2; p[3] = 0; }
NVN(nvnPolygonStateSetCullFace) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetFrontFace) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetPolygonMode) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetPolygonOffsetEnables) { G(uint8_t, A(0), 3) = (uint8_t)A(1); }
NVN(nvnPolygonStateGetCullFace) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnPolygonStateGetFrontFace) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnPolygonStateGetPolygonMode) { RET(G(uint8_t, A(0), 2)); }
NVN(nvnPolygonStateGetPolygonOffsetEnables) { RET(G(uint8_t, A(0), 3)); }

// VertexAttribState (4): format bits 0-7, stream bits 8-12, relative offset bits 13-31
NVN(nvnVertexAttribStateSetDefaults) { G(uint32_t, A(0), 0) = 0; }
NVN(nvnVertexAttribStateSetFormat) {
    uint32_t v = G(uint32_t, A(0), 0);
    G(uint32_t, A(0), 0) = (v & 0x1F00) | (uint32_t)(A(1) & 0xFF) | (uint32_t)(A(2) << 13);
}
NVN(nvnVertexAttribStateSetStreamIndex) {
    G(uint32_t, A(0), 0) = (G(uint32_t, A(0), 0) & ~0x1F00u) | (uint32_t)((A(1) & 0x1F) << 8);
}
NVN(nvnVertexAttribStateGetFormat) {
    uint32_t v = G(uint32_t, A(0), 0);
    *(uint32_t *)AP(1) = v & 0xFF;
    *(int64_t *)AP(2) = v >> 13;
}
NVN(nvnVertexAttribStateGetStreamIndex) { RET((G(uint32_t, A(0), 0) >> 8) & 0x1F); }

// VertexStreamState (8): stride u32, divisor u32
NVN(nvnVertexStreamStateSetDefaults) { G(uint64_t, A(0), 0) = 0; }
NVN(nvnVertexStreamStateSetStride) { G(uint32_t, A(0), 0) = (uint32_t)A(1); }
NVN(nvnVertexStreamStateSetDivisor) { G(uint32_t, A(0), 4) = (uint32_t)A(1); }
NVN(nvnVertexStreamStateGetStride) { RET(G(uint32_t, A(0), 0)); }
NVN(nvnVertexStreamStateGetDivisor) { RET(G(uint32_t, A(0), 4)); }
