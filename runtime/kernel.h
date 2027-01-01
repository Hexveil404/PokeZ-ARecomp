// Kernel object types shared by kernel.c and the IPC/service layer.
#pragma once
#include <setjmp.h>

#include "rt.h"

#define STACK_BASE 0x7200000000ull
#define STACK_SIZE 0x0040000000ull

typedef enum { KOBJ_THREAD = 1, KOBJ_EVENT, KOBJ_SESSION, KOBJ_SHMEM, KOBJ_TMEM, KOBJ_PROCESS } KType;

// Code mods' writable views of code (svcMapProcessMemory, kernel.c): exlaunch and Hakkun map the code they hook (and
// their own trampoline pool) a second time, writable, and write through that. Here the view is a copy (dst) of src:
// the lifted code can't change, so runtime/hle/codehooks.c reads what was written there and turns it into hooks.
typedef struct { uint64_t dst, src, size; } CodeAlias;
#define MAX_CODE_ALIAS 256  // (about six for each mod)
int kernel_code_aliases(CodeAlias *out, int max);  // a snapshot (g_mlock)
typedef enum { WAIT_NONE = 0, WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER } WaitKind;

typedef struct KObject {
    KType type;
    int refs;
    bool signaled;
} KObject;

typedef KObject KEvent;

struct KThread {
    KObject obj;  // signaled when the thread exits
    Cpu cpu;
#ifdef _WIN32
    uintptr_t host;
#else
    pthread_t host;
#endif
    uint64_t entry, tlr, id;
    uint32_t handle;
    int prio, core;
    bool cancel, in_sync_wait;
    bool is_main;  // the process's main thread (kernel_create_main_thread)
    // wait state (protected by g_klock)
    WaitKind wait_kind;
    uint64_t wait_addr, wait_mutex;
    uint32_t wait_tag, wait_result;
    KThread *wnext;        // in waiters[wbucket] (kernel.c), wseq: since when, in order
    unsigned wbucket;
    uint64_t wseq;
    bool watching;         // (g_klock) awake, looking at wait_kind: a wake needs no system call (watch_wake)
    uint8_t watch_miss[8], watch_fail[8];  // (watch_learn)
    KThread *snext;        // in WaitSynchronization (g_syncwaiters)
    const uint32_t *sync_hs;  // and on these handles (LARECOMP_WAIT_DUMP)
    int sync_n;
    // each thread sleeps on a condition of its own; wakers signal it directly
#ifdef _WIN32
    // (an auto-reset event: one system call to sleep, one to wake. winpthreads' condition takes several, and rounds a
    // timeout to milliseconds; wake_timer: from the first timed wait on)
    void *wake_event, *wake_timer;
#else
    pthread_cond_t cond;
#endif
    // in-place reboot (kernel_stop_threads): thread_main's setjmp point, where the thread unwinds to and ends
    jmp_buf unwind;
    bool started, finished;
    KThread *anext;        // every thread of this boot (g_klock)
    // (diagnostics: kernel_dump_threads) when the current kernel wait began; the handles of a WaitSynchronization
    uint64_t wait_since;
    uint64_t sync_handles;
    int32_t sync_count;
};

typedef struct KSharedMem {
    KObject obj;
    uint64_t size, guest_addr;  // guest_addr: where the guest mapped it (0 if not mapped)
    void (*on_map)(struct KSharedMem *s);  // HLE owner fills initial contents
    void *owner;
} KSharedMem;

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle);

typedef struct {
    KObject obj;
    uint64_t addr, size;
} KTransferMem;

extern pthread_mutex_t g_klock;

KObject *handle_get(uint32_t h);
uint32_t kernel_new_handle(KObject *o);
void kernel_signal(KObject *o);  // caller holds g_klock
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable);
KThread *kernel_current_thread(void);
// (diagnostics) the "[hang]" dump (kernel.c): every guest thread and what it waits on, the kernel trace
void kernel_dump_threads(const char *prefix);
// The renderer's part of the hang dump (runtime/nvn/rqueue.c), called from the hang watch thread every second:
// check fills why and returns true when it sees a hang (limit_ns: LARECOMP_HANG_DUMP); state logs its side.
void kernel_hang_hooks(bool (*check)(uint64_t limit_ns, char *why, size_t n), void (*state)(const char *prefix));
void kernel_load_watch(bool (*check)(uint64_t limit_ns, char *why, size_t n), void (*report)(const char *prefix));
uint64_t kernel_heap_size(void);  // bytes from HEAP_BASE set by SetHeapSize
uint64_t kernel_phys_largest(uint64_t *addr);  // largest svcMapPhysicalMemory region: size (0 if none), *addr
bool kernel_mapped(uint64_t addr, uint64_t size);  // all of [addr, addr + size) is the game's memory
uint64_t kernel_phys_ring(uint64_t after, uint64_t size);  // reserve [after, after + size) for the runtime (no game mapping there): after, or 0
void kernel_phys_ring_recommit(void);  // (after a reboot's guest memory reset: the ring committed again, #157)
