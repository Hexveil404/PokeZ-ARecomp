// Many PCs for tools/test_dynres.c, judged together: test_dynres.py runs `any <group> <number>` for each and counts.
// random: any display, limit, vsync, GPU, CPU and upscaler, drawn from the number itself (the same PCs every time)
// cpu-swings: the same PCs, with the CPU's part 10% longer and shorter in turn, every 13 s
// busy, busy-unknown: vsync and a clock that follows its load until the GPU is 70, 72 ... 98% busy, or times that hold; with a refresh
//   rate the app knows, and without
// then-cpu: the GPU is the limit for a minute, then the CPU: how soon the full size is back
// then-gpu: the CPU is the limit for 5, 10 or 15 minutes, then the GPU: how many are still slow two minutes later
// after-cpu: the same for 200 s, with vsync and a clock that follows
// lowest: a lowest size between two steps (35 %, 85 %), and a step above it that doesn't fit
// tried: vsync, a clock that follows, and a next step that doesn't fit: how long the frames are late for the tries
// out-of-reach: vsync, a clock that follows, and a GPU too slow for the target at any size: a smaller picture gains nothing
// cpu-only: the CPU is the limit all the time, and a size in the middle would fit: how small the looks at smaller sizes get
// no-timer: a GPU whose times can't be read
typedef struct {
    double hz, limit, a, b, up, cpu;       // ms of the GPU's work at 1.00: fixed, with the area, the upscaler's; ms of the CPU's
    bool fifo, vrr, unknown, holds, no_timer, deck;
    double util, drops, wob, from, noise, cpu_wob;  // busy with a clock that follows; a clock that drops; the load's swing in 20 s; the first size
    double a2, b2, cpu2, at;               // (> 0: from `at` s on, 60 if not given)
    int lowest;                            // F1's lowest size, % (0: Auto)
    double secs, count_from;
} Any;
static unsigned any_rng;
static double any_u(void) { any_rng = any_rng * 1664525u + 1013904223u; return (any_rng >> 8) / 16777216.0; }
#define ANY_OF(...) ((const double[]){__VA_ARGS__}[(int)(any_u() * (sizeof((const double[]){__VA_ARGS__}) / sizeof(double)))])

static bool any_pc(const char *group, int i, Any *p) {
    *p = (Any){.hz = 60, .util = 0.88, .wob = 0.03, .from = 1, .noise = 0.02, .secs = 600, .count_from = 300};
    if (!strcmp(group, "random") || !strcmp(group, "cpu-swings")) {
        if (i >= 1500) return false;
        any_rng = 20261227u + 7919u * (unsigned)i;
        for (int k = 0; k < 8; k++) any_u();
        p->hz = ANY_OF(60, 60, 120, 144, 165, 240), p->limit = ANY_OF(0, 30, 45, 60, 60, 90, 120);
        if (p->limit > p->hz) p->limit = 0;
        const double T = 1000 / (p->limit > 0 ? p->limit : p->hz), all = T * (0.3 + 1.9 * any_u());
        p->up = ANY_OF(0, 0.15, 0.25) * all, p->a = ANY_OF(0.1, 0.25, 0.4) * (all - p->up), p->b = all - p->up - p->a;
        p->cpu = ANY_OF(0, 0, 0.7, 1.2, 1.6) * T;
        p->fifo = ANY_OF(0, 1) > 0, p->vrr = ANY_OF(0, 1) > 0 && p->fifo;
        const int mode = (int)ANY_OF(0, 1, 2);
        p->holds = mode != 1, p->util = ANY_OF(0.88, 0.8, 0.72), p->drops = ANY_OF(0.15, 0.35) * (mode == 2);
        p->wob = ANY_OF(0.03, 0.08), p->from = ANY_OF(1, 1, 0.4), p->cpu_wob = group[0] == 'c' ? 0.1 : 0;
        return true;
    }
    if (!strcmp(group, "busy") || !strcmp(group, "busy-unknown")) {
        static const double hz[] = {60, 144, 120}, limit[] = {60, 0, 60}, ms[] = {1.05, 1.1, 1.2, 1.35, 1.5, 1.62, 1.65, 1.8};
        if (i >= 3 * 8 * 16) return false;
        const int d = i / 128, m = i / 16 % 8, u = i % 16;
        const double T = 1000 / (limit[d] > 0 ? limit[d] : hz[d]);
        p->hz = hz[d], p->limit = limit[d], p->a = 0.15 * ms[m] * T, p->b = 0.85 * ms[m] * T, p->fifo = true;
        p->unknown = group[4] != 0, p->holds = u == 15, p->util = 0.7 + 0.02 * u;
        if (p->holds) p->wob = 0.01, p->noise = 0.005;
        return true;
    }
    if (!strcmp(group, "then-cpu")) {
        if (i >= 5) return false;
        p->hz = i == 0 ? 90 : i == 3 ? 60 : 144, p->limit = 60, p->a = 3, p->b = 25, p->a2 = 2, p->b2 = 10, p->cpu2 = 20;
        p->deck = i == 0, p->fifo = i == 3, p->holds = i == 2 || i == 4, p->drops = i == 4 ? 0.35 : 0;
        return true;
    }
    if (!strcmp(group, "then-gpu")) {
        if (i >= 300) return false;
        any_rng = 1227u + 7919u * (unsigned)i;
        for (int k = 0; k < 8; k++) any_u();
        p->hz = ANY_OF(60, 60, 90, 120, 144), p->limit = ANY_OF(30, 45, 60, 60);
        const double T = 1000 / p->limit, all = T * (1.08 + 0.5 * any_u()), before = ANY_OF(0.3, 0.6, 0.9);
        p->a2 = 0.2 * all, p->b2 = 0.8 * all, p->a = p->a2 * before, p->b = p->b2 * before;
        p->cpu = T * (1.1 + 0.5 * any_u()), p->cpu2 = 0.3 * T;
        p->fifo = ANY_OF(0, 1, 1) > 0, p->vrr = ANY_OF(0, 0, 1) > 0 && p->fifo, p->holds = ANY_OF(0, 1) > 0;
        p->at = ANY_OF(300, 600, 900), p->count_from = p->at + 120, p->secs = p->at + 300;
        return true;
    }
    if (!strcmp(group, "after-cpu")) {
        static const double ms[] = {1.1, 1.2, 1.35, 1.5};
        if (i >= 4) return false;
        const double T = 1000 / 60.0;
        p->limit = 60, p->fifo = true, p->cpu = 1.3 * T, p->cpu2 = 0.3 * T;
        p->a = p->a2 = 0.2 * ms[i] * T, p->b = p->b2 = 0.8 * ms[i] * T;
        p->at = 200, p->count_from = 500, p->secs = 1100;
        return true;
    }
    if (!strcmp(group, "lowest")) {
        static const int low[] = {35, 85};
        if (i >= 4) return false;
        const double f = low[i / 2] / 100.0, next = f + 0.05, all = 1.03 * 1000 / 60;  // (the lowest size fits, the step above it is 3% too much)
        p->limit = 60, p->fifo = true, p->holds = i % 2, p->lowest = low[i / 2];
        p->b = 0.1 * all / (next * next - f * f), p->a = all - p->b * next * next;
        return true;
    }
    if (!strcmp(group, "tried")) {
        static const double ms[] = {1.2, 1.35, 1.5, 1.7, 2.0};
        if (i >= 10) return false;
        const double hz = i < 5 ? 60 : 120, T = 1000 / hz;
        p->hz = p->limit = hz, p->fifo = true, p->a = 0.2 * ms[i % 5] * T, p->b = 0.8 * ms[i % 5] * T, p->wob = 0.01;
        return true;
    }
    if (!strcmp(group, "out-of-reach")) {
        static const double hz[] = {60, 90, 120}, a[] = {16.8, 11.1, 8.8}, b[] = {7.2, 11.2, 4.4};
        if (i >= 3) return false;
        p->hz = p->limit = hz[i], p->a = a[i], p->b = b[i], p->fifo = true;
        p->secs = 900, p->count_from = 120;
        return true;
    }
    if (!strcmp(group, "cpu-only")) {
        if (i >= 4) return false;
        p->hz = i == 0 ? 60 : 144, p->limit = 60, p->cpu = 22, p->a = 4, p->b = 16;
        p->fifo = i == 0 || i == 3, p->vrr = i == 3, p->holds = i < 2, p->count_from = 60;
        return true;
    }
    if (!strcmp(group, "no-timer")) {
        if (i >= 4) return false;
        *p = (Any){.hz = i == 1 ? 60 : 165, .limit = i == 0 ? 0 : 60, .a = i < 2 ? 1 : 2, .b = i < 2 ? 4 : 20, .cpu = i == 0 ? 10 : i == 1 ? 25 : 0,
                   .fifo = i == 1, .no_timer = true, .util = 0.88, .wob = 0.03, .from = 1, .noise = 0.02, .secs = 900, .count_from = 60};
        if (i == 3) p->a = 1, p->b = 7;
        return true;
    }
    return false;
}

// Frames a second at a fixed size, at best
static double any_fps(const Any *p, double f) {
    const double R = 1000 / p->hz, g = (p->a + p->b * f * f) * (1 + 0.6 * p->wob) + p->up;
    double time = 0;
    for (int i = 0; i < 16; i++) {  // (through the swing of the CPU's part)
        double q = fmax(g / 0.97, fmax(p->cpu * (1 + p->cpu_wob * sin(i * 6.2832 / 16)), p->limit > 0 ? 1000 / p->limit : 0));
        if (p->fifo) q = p->vrr ? fmax(R, q) : fmax(R, ceil(q / R - 0.02) * R);
        time += q / 16;
    }
    return fmin(1000 / time, fmin(p->limit > 0 ? p->limit : 999, p->hz));
}

// Prints: size and frames a second on average, changes a minute, the last size, s until the full size was back (-1: never), the largest
// size that is as fast as any, its frames a second, the share of the time spent on frames half as long again as at that size, and
// the smallest size
static int any_run(const char *group, int number) {
    static char start[40];
    Any p;
    if (!any_pc(group, number, &p)) return 1;
    if (p.from < 1) snprintf(start, sizeof start, "LARECOMP_DYN_START=%g", p.from), putenv(start);
    Any end = p;  // (what is counted: the second part, where there is one)
    if (p.at > 0) end.a = p.a2, end.b = p.b2, end.cpu = p.cpu2;
    double best = 0, ideal = 1.0 / 3;
    for (int i = 3; i <= 10; i++) best = fmax(best, any_fps(&end, i == 3 ? 1.0 / 3 : i / 10.0));
    for (int i = 3; i <= 10; i++) if (any_fps(&end, i == 3 ? 1.0 / 3 : i / 10.0) >= 0.985 * best) ideal = i == 3 ? 1.0 / 3 : i / 10.0;
    g_deck = p.deck, g_rng = 7;
    const double lines = p.deck ? 800 : 2160, R = 1000 / p.hz;
    double now = 1, gpu = -1, size = 0, secs = 0, last = -1, back = -1, behind = 0, least = 1;  // (behind: s of frames that missed a refresh)
    int frames = 0, changes = 0;
    g_settings.dyn_lowest = p.lowest;
    while (now < p.secs) {
        const bool second = p.b2 > 0 && now > (p.at > 0 ? p.at : 60);
        const double a = second ? p.a2 : p.a, b = second ? p.b2 : p.b, cpu = second ? p.cpu2 : p.cpu;
        g_out_frame_vsyncs = 60 / (p.limit > 0 && p.limit < p.hz ? p.limit : p.hz);
        g_display_mhz = p.fifo && !p.unknown ? (uint32_t)(p.hz * 1000) : 0;
        OutScale o;
        output_scale(lines * 16 / 9, lines, false, now, p.no_timer ? -1 : gpu, p.no_timer || gpu < 0 ? -1 : 0, &o);
        const double f = output_scale_dynamic_factor();
        if (f != last) changes += last >= 0 && now > p.count_from, last = f;
        if (second && back < 0 && f > 0.99) back = now - 60;
        const double load = (1 + p.wob * sin(now * 6.2832 / 20)) * (1 - p.noise + 2 * p.noise * rnd()), g = (a + b * f * f) * load + p.up;
        double q = fmax(fmax(g / 0.97, cpu * (1 + p.cpu_wob * sin(now * 6.2832 / 13)) * (0.97 + 0.06 * rnd())), p.limit > 0 ? 1000 / p.limit : 0);
        if (p.fifo) q = p.vrr ? fmax(q, R) : fmax(R, ceil((now * 1000 + q) / R - 0.02) * R - now * 1000);
        double slower = p.holds ? 1 : fmin(3, fmax(1, p.util * q / g));
        if (p.drops > 0) slower = fmin(1 / (1 - p.drops), fmax(1, 0.9 * q / g));
        gpu = g * slower;
        if (now > p.count_from) size += f * q, secs += q, frames++, least = fmin(least, f), behind += q > 1.5 * 1000 / best ? q : 0;
        now += q / 1000;
    }
    printf("%.3f %.2f %.2f %.2f %.0f %.2f %.2f %.4f %.2f | %g Hz, limit %g, GPU %.1f + %.1f + %.1f ms, CPU %.1f ms%s%s%s, %s\n", size / secs, frames * 1000 / secs,
           changes / ((p.secs - p.count_from) / 60), last, back, ideal, best, behind / secs, least, p.hz, p.limit, p.a, p.b, p.up, p.cpu, p.fifo ? ", vsync" : "",
           p.vrr ? " with VRR" : "", p.unknown ? " (rate not known)" : "", p.drops > 0 ? "clock drops" : p.holds ? "times hold" : "clock follows");
    return 0;
}
