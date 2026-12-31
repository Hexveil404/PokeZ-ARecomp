// Exercise the real Horizon condition-variable implementation. In particular,
// the SDK reacquires its mutex after timeout, but not after a successful signal.
#ifdef __linux__
#define _GNU_SOURCE  // (before any header: kernel.c's adaptive g_klock)
#endif
#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/kernel.c"
#undef NDEBUG
#include <assert.h>

// Unused platform/IPC entry points from the included kernel translation unit.
// Abort if a test accidentally leaves the synchronization code under test.
Module g_modules[6];
int g_nmodules;
Module g_rtld;
void hooks_unmap(uint64_t dst, void (*remove)(uint64_t)) { (void)dst, (void)remove; abort(); }  // (code mods: svcUnmapProcessMemory)
uint32_t vi_vsync_handle(void) { abort(); }
void rt_fatal_trace(void) { abort(); }
void rt_host_fpcr(const Cpu *c) { (void)c; abort(); }
int plat_cpu_count(void) { return 8; }
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_stopped_at(uint64_t guest_pc) { (void)guest_pc; abort(); }
void plat_thread_guest(int prio) { (void)prio; abort(); }
void plat_commit(uint64_t addr, uint64_t size) { abort(); }
const char *plat_symbol(uint64_t pc, uint64_t *offset) { abort(); }
void plat_print_backtrace(void) { abort(); }
// (ZA Recomp's kernel.c: the audio threads in a hang dump, guest memory reset on reboot, HLE allocations - unused here)
void audio_wait_dump(void) {}
void fs_log_origins(const char *prefix, const uint64_t *x, uint64_t sp) { (void)prefix, (void)x, (void)sp; }  // (#359)
bool plat_reset_guest(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; abort(); }
void *hle_alloc(uint64_t size) { (void)size; abort(); }
void crash_handler_install(void) { abort(); }
void guest_call(Cpu *c, uint64_t addr) { abort(); }
int ipc_handle_request(Cpu *c, uint32_t handle) { abort(); }
uint32_t ipc_connect_named_port(const char *name) { abort(); }
const char *hle_name_at(uint64_t pc) { (void)pc; return NULL; }

uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static uint32_t mutex_word, condition_word;
static KThread waiter;
static int contended;
static int waiting(void) {  // (g_klock, or nobody else running) every blocked thread, in all the buckets
    int n = 0;
    for (int i = 0; i < WAIT_BUCKETS; i++)
        for (KThread *t = waiters[i]; t; t = t->wnext) n++;
    return n;
}
static void *signal_waiter(void *unused) {
    (void)unused;
    // Wait until the real waiter has atomically released its mutex and joined
    // the condition queue; do not depend on a scheduling delay in the test.
    for (;;) {
        pthread_mutex_lock(&g_klock);
        bool ready = waiting() == 1 && waiter.wait_kind == WAIT_CONDVAR;
        if (ready && contended) mutex_word = 0x222;
        pthread_mutex_unlock(&g_klock);
        if (ready) break;
        sched_yield();
    }
    svc_signal_process_wide_key((uint64_t)&condition_word, 1);
    if (contended) {
        pthread_mutex_lock(&g_klock);
        assert(waiter.wait_kind == WAIT_MUTEX);
        mutex_release((uint64_t)&mutex_word);
        pthread_mutex_unlock(&g_klock);
    }
    return NULL;
}

// The address arbiter's read-modify-writes race user space's own updates of the word (exclusive load / store, no
// kernel lock); this thread is that user space.
static uint32_t arbiter_word;
static volatile int arbiter_stop;
static unsigned long arbiter_adds;
static void *arbiter_adder(void *unused) {
    (void)unused;
    while (!arbiter_stop) { __atomic_fetch_add(&arbiter_word, 2, __ATOMIC_SEQ_CST); arbiter_adds++; }
    return NULL;
}

// Threads asleep on one condition variable, on addresses that share a bucket with it, and on events: who is woken, and
// in which order.
enum { SLEEPERS = 6 };
static KThread sleepers[SLEEPERS];
static uint32_t sleeper_mutex, sleeper_keys[1024];
static int woken_order[SLEEPERS], nwoken;
static uint32_t *sleeper_key(int i) { return i < 4 ? &sleeper_keys[0] : &sleeper_keys[i == 4 ? 1 : 2]; }
static void *sleeper(void *arg) {
    int i = (int)(intptr_t)arg;
    t_cur = &sleepers[i];
    uint32_t tag = sleepers[i].handle;
    pthread_mutex_lock(&g_klock);
    assert(mutex_acquire_or_mark((uint64_t)&sleeper_mutex, tag));
    pthread_mutex_unlock(&g_klock);
    assert(svc_wait_process_wide_key((uint64_t)&sleeper_mutex, (uint64_t)sleeper_key(i), tag, -1) == R_OK);
    assert((sleeper_mutex & ~WAITERS_BIT) == tag);
    woken_order[nwoken++] = i;  // (under the guest mutex)
    svc_arbitrate_unlock((uint64_t)&sleeper_mutex);
    return NULL;
}
static void wait_for(int n) {
    for (bool ok = false; !ok; sched_yield()) {
        pthread_mutex_lock(&g_klock);
        ok = waiting() == n;
        pthread_mutex_unlock(&g_klock);
    }
}
static KObject *events[2];
static volatile int event_done[2];
static void *event_waiter(void *arg) {
    int i = (int)(intptr_t)arg;
    t_cur = &sleepers[i];
    uint32_t h = kernel_new_handle(events[i]);
    int32_t idx = -1;
    assert(svc_wait_synchronization((uint64_t)&h, 1, -1, &idx) == R_OK && idx == 0);
    event_done[i] = 1;
    return NULL;
}

enum { TURNS = 20000 };
static uint32_t turn;
static void *turns(void *arg) {
    int me = (int)(intptr_t)arg;
    if (me) t_cur = &sleepers[0];
    for (int i = 0; i < TURNS; i++) {
        for (uint32_t v; ((v = __atomic_load_n(&turn, __ATOMIC_SEQ_CST)) & 1) != (uint32_t)me;)
            svc_wait_for_address((uint64_t)&turn, ARB_WAIT_EQ, (int32_t)v, -1);
        if (i % 50 == 0) usleep(300);
        uint32_t v = turn;
        assert(svc_signal_to_address((uint64_t)&turn, ARB_SIGNAL_INC_EQ, (int32_t)v, 1) == R_OK);
    }
    return NULL;
}

int main(void) {
#ifdef __GLIBC__
    assert(g_klock.__data.__kind == PTHREAD_MUTEX_ADAPTIVE_NP);  // (plat_cpu_count above: 8)
#endif
    waiter.handle = 0x130;
    waiter.prio = 46;
    wake_init(&waiter);
    t_cur = &waiter;
    for (int i = 0; i < 40; i++) {
        mutex_word = waiter.handle;
        uint32_t r = svc_wait_process_wide_key((uint64_t)&mutex_word,
            (uint64_t)&condition_word, waiter.handle, i ? 1000000 : 0);
        assert(r == R_TIMEOUT && mutex_word == 0 && waiting() == 0);
        // This is what the real SDK does after receiving R_TIMEOUT. The old
        // kernel had already taken ownership, so this would fail/deadlock.
        assert(mutex_acquire_or_mark((uint64_t)&mutex_word, waiter.handle));
        mutex_release((uint64_t)&mutex_word);
    }
    for (contended = 0; contended <= 1; contended++) {
        mutex_word = waiter.handle;
        pthread_t signaler;
        assert(pthread_create(&signaler, NULL, signal_waiter, NULL) == 0);
        uint32_t r = svc_wait_process_wide_key((uint64_t)&mutex_word,
            (uint64_t)&condition_word, waiter.handle, -1);
        assert(r == R_OK && mutex_word == waiter.handle && waiting() == 0);
        pthread_join(signaler, NULL);
        mutex_release((uint64_t)&mutex_word);
    }
    {   // A pending CancelSynchronization is for WaitSynchronization only: a condition variable wait and a polling
        // WaitSynchronization (timeout 0) leave it, the next blocking WaitSynchronization returns cancelled.
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        uint32_t h = kernel_new_handle(ev);
        int32_t idx = -1;
        waiter.cancel = true;
        mutex_word = waiter.handle;
        uint32_t r = svc_wait_process_wide_key((uint64_t)&mutex_word, (uint64_t)&condition_word, waiter.handle, 1000000);
        assert(r == R_TIMEOUT && waiter.cancel);
        assert(svc_wait_synchronization((uint64_t)&h, 1, 0, &idx) == R_TIMEOUT && waiter.cancel);
        assert(svc_wait_synchronization((uint64_t)&h, 1, -1, &idx) == R_CANCELLED && !waiter.cancel);
    }
    {   // Address arbiter updates are atomic against user space: none of its changes to the word are lost.
        pthread_t adder;
        pthread_create(&adder, NULL, arbiter_adder, NULL);
        long kernel_delta = 0;
        for (int i = 0; i < 300000; i++) {
            // decrement if less than (timeout 0: the decrement, then the timeout)
            if (svc_wait_for_address((uint64_t)&arbiter_word, ARB_DEC_WAIT_LESS, INT32_MAX, 0) == R_TIMEOUT) kernel_delta--;
            // increment if equal
            int32_t v = (int32_t)__atomic_load_n(&arbiter_word, __ATOMIC_SEQ_CST);
            if (svc_signal_to_address((uint64_t)&arbiter_word, ARB_SIGNAL_INC_EQ, v, 0) == R_OK) kernel_delta++;
        }
        arbiter_stop = 1;
        pthread_join(adder, NULL);
        assert(arbiter_word == (uint32_t)(2 * arbiter_adds + kernel_delta));
    }
    {   // The most urgent waiter first and, among equals, the longest waiting; a waiter on another key is left alone,
        // whichever bucket it's in.
        pthread_t th[SLEEPERS];
        static const int prio[SLEEPERS] = {44, 40, 44, 40, 20, 20};
        for (int i = 0; i < SLEEPERS; i++) {
            sleepers[i].handle = 0x200 + (uint32_t)i;
            sleepers[i].prio = prio[i];
            wake_init(&sleepers[i]);
            pthread_create(&th[i], NULL, sleeper, (void *)(intptr_t)i);
            wait_for(i + 1);
        }
        svc_signal_process_wide_key((uint64_t)sleeper_key(0), 1);
        pthread_join(th[1], NULL);
        assert(nwoken == 1 && woken_order[0] == 1 && *sleeper_key(0) == 1);
        svc_signal_process_wide_key((uint64_t)sleeper_key(0), -1);
        pthread_join(th[3], NULL), pthread_join(th[0], NULL), pthread_join(th[2], NULL);
        assert(nwoken == 4 && woken_order[1] == 3 && woken_order[2] == 0 && woken_order[3] == 2 && *sleeper_key(0) == 0);
        assert(waiting() == 2);
        svc_signal_process_wide_key((uint64_t)sleeper_key(4), -1);
        svc_signal_process_wide_key((uint64_t)sleeper_key(5), -1);
        pthread_join(th[4], NULL), pthread_join(th[5], NULL);
        assert(nwoken == 6 && waiting() == 0 && sleeper_mutex == 0);
    }
    {   // An object's signal reaches the thread that waits for it, and no other.
        pthread_t th[2];
        for (int i = 0; i < 2; i++) {
            events[i] = calloc(1, sizeof *events[i]);
            events[i]->type = KOBJ_EVENT;
            pthread_create(&th[i], NULL, event_waiter, (void *)(intptr_t)i);
        }
        for (int n = 0; n != 2; sched_yield()) {
            pthread_mutex_lock(&g_klock);
            n = 0;
            for (KThread *t = g_syncwaiters; t; t = t->snext) n++;
            assert(n < 2 || (sync_waits_on(&sleepers[0], events[0]) && !sync_waits_on(&sleepers[0], events[1])));
            pthread_mutex_unlock(&g_klock);
        }
        for (int i = 1; i >= 0; i--) {
            pthread_mutex_lock(&g_klock);
            kernel_signal(events[i]);
            pthread_mutex_unlock(&g_klock);
            pthread_join(th[i], NULL);
            assert(event_done[i] && event_done[0] == (i == 0));
        }
        for (int i = 0; i < SLEEPERS; i++) wake_free(&sleepers[i]);
    }
    {   // Two threads that hand a turn to each other 20,000 times: no wake is lost, whether the waiter still watches for it
        // or sleeps (every 50th turn comes late).
        pthread_t th;
        sleepers[0].handle = 0x300, sleepers[0].prio = 44;
        wake_init(&sleepers[0]);
        pthread_create(&th, NULL, turns, (void *)(intptr_t)1);
        turns((void *)(intptr_t)0);
        pthread_join(th, NULL);
        assert(turn == 2 * TURNS && waiting() == 0 && atomic_load(&watchers) == 0);
        wake_free(&sleepers[0]);
        t_cur = &waiter;
    }
    {   // A timed wait doesn't end before its time.
        for (int us = 100; us < 6000; us += 300) {
            mutex_word = waiter.handle;
            uint64_t t0 = plat_now_ns();
            assert(svc_wait_process_wide_key((uint64_t)&mutex_word, (uint64_t)&condition_word, waiter.handle, us * 1000) == R_TIMEOUT);
            uint64_t took = plat_now_ns() - t0;
            assert(took + 1000 >= (uint64_t)us * 1000);  // (1 us: two clocks)
            if (getenv("TEST_TIMES")) printf("asked %d us, took %d us\n", us, (int)(took / 1000));
        }
    }
    wake_free(&waiter);
    puts("PASS: timeout returns unlocked; repeated SDK reacquire; signal returns owned; contended ownership transfer; "
         "cancel kept for WaitSynchronization; atomic address arbiter updates; wake order; only the threads concerned");
    return 0;
}
