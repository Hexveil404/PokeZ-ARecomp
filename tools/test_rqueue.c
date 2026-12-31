// The render queue (runtime/nvn/rqueue.c): what the game wrote for an item has to be copied (rq_submit_hook) before the
// render thread can take the item. Build + run: tools/test_rqueue.py. No game files, no window.
#include "nvn/rqueue.c"

#include <stdarg.h>
#include <stdio.h>

// ---- what rqueue.c needs of the others
__thread uint64_t g_blocked_ns;
#ifdef _WIN32
#include <windows.h>
static void nap_us(unsigned us) { Sleep((us + 999) / 1000); }
uint64_t plat_now_ns(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart); }
#else
static void nap_us(unsigned us) { usleep(us); }
uint64_t plat_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
#endif
uint64_t plat_thread_cpu_ns(void) { return 0; }
void plat_thread_guest(int prio) { (void)prio; }
#ifdef _WIN32
void (plat_thread_perf_core)(int role) { (void)role; }
#endif
volatile int g_rt_unwind;
uint64_t kernel_current_thread_id(void) { return 1; }
void kernel_hang_hooks(bool (*check)(uint64_t, char *, size_t), void (*state)(const char *)) { (void)check, (void)state; }
uint64_t renderer_present_count(void) { return 0; }
uint64_t renderer_issued_seq(void) { return 0; }
uint64_t renderer_submit_seq(void) { return 0; }
void renderer_flush(void) {}
void nvn_texture_destroy(NvnTexture *t) { (void)t; }
void backend_upload_now(NvnTexture *t, int kind, void *data, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    (void)t, (void)kind, (void)data, (void)w, (void)h, (void)stride, (void)uv_off;
}
void backend_prefetch_texture(NvnTexture *t) { (void)t; }
void *backend_pool_push(void) { return NULL; }
void backend_pool_pop(void *p) { (void)p; }

// ---- the game's words, their copy per item, and what the render thread finds
enum { ROUNDS = 240, WORDS = 1024 * 5 };
static uint32_t guest[WORDS];                      // the game writes the round's number into them
static struct { uint64_t q; uint32_t round; } copy[RQ_CAP * 4];  // (the copy made for item q)
static _Atomic uint64_t hooks, late, wrong, runs, presents, registrations;
static uint32_t nap;                               // us the hook takes before its copy is there
static uint64_t fence_value;
static pthread_t game;
static bool hook_elsewhere;

static void on_submit(uint64_t q) {
    if (!pthread_equal(pthread_self(), game)) hook_elsewhere = true;
    if (nap) nap_us(nap);
    copy[q % (RQ_CAP * 4)].round = guest[WORDS - 1];
    __atomic_store_n(&copy[q % (RQ_CAP * 4)].q, q, __ATOMIC_RELEASE);
    atomic_fetch_add(&hooks, 1);
}
static void item_runs(uint32_t round) {
    uint64_t q = rq_current_item();
    atomic_fetch_add(&runs, 1);
    if (__atomic_load_n(&copy[q % (RQ_CAP * 4)].q, __ATOMIC_ACQUIRE) != q) atomic_fetch_add(&late, 1);
    else if (copy[q % (RQ_CAP * 4)].round != round) atomic_fetch_add(&wrong, 1);
}

// A list: a fence (its number has to be the item's) with the round in x[2], then the end
static _Alignas(8) uint8_t lists[ROUNDS][3][2 * sizeof(CmdRec)];
void backend_execute(uint64_t handle) { item_runs((uint32_t)((const CmdRec *)(uintptr_t)handle)->x[2]); }
void backend_execute_batch(const uint64_t *handles, int n) { (void)n; backend_execute(handles[0]); }
void backend_present_now(NvnTexture *t, uint64_t frame) { (void)t, (void)frame; atomic_fetch_add(&presents, 1); }
void present_pace_done(uint64_t frame, uint64_t done) { (void)frame, (void)done; }  // (objects.c: called once the input delay change is in)
void nvn_sync_set_seq(uint64_t guest_sync, uint64_t seq) { (void)guest_sync; fence_value = seq; }
static bool regs_wait;
void *nvn_pool_regs_take(void) { bool r = regs_wait; regs_wait = false; return r ? &regs_wait : NULL; }
void nvn_pool_regs_apply(void *arg) { (void)arg; atomic_fetch_add(&registrations, 1); }

static int failed;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); failed += !ok; }

int main(void) {
    game = pthread_self();
    rq_submit_hook = on_submit;
    if (!rq_on()) { printf("FAIL no render thread\n"); return 1; }  // (starts it)
    static NvnTexture tex;
    bool numbers = true, fences = true;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        for (int w = 0; w < WORDS; w++) guest[w] = i;
        nap = i % 4 == 1 ? 1000 : 0;  // (a render thread that is waiting takes the item long before the copy is there, if it can)
        if (i % 8 >= 6) rq_drain();   // (and it is waiting)
        regs_wait = i % 3 == 0;       // (texture registrations queue an item of their own first)
        uint64_t h[3];
        for (int k = 0; k < 3; k++) {
            CmdRec *r = (CmdRec *)lists[i][k];
            r[0].op = CMD_FENCE_SYNC, r[0].size = sizeof *r, r[0].x[1] = 1, r[0].x[2] = i;
            r[1].op = CMD_END, r[1].size = sizeof *r;
            h[k] = (uint64_t)(uintptr_t)r;
        }
        uint64_t q = i % 2 ? rq_submit(h[0]) : rq_submit_lists(h, 3);
        if (copy[q % (RQ_CAP * 4)].q != q || copy[q % (RQ_CAP * 4)].round != i) numbers = false;
        if (fence_value != q) fences = false;
        if (i % 5 == 0) rq_present(&tex, i, true);
    }
    rq_drain();
    printf("%llu items of lists, %llu without their copy, %llu with another item's\n", (unsigned long long)runs,
           (unsigned long long)late, (unsigned long long)wrong);
    check(runs == ROUNDS, "every item ran");
    check(late == 0, "the render thread never takes an item before the game's words are copied for it");
    check(wrong == 0, "each item has its own copy");
    check(numbers, "the copy is there, under the item's number, when the submission returns");
    check(fences, "a list's fence has the item's number");
    check(hooks == ROUNDS && presents == ROUNDS / 5 && registrations == ROUNDS / 3, "only items of lists are copied for");
    check(!hook_elsewhere, "the copy is made on the game's thread");
    fflush(stdout);
    _Exit(failed != 0);
}
