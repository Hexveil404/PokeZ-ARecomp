// Barriers only where they are needed, in three parts (test_lean_barriers.py makes the *_part.h from the sources):
// 1. barrier_rules.h against a plain list of every use since the start: never a barrier too few, and none too many as long
//    as no two images share an entry
// 2. record.c's own section on random uploads, copies, passes, draws, dispatches and submissions: wherever two commands
//    touch the same thing, one of them writes it and a place between them asked for a barrier, one was recorded there
// 3. exec.c: the CPU's writes to guest memory in the middle of a list refresh the indirect draws' records
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "nvn/vulkan/barrier_rules.h"

enum { NIMG = 6, THINGS = NIMG + 1, MAXU = 4096 };  // (the last thing: the buffers)
typedef struct { int thing; bool write; int stretch; bool covered; } Use;
static Use used[MAXU];
static int nused, stretch, barriers, kept, dropped;
static Bar b;
static uint32_t seed;
static uint32_t rnd(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }

static BarItem *item(int t) { return t == NIMG ? &b.buf : bar_image(&b, 0x10000ull + (uint64_t)t * 0x40); }
// the truth: does a use of t (-1: of everything) meet an uncovered one of an earlier stretch?
static bool truth(int t, bool write) {
    for (int i = 0; i < nused; i++) {
        const Use *u = &used[i];
        if (u->covered || u->stretch == stretch) continue;
        if (t >= 0 && u->thing >= 0 && u->thing != t) continue;
        if (write || u->write) return true;
    }
    return false;
}
static void add(int t, bool write) { assert(nused < MAXU); used[nused++] = (Use){t, write, stretch, false}; }
static void cover(int n) { for (int i = 0; i < n; i++) used[i].covered = true; barriers++; }

// one command outside a pass: its barrier is recorded right before it
static void command(const int *t, const bool *w, int n) {
    bool need = false, want = false;
    for (int i = 0; i < n; i++) {
        need |= w[i] ? bar_write_needs(&b, item(t[i])) : bar_read_needs(&b, item(t[i]));
        want |= truth(t[i], w[i]);
    }
    assert(need == want);
    if (need) bar_recorded(&b), cover(nused);
    for (int i = 0; i < n; i++) w[i] ? bar_did_write(&b, item(t[i])) : bar_did_read(&b, item(t[i])), add(t[i], w[i]);
}
// a command that may read everything, as a pass after its first draws
static void reads_any(void) {
    if (bar_open(&b)) bar_recorded(&b), cover(nused);
    bar_did_read(&b, &b.any), add(-1, false);
}
static void unknown(void) {
    // (it may write everything: anything earlier that isn't covered)
    bool want = false;
    for (int i = 0; i < nused; i++) want |= !used[i].covered && used[i].stretch != stretch;
    assert(!want || bar_open(&b));
    if (bar_open(&b)) bar_recorded(&b), cover(nused);
    bar_did_write(&b, &b.any), bar_did_read(&b, &b.any), add(-1, true);
}
// a pass: the barrier before it is kept or dropped once its draws are known
static void pass(void) {
    int tgt = (int)rnd(NIMG), before = nused;
    bool held = false, need = bar_write_needs(&b, item(tgt)) || bar_read_needs(&b, &b.buf);
    assert(need == (truth(tgt, true) || truth(NIMG, false)));
    if (need) bar_recorded(&b), cover(nused);
    else held = bar_open(&b);
    bar_did_write(&b, item(tgt)), add(tgt, true);
    bar_did_read(&b, &b.buf), add(NIMG, false);
    for (int d = (int)rnd(4); d > 0; d--) {
        int t = (int)rnd(NIMG);
        if (held) {
            bool n = bar_read_needs(&b, item(t));
            assert(n == truth(t, false));
            // (it lies before the pass: covers what came before the pass, and by the record only the stretches before)
            if (n) {
                bar_recorded_before(&b), held = false, kept++;
                for (int i = 0; i < before; i++) if (used[i].stretch != stretch) used[i].covered = true;
                barriers++;
            }
        } else assert(!truth(t, false));  // (nothing uncovered is left to meet)
        bar_did_read(&b, item(t)), add(t, false);
    }
    if (held) dropped++;
}

static void rules(void) {
    int asked = 0;
    for (int run = 0; run < 20000; run++) {
        seed = (uint32_t)run * 7919u + 1;
        bar_reset(&b);
        nused = stretch = 0;
        for (int i = 0; i < NIMG; i++) for (int j = 0; j < i; j++) assert(item(i) != item(j));
        // (before the first barrier everything counts as used)
        assert(bar_read_needs(&b, item(0)) && bar_open(&b));
        bar_recorded(&b);
        for (int k = 0; k < 60; k++) {
            uint32_t what = rnd(10);
            if (what < 4) {
                bool any = nused && used[nused - 1].stretch == stretch, open = false;
                if (any) stretch++;
                for (int i = 0; i < nused; i++) open |= !used[i].covered;
                assert(bar_ask(&b) == open), asked++;
            } else if (what < 7) pass();
            else if (what < 9) command((int[]){(int)rnd(THINGS), (int)rnd(THINGS)}, (bool[]){false, true}, 1 + (int)rnd(2));
            else if (rnd(2)) unknown();
            else reads_any();
        }
    }
    // the numbers start again: everything counts as used once more
    bar_reset(&b), bar_recorded(&b);
    b.at = b.covered = BAR_LAST - 1;
    bar_did_write(&b, item(1));
    assert(bar_ask(&b) && b.at == 1 && bar_read_needs(&b, item(2)) && bar_write_needs(&b, &b.buf));
    bar_recorded(&b);
    assert(!bar_open(&b) && !bar_read_needs(&b, item(1)));
    // two images on one entry: one's write counts for the other
    uint64_t twin = 1;
    while (bar_image(&b, twin) != item(3)) twin++;
    bar_did_write(&b, item(3)), bar_ask(&b);
    assert(bar_read_needs(&b, bar_image(&b, twin)));
    printf("rules: %d places asked, %d barriers, %d kept and %d dropped after the pass's draws: all as the full list says\n",
           asked, barriers, kept, dropped);
}

// ---- 2. record.c
typedef uint64_t VkCommandBuffer, VkImageView, VkImage;
#define VK_NULL_HANDLE 0
typedef struct { VkImageView imageView, resolveImageView; int resolveMode; } VkRenderingAttachmentInfo;
typedef struct { uint32_t colorAttachmentCount; const VkRenderingAttachmentInfo *pColorAttachments, *pDepthAttachment, *pStencilAttachment; } VkRenderingInfo;
typedef struct { int sType, srcStageMask, srcAccessMask, dstStageMask, dstAccessMask; } VkMemoryBarrier2;
typedef struct { int sType; uint32_t memoryBarrierCount; const VkMemoryBarrier2 *pMemoryBarriers; } VkDependencyInfo;
enum { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, VK_STRUCTURE_TYPE_DEPENDENCY_INFO, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
       VK_ACCESS_2_MEMORY_WRITE_BIT = 1, VK_ACCESS_2_MEMORY_READ_BIT = 2 };
enum { REC_READS_UNSAID = -1, REC_READS_ANY = -2, REC_COUNTS_READS = -3 };
typedef struct { const void *fn; } PktHdr;
static PktHdr *held;
static struct { bool nvidia; } g_vk;
static int on = 1;
static bool prof;
#define LOG(...) ((void)0)
#define NOW() 0ull
static void bar_keep(void);
#include "record_part.h"

enum { UPLOAD, MAIN, MAXE = 60000 };
enum { BARRIER, PLACE, TOUCH };
typedef struct { int kind; PktHdr pkt; int thing; bool write; int pass; } Ev;
static Ev cbs[2][8192], ev[MAXE];
static int ncb[2], nev, passes, inpass;
static bool up, begun;
static const VkCommandBuffer CB[2] = {0x100, 0x200};
static Ev *put(int c, Ev e) { assert(ncb[c] < 8192); cbs[c][ncb[c]] = e; return &cbs[c][ncb[c]++]; }
static void touch(int c, int t, bool write) { put(c, (Ev){.kind = TOUCH, .thing = t, .write = write, .pass = inpass}); }
static void barrier2(VkCommandBuffer cb, const VkDependencyInfo *di, bool hold) {
    assert(di->memoryBarrierCount == 1 && !inpass);
    Ev *e = put(cb == CB[MAIN], (Ev){.kind = BARRIER, .pkt = {&held}});
    if (hold) held = &e->pkt;
}
static void place(int c, bool if_needed) {
    put(c, (Ev){.kind = PLACE}), rec_barrier(CB[c], if_needed);
    for (int i = ncb[c] - 1; !if_needed && i >= 0 && cbs[c][i].kind != BARRIER; i--) assert(cbs[c][i].kind != TOUCH);  // (at once)
}
static VkImage image(int i) { return 0x10000ull + (uint64_t)i * 0x40; }
static VkImageView view(int i) { return 0x900000ull + (uint64_t)i * 0x100 + rnd(3) * 8; }
static void begin(void) { if (!begun) begun = true, rec_main_begun(CB[MAIN], up); }
static void upload(void) {
    if (!up) up = true, place(UPLOAD, false);
    touch(UPLOAD, (int)rnd(THINGS), true), touch(UPLOAD, (int)rnd(THINGS), false);
}
static void submit(void) {  // (as vk_submit_extra)
    if (up) { put(UPLOAD, (Ev){.kind = PLACE}); if (!begun || !rec_main_covers_uploads(CB[MAIN])) rec_barrier(CB[UPLOAD], false); }
    begin();
    bar_cb = VK_NULL_HANDLE;  // (rec_EndCommandBuffer)
    assert(!held);
    for (int c = 0; c < 2; c++) for (int i = 0; i < ncb[c]; i++) { assert(nev < MAXE); ev[nev++] = cbs[c][i]; }
    ncb[0] = ncb[1] = 0, up = begun = false;
}
static BarItem *thing(int t) { return t == NIMG ? &bar.buf : BAR_IMG(image(t)); }
static void a_copy(void) {
    const VkCommandBuffer cb = CB[MAIN];
    int from = (int)rnd(THINGS + 1) - 1, to = (int)rnd(THINGS);  // (-1: a clear)
    BAR_COPY(from < 0 ? NULL : thing(from), thing(to));
    if (from >= 0) touch(MAIN, from, false);
    touch(MAIN, to, true);
}
static void a_pass(void) {
    VkRenderingAttachmentInfo c[2] = {0}, d = {0};
    int t[8], nt = 0;
    uint32_t nc = rnd(3);
    for (uint32_t i = 0; i < nc; i++) {
        if (!rnd(30)) c[i].imageView = 0xdead00, t[nt++] = -1;  // (a view nobody told)
        else c[i].imageView = view(t[nt++] = (int)rnd(NIMG));
        if (!rnd(6)) c[i].resolveMode = 1, c[i].resolveImageView = view(t[nt++] = (int)rnd(NIMG));
    }
    if (rnd(2)) d.imageView = view(t[nt++] = (int)rnd(NIMG));
    if (bar_on) bar_pass_begin(&(VkRenderingInfo){nc, c, d.imageView ? &d : NULL, rnd(2) ? &d : NULL});
    inpass = ++passes;
    for (int i = 0; i < nt; i++) touch(MAIN, t[i], true);
    touch(MAIN, NIMG, false);
    for (uint32_t k = rnd(8); k > 0; k--) {
        if (held && !rnd(20)) bar_keep();  // (something was published)
        uint32_t what = rnd(20);
        VkImageView v[4];
        if (what < 2) {
            if (what) rec_draw_reads(REC_COUNTS_READS, NULL);
            bar_draw_in(CB[MAIN]), touch(MAIN, -1, true);
            continue;
        }
        int n = (int)rnd(5), r[4];
        for (int i = 0; i < n; i++) r[i] = (int)rnd(NIMG), v[i] = rnd(15) ? view(r[i]) : 0xbeef00;
        rec_draw_reads(rec_draws_watched() ? n : REC_READS_ANY, v);
        bar_draw_in(CB[MAIN]);
        for (int i = 0; i < n; i++) touch(MAIN, r[i], false);
    }
    if (bar_on) bar_pass_end();
    inpass = 0;
}
static void recorder(void) {
    long asked = 0, recorded = 0, pairs = 0;
    for (int i = 0; i < NIMG; i++) for (int k = 0; k < 40; k++) rec_view_made(view(i), image(i));
    for (int run = 0; run < 6000; run++) {
        seed = (uint32_t)run * 7919u + 5;
        nev = passes = 0;
        if (run) bar_reset(&bar);
        for (uint32_t n = 20 + rnd(60); n > 0; n--) {
            uint32_t what = rnd(12);
            if (what == 0) upload();
            else if (what == 1) { submit(); if (!rnd(3)) bar_all(); }  // (a present)
            else {
                begin();
                if (rnd(6)) place(MAIN, rnd(4) != 0);
                if (what < 5) a_copy();
                else if (what == 5) bar_all_in(CB[MAIN]), touch(MAIN, -1, true);  // (a dispatch)
                else if (what == 6 && !rnd(3)) bar_all(), touch(MAIN, -1, true);  // (rec_drain, then the caller's own)
                else a_pass();
            }
        }
        submit();
        for (int j = 0; j < nev; j++) {
            asked += ev[j].kind == PLACE, recorded += ev[j].kind == BARRIER && ev[j].pkt.fn;
            if (ev[j].kind != TOUCH) continue;
            bool wanted = false;
            for (int i = j - 1; i >= 0 && !(ev[i].kind == BARRIER && ev[i].pkt.fn); i--) {
                const Ev *p = &ev[i], *q = &ev[j];
                if (p->kind == PLACE) wanted = true;
                if (p->kind != TOUCH || !wanted || (p->pass && p->pass == q->pass)) continue;
                pairs++;
                if ((p->write || q->write) && (p->thing < 0 || q->thing < 0 || p->thing == q->thing)) {
                    fprintf(stderr, "run %d: no barrier between %s of %d (%d) and %s of %d (%d)\n", run, p->write ? "the write" : "the read",
                            p->thing, i, q->write ? "the write" : "the read", q->thing, j);
                    exit(1);
                }
            }
        }
    }
    printf("record.c: %ld barriers asked for, %ld recorded, %ld pairs without one that need none\n", asked, recorded, pairs);
    assert(recorded < asked * 9 / 10);
}

// ---- 3. exec.c
enum { IA_CAP = 8, CMD_UPDATE_UNIFORM_BUFFER, CMD_COPY_BUFFER_TO_BUFFER };
static uint32_t ia_n = 1, ia_ready = 1;
static uint64_t ia_gm = 1, gmem_buf = 1, ia_lo, gmem_lo, item_now = 7;
static bool gmir_on, overlap = true;
static bool overlap_on(void) { return overlap; }
uint64_t rq_current_item(void) { return item_now; }
#include "fresh_part.h"
#define ENV(name) NULL
#define pw_op(...) ((void)0)
#define gw_note(...) ((void)0)
#define args_trace(...) ((void)0)
#define guest_copy_flush() ((void)0)
#define renderer_flush() ((void)0)
static const char *wait_why;
typedef struct { uint64_t x[8]; } Rec;
static void run_cmd(int op, const Rec *r, const void *x) {
    switch (op) {
#include "cases_part.h"
    }
    (void)wait_why;
}
static void refreshed(void) { ia_item = rq_current_item(), ia_new_caps = false, (void)rec_buffer_writes(&ia_writes); }
static uint64_t at(const void *p) { return (uint64_t)(uintptr_t)p; }
static void cpu_writes(void) {
    static uint32_t heap[64], from[2] = {5, 6};
    const VkCommandBuffer cb = CB[MAIN];
    uint32_t *block = heap + 32;  // (count, instances, first, base vertex, base instance)
    ia_first = at(block), ia_end = ia_first + 20;
    rec_main_begun(CB[MAIN], false);
    refreshed();
    assert(ia_fresh());
    // the instances' word, by each of the two, and the bytes around the block: before it, at both ends, after it
    for (int op = CMD_UPDATE_UNIFORM_BUFFER; op <= CMD_COPY_BUFFER_TO_BUFFER; op++)
        for (int w = -3; w <= 6; w++) {
            refreshed();
            Rec r = op == CMD_UPDATE_UNIFORM_BUFFER ? (Rec){{at(heap), 0, at(block + w) - at(heap), 8}} : (Rec){{at(from), at(block + w), 8}};
            block[w] = 0;
            run_cmd(op, &r, from);
            assert(block[w] == 5 && block[w + 1] == 6);
            assert(ia_fresh() == (w + 2 <= 0 || w >= 5));
        }
    // the GPU: a dispatch, a copy into a buffer; not a copy between images, nor a draw that counts its reads
    refreshed(), bar_all_in(cb), assert(!ia_fresh());
    refreshed(), bar_copy(thing(0), &bar.buf), assert(!ia_fresh());
    refreshed(), bar_copy(thing(0), thing(1)), assert(ia_fresh());
    bar_pass_begin(&(VkRenderingInfo){0});
    refreshed(), rec_draw_reads(REC_COUNTS_READS, NULL), bar_draw_in(cb), assert(ia_fresh());
    refreshed(), bar_draw_in(cb), assert(!ia_fresh());
    bar_pass_end();
    // the next list, a new block, new caps, no overlap
    refreshed(), item_now++, assert(!ia_fresh());
    refreshed(), ia_n++, assert(!ia_fresh()), ia_ready = ia_n;
    refreshed(), ia_new_caps = true, assert(!ia_fresh());
    refreshed(), overlap = false, assert(!ia_fresh()), overlap = true;
    assert(ia_fresh());
    (void)ia_caps;
    printf("exec.c: the CPU's writes refresh the indirect draws' records\n");
}

// ---- off: each place's barrier at once, nothing kept back, nothing left out
static void off(void) {
    uint64_t n;
    begin();
    assert(!bar_on && !rec_main_covers_uploads(CB[MAIN]));
    for (int i = 0; i < 2000; i++) {
        int was = ncb[MAIN];
        rec_barrier(CB[MAIN], i & 1);
        assert(ncb[MAIN] == was + 1 && !held);
        if (i % 3 == 0) a_pass(); else if (i % 3 == 1) a_copy();
        for (int k = was + 1; k < ncb[MAIN]; k++) assert(cbs[MAIN][k].kind == TOUCH);
        assert(!rec_draws_watched() && !rec_buffer_writes(&n));
        ncb[MAIN] = 0;
    }
    refreshed(), assert(!ia_fresh());
    printf("off: every barrier asked for, at once\n");
}

int main(int argc, char **argv) {  // nvidia | other, on | off: the driver, and what must come of it
    assert(argc == 3);
    g_vk.nvidia = !strcmp(argv[1], "nvidia");
    assert(bar_wanted() == !strcmp(argv[2], "on"));
    if (!bar_wanted()) off();
    else if (g_vk.nvidia) rules(), recorder(), cpu_writes();
    return 0;
}
