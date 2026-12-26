// Pokémon Z-A 2.0.2, F1 > Appear distance: which people and Pokémon are shown when there are more than the game shows.
// It shows 20 at most, however many there are (54 in one street at 3x). Each frame it gives every character points,
// orders them and takes them from the top (0xaf150; the points: 0xb11b0, called for the ones whose models are kept and
// for the ones shown, twice each, with other weights for the last few places). Past 25 m its points don't know how far
// somebody is, only how far from the middle of the picture: somebody far down the street can take the place of somebody
// nearer at the picture's edge, and turning the camera can swap them. Here, for the ones past that distance only:
// whoever is in view has the points of the picture's middle, less the farther away, and whoever is shown already keeps
// the place until another has a clear lead. The game's other points (near the player, near the camera, in view, its own
// priorities, another area) stay.
// More of them, too: 20 shown, 22 (25 with a group's others) with their models kept become limits_wanted's numbers.
// They are plain numbers of the object that chooses, read again each frame; the lists they fill grow by themselves, and
// the step that thins out the animations by how many are shown stops counting at 25. The game's own come back with the
// option. The models kept matter for the ones in view: that list prefers everybody within 30 m, behind the camera too.
// And sooner: whoever was taken away isn't shown again for a second, so turning back to somebody showed an empty place
// for up to 1.4 s. Whoever only had no place, is gone (not still fading out) and has the model there comes back as soon
// as they are in view. Whoever another part of the game took away waits as before.
// Log: LARECOMP_LOG_CHARACTERS=1 (a line a second, and one for each character shown or taken away; 2: every 20 frames
// all of them in the order of their points too).
#include "../hle.h"
#include "../game_addresses.h"
#include "../platform.h"
#include "../settings.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { CHARA_POINTS = 0xb11b0, CHARA_IN_VIEW = 0xb1c98 };
// Giving a group its places or not (what is shown next to: its characters, all in order, the group's first one), taking a
// character away, and where that returns to when done by the former at once; else it sends the character an event
enum { GROUP_PLACES = 0x2ffeb0, CHARA_REMOVE = 0x358ef0, NO_PLACE = 0x300744 };
// The object of the characters (one, made with the game): how many are shown at most, the object that chooses
enum { CHARACTERS = 0x610b780, CS_SHOWN = 0xf8, CS_CHOOSER = 0xd8 };
// The object that chooses: the player's place, the camera's direction and place on the ground, its place, its view
// (CHARA_IN_VIEW's), a camera is known, how many models are kept
enum { CH_PLAYER = 0x320, CH_LOOK = 0x340, CH_EYE_GROUND = 0x350, CH_VIEW = 0x3c0, CH_CAMERA = 0x3b8, CH_KEPT_LIST = 0x258, CH_KEPT = 0x260 };
// ... how many keep their models (from the top, and never more than), how many are shown by the first weights
enum { CH_KEEP = 0x240, CH_FIRST = 0x244, CH_KEEP_MOST = 0x310 };
// A character: its model (several can have the same), shown now (2; 3: fading out, 4: gone), to be shown (2; 4: not),
// what it is (a kind: 9 has no place among the others)
enum { C_MODEL = 0x2010, C_STATE = 0x2218, C_WANTED = 0x2219, WANTED = 2, GONE = 4, C_BODY = 0x2038, BODY_KIND = 0x4d };
// ... the seconds since it was taken away, counted while C_AWAY is set: it isn't shown again in the first one
enum { C_SINCE = 0x2210, C_AWAY = 0x2214 };
// ... what it is doing (1: coming, 2: going)
enum { C_DOING = 0x221a, GOING = 2 };

typedef struct { float from, to, at_from, at_to; uint8_t on, pad[3]; } Weight;  // (points by a value between two)
typedef struct { Weight player, first, second, third, camera, view, angle; uint32_t mode; } Weights;
typedef struct { float pos[4], first, second, radius; uint8_t same_area, left_out; uint16_t pad; } Place;
typedef struct { uint64_t index, group; float points, group_points; } Entry;
_Static_assert(sizeof(Weights) == 0x90 && sizeof(Place) == 32 && sizeof(Entry) == 24, "the game's structures");

#define REACH 200.0f  // (m: past it distance no longer counts)
#define FAR_PART 0.2f // (what is left there of the points of the picture's middle)
#define KEEP 0.06f    // (the lead of whoever is shown already, a part of the same points: about 13 m)

static GuestFn g_points, g_places, g_remove;  // (their bodies: codehooks_entry)
static _Atomic uint64_t g_asked[256], g_no_place[256];  // (who has no place and is to go, who went for that; one pushed
                                                       // out by another waits the second)
static bool g_tried;
typedef struct { int shown, first, keep, keep_most; } Limits;
static Limits g_limits;  // (what is set now; shown 0: not looked at yet, -1: other numbers than 2.0.2's, left alone)
RT_ON_RESET(characters_reset) { g_points = g_places = g_remove = NULL; g_tried = false; g_limits.shown = 0;
    for (int i = 0; i < 256; i++) g_asked[i] = g_no_place[i] = 0;
}

#define AT(type, a) (*(type *)(uintptr_t)(a))
extern int distances_appear(void);  // (runtime/hle/distances.c: what is played with now)
static bool logging(void) { return ENV("LARECOMP_LOG_CHARACTERS") != NULL; }
static bool choosing(void) { return distances_appear() > 100 && !ENV("LARECOMP_CHARACTERS_GAME"); }

static const Limits GAME_LIMITS = {20, 17, 22, 25};
// (measured in a street with 54 of them, 720p: 30 cost 0.8 ms a frame and 40 1.7 ms, on two cores 0.9 and 2.7 ms)
// A Steam Deck stays at 20: in a busy park 30 cost it 8 of 48 fps, its CPU being the limit there. The choice of who is
// shown stays, and they still appear from farther away.
static Limits limits_wanted(void) {
    int d = distances_appear(), n = !choosing() || settings_deck_model() ? 20 : d >= 300 ? 40 : d >= 200 ? 30 : 25;
    if (choosing() && ENV("LARECOMP_CHARACTERS")) n = atoi(ENV("LARECOMP_CHARACTERS"));
    return n == 20 ? GAME_LIMITS : (Limits){n, n - 3, n + n * 3 / 4, n + n * 3 / 4 + 5};
}
static void set_limits(uint64_t ch) {
    uint64_t cs = g_modules[0].base + CHARACTERS;
    if (g_limits.shown < 0 || AT(uint64_t, cs + CS_CHOOSER) != ch) return;
    int *at[4] = {&AT(int, cs + CS_SHOWN), &AT(int, ch + CH_FIRST), &AT(int, ch + CH_KEEP), &AT(int, ch + CH_KEEP_MOST)};
    if (!g_limits.shown) {
        g_limits = (Limits){*at[0], *at[1], *at[2], *at[3]};
        if (memcmp(&g_limits, &GAME_LIMITS, sizeof g_limits)) {
            LOG("[characters] at most %d shown, not the known number: left alone\n", g_limits.shown);
            g_limits.shown = -1;
            return;
        }
    }
    Limits w = limits_wanted();
    if (!memcmp(&w, &g_limits, sizeof w)) return;
    *at[0] = w.shown, *at[1] = w.first, *at[2] = w.keep, *at[3] = w.keep_most, g_limits = w;
    LOG("[characters] at most %d shown\n", w.shown);
}

static float weigh(const Weight *w, float v) {  // (as the game does)
    if (fabsf(w->to - w->from) < 1.1920929e-7f) return v < w->to ? w->at_from : w->at_to;
    v = v < w->from ? w->from : v > w->to ? w->to : v;
    return w->at_from + (v - w->from) * (w->at_to - w->at_from) / (w->to - w->from);
}

static float angle_to(uint64_t ch, const float *pos) {  // (degrees from where the camera looks, on the ground)
    const float *look = &AT(float, ch + CH_LOOK), *eye = &AT(float, ch + CH_EYE_GROUND);
    float x = pos[0] - eye[0], z = pos[2] - eye[2], d = sqrtf(x * x + z * z);
    float cosine = d > 0 ? (x * look[0] + z * look[2]) / d : 0;
    return acosf(cosine > 1 ? 1 : cosine < -1 ? -1 : cosine) * (180 / 3.14159265f);
}
static float player_distance(uint64_t ch, const float *pos) {
    const float *p = &AT(float, ch + CH_PLAYER);
    float x = pos[0] - p[0], y = pos[1] - p[1], z = pos[2] - p[2];
    return sqrtf(x * x + y * y + z * z);
}
static bool in_view(Cpu *c, uint64_t ch, const Place *p) {
    struct { float pos[4], radius, pad[3]; } __attribute__((aligned(16))) ball = {.radius = fabsf(p->radius)};
    memcpy(ball.pos, p->pos, sizeof ball.pos);
    extern void guest_call(Cpu *, uint64_t);
    c->x[0] = ch + CH_VIEW, c->x[1] = (uintptr_t)&ball, c->x[2] = 1;
    guest_call(c, g_modules[0].base + CHARA_IN_VIEW);
    return c->x[0] & 1;
}

static int by_group(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    return x->group < y->group ? -1 : x->group > y->group;
}
static int by_points(const void *a, const void *b) {  // (the game's order: the most points first, a group together)
    const Entry *x = a, *y = b;
    if (x->group_points != y->group_points) return x->group_points > y->group_points ? -1 : 1;
    return x->group > y->group ? -1 : x->group < y->group;
}

static bool model_kept(uint64_t ch, uint64_t w) {
    const uint64_t *list = AT(const uint64_t *, ch + CH_KEPT_LIST);
    for (uint64_t i = 0, n = AT(uint64_t, ch + CH_KEPT), m = AT(uint64_t, w + C_MODEL); i < n; i++) if (list[i] == m) return true;
    return false;
}

// What was shown a frame ago against now: who was taken away or brought back, where
static void log_characters(Cpu *c, uint64_t ch, const uint64_t *who, size_t n, const Place *place) {
    enum { SEEN = 1024 };
    static struct { uint64_t who; bool shown; uint16_t unseen, by[4]; } was[SEEN];  // (in view, not shown yet: frames, by reason)
    static size_t nwas;
    static uint64_t second;
    static unsigned frames, gone_view, gone, back;
    size_t there = 0, wanted = 0, shown = 0, view = 0, near = 0, m = 0;
    static __typeof__(was) now;
    for (size_t i = 0; i < n; i++) {
        uint64_t body = who[i] ? AT(uint64_t, who[i] + C_BODY) : 0;
        if (!body || AT(uint8_t, body + BODY_KIND) == 9) continue;
        bool w = AT(uint8_t, who[i] + C_WANTED) == WANTED, had = false, known = false;
        __typeof__(was[0]) me = {.who = who[i], .shown = w};
        for (size_t k = 0; k < nwas && !known; k++) if (was[k].who == who[i]) known = true, had = was[k].shown, me = was[k], me.shown = w;
        float d = player_distance(ch, place[i].pos);
        bool v = AT(uint8_t, ch + CH_CAMERA) && in_view(c, ch, &place[i]);
        there++, wanted += w, shown += AT(uint8_t, who[i] + C_STATE) == WANTED, view += v, near += d < 25;
        if (known && had != w) {
            if (w) back++; else gone++, gone_view += v;
            LOG("[characters] %s %llx: %.0f m, %.0f degrees, %s%s\n", w ? "shown" : "taken away", (unsigned long long)who[i], d,
                angle_to(ch, place[i].pos), v ? "in view" : "not in view", w || model_kept(ch, who[i]) ? "" : ", model not kept");
        }
        bool there_now = AT(uint8_t, who[i] + C_STATE) == WANTED;
        if (v && !there_now) {
            bool wait = AT(uint8_t, who[i] + C_AWAY) && AT(float, who[i] + C_SINCE) <= 1;
            me.unseen++, me.by[w ? 3 : wait ? 0 : !model_kept(ch, who[i]) ? 1 : 2]++;
        } else if (me.unseen) {
            LOG("[characters] %s %llx: %.0f m, after %u frames in view (%u the second's wait, %u model not kept, %u no place, %u being "
                "shown)\n", there_now ? "seen" : "never seen", (unsigned long long)who[i], d, me.unseen, me.by[0], me.by[1], me.by[2], me.by[3]);
            me.unseen = 0, memset(me.by, 0, sizeof me.by);
        }
        if (m < SEEN) now[m++] = me;
    }
    memcpy(was, now, m * sizeof *was), nwas = m, frames++;
    uint64_t t = plat_now_ns() / 1000000000ull;
    if (t == second) return;
    second = t;
    LOG("[characters] %zu there (%zu in view, %zu within 25 m), %zu to be shown, %zu shown, %llu models kept; in %u frames %u taken "
        "away (%u in view), %u brought back\n", there, view, near, wanted, shown,
        (unsigned long long)AT(uint64_t, ch + CH_KEPT), frames, gone, gone_view, back);
    frames = gone = gone_view = back = 0;
}

// All of them, the most points first (as the game goes through them for the ones shown)
static void log_order(Cpu *c, uint64_t ch, const uint64_t *who, const Place *place, const Entry *e, const Entry *end) {
    extern uint64_t renderer_present_count(void);
    static uint64_t last;
    uint64_t f = renderer_present_count() / 20;
    if (f == last || atoi(ENV("LARECOMP_LOG_CHARACTERS")) < 2) return;
    last = f;
    LOG("[characters] frame %llu:\n", (unsigned long long)f * 20);
    for (const Entry *p = e; p < end; p++) {
        const Place *at = &place[p->index];
        uint64_t w = who[p->index];
        LOG("[characters]  %2d %llx (model %llx) %6.0f points, %4.0f m, %4.0f degrees%s%s%s%s%s at %.0f %.0f %.0f\n", (int)(p - e) + 1,
            (unsigned long long)w, (unsigned long long)AT(uint64_t, w + C_MODEL), p->group_points, player_distance(ch, at->pos), angle_to(ch, at->pos),
            in_view(c, ch, at) ? ", in view" : "", at->first ? ", first" : at->second ? ", second" : "", at->left_out ? ", left out" : "",
            AT(uint8_t, w + C_WANTED) == WANTED ? ", to be shown" : "", AT(uint8_t, w + C_STATE) == WANTED ? ", shown" : "",
            at->pos[0], at->pos[1], at->pos[2]);
    }
}

// Who was taken away for want of a place, and not by another part of the game (a talk, a battle, ...)
static int slot(uint64_t w) { return (w >> 4) * 0x9e3779b97f4a7c15ull >> 56; }
static void mark(_Atomic uint64_t *t, uint64_t w, bool on) {
    uint64_t me = w;
    if (on) t[slot(w)] = w; else atomic_compare_exchange_strong(&t[slot(w)], &me, 0);
}
static void group_places(Cpu *c) {
    uint64_t all = c->x[1], first = AT(uint64_t, all + 16);
    g_places(c);
    const uint64_t *who = AT(const uint64_t *, AT(uint64_t, all)), *who_end = AT(const uint64_t *, AT(uint64_t, all) + 8);
    const Entry *e = AT(const Entry *, AT(uint64_t, all + 8)), *end = AT(const Entry *, AT(uint64_t, all + 8) + 8);
    for (const Entry *p = e + first; p < end && p->group == e[first].group; p++) {
        uint64_t w = p->index < (size_t)(who_end - who) ? who[p->index] : 0;
        if (w) mark(g_asked, w, AT(uint8_t, w + C_WANTED) == GONE && AT(uint8_t, w + C_STATE) != GONE && AT(uint8_t, w + C_DOING) != GOING);
    }
}
static void character_remove(Cpu *c) {
    uint64_t w = c->x[0], from = c->x[30] - g_modules[0].base;
    bool ours = from == NO_PLACE || g_asked[slot(w)] == w;
    mark(g_no_place, w, ours);
    if (logging()) LOG("[characters] %llx: goes, %s (%llx)\n", (unsigned long long)w, ours ? "no place" : "another part of the game",
                       (unsigned long long)from);
    g_remove(c);
}

// Whoever had no place and is in view again doesn't wait out the second, once really gone (not still fading out) and
// with the model there
static void back_in_view(Cpu *c, uint64_t ch, const uint64_t *who, size_t n, const Place *place) {
    uint64_t args[9];
    memcpy(args, c->x, sizeof args);
    for (size_t i = 0; i < n; i++) {
        if (!who[i] || !AT(uint8_t, who[i] + C_AWAY) || AT(uint8_t, who[i] + C_STATE) != GONE || g_no_place[slot(who[i])] != who[i]) continue;
        float *since = &AT(float, who[i] + C_SINCE);
        if (*since <= 1 && model_kept(ch, who[i]) && in_view(c, ch, &place[i])) *since = 1.01f;
    }
    memcpy(c->x, args, sizeof args);
}

static void characters_points(Cpu *c) {  // (the object, characters, their places, entries out, weights, who has a place, ...)
    uint64_t ch = c->x[0], out = c->x[3];
    const uint64_t *who = AT(const uint64_t *, c->x[1]);
    size_t n = AT(const uint64_t *, c->x[1] + 8) - who;
    const Place *place = AT(const Place *, c->x[2]);
    Weights w = AT(const Weights, c->x[4]);
    bool order = logging() && c->x[4] == ch && !c->x[5];
    bool choose = choosing() && AT(uint8_t, ch + CH_CAMERA) && w.angle.on && w.player.on;
    if (order) {
        uint64_t args[9];  // (the log calls the game's view test)
        memcpy(args, c->x, sizeof args);
        log_characters(c, ch, who, n, place);
        memcpy(c->x, args, sizeof args);
    }
    if (c->x[4] == ch && !c->x[5]) set_limits(ch);  // (from the next frame on)
    if (!choose) {
        g_points(c);
        if (order) log_order(c, ch, who, place, AT(const Entry *, out), AT(const Entry *, out + 8));
        return;
    }
    if (c->x[4] == ch && !c->x[5]) back_in_view(c, ch, who, n, place);
    Weight angle = w.angle;
    float near = w.player.to, middle = angle.at_from;
    w.angle.on = 0;
    c->x[4] = (uintptr_t)&w;
    g_points(c);
    Entry *e = AT(Entry *, out), *end = AT(Entry *, out + 8);
    for (Entry *p = e; p < end; p++) {
        const Place *at = &place[p->index];
        float d = player_distance(ch, at->pos), a = weigh(&angle, angle_to(ch, at->pos));
        if (d > near) {
            float far = d < REACH ? (d - near) / (REACH - near) : 1;
            a = (in_view(c, ch, at) ? middle : a) * (1 - (1 - FAR_PART) * far);
        }
        p->points += a + (AT(uint8_t, who[p->index] + C_WANTED) == WANTED ? KEEP * middle : 0);
    }
    qsort(e, end - e, sizeof *e, by_group);
    for (Entry *p = e, *q; p < end; p = q) {
        float most = p->points;
        for (q = p + 1; q < end && q->group == p->group; q++) if (q->points > most) most = q->points;
        for (Entry *r = p; r < q; r++) r->group_points = most;
    }
    qsort(e, end - e, sizeof *e, by_points);
    if (order) log_order(c, ch, who, place, e, end);
}

// Each frame (runtime/hle/widescreen.c, the present): hooked the first time it is needed, until the next boot
void characters_frame(void) {
    extern bool effects_supported(void);
    if (g_tried || !(choosing() || logging()) || !effects_supported()) return;
    g_tried = true;
    static const uint32_t code[6] = {0xd10483ff, 0x6d083bef, 0x6d0933ed, 0x6d0a2beb, 0x6d0b23e9, 0xa90c7bfd};
    uint64_t at = g_modules[0].base + CHARA_POINTS;
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    bool ok = !memcmp((const void *)(uintptr_t)at, code, sizeof code) && codehooks_entry_body(at, characters_points, &g_points);
    static const uint32_t places[6] = {0xd10443ff, 0x6d0a23e9, 0xa90b7bfd, 0xa90c6ffc, 0xa90d67fa, 0xa90e5ff8},
                          remove[6] = {0xd10183ff, 0xa9027bfd, 0xa9035ff8, 0xa90457f6, 0xa9054ff4, 0x910083fd};
    uint64_t give = g_modules[0].base + GROUP_PLACES, away = g_modules[0].base + CHARA_REMOVE;
    bool sooner = ok && !memcmp((const void *)(uintptr_t)give, places, sizeof places) &&
                  !memcmp((const void *)(uintptr_t)away, remove, sizeof remove) &&
                  codehooks_entry_body(away, character_remove, &g_remove) && codehooks_entry_body(give, group_places, &g_places);
    if (ok && !sooner) LOG("[characters] everybody taken away waits a second (the game's code not recognised)\n");
    LOG("[characters] who is shown past 25 m: %s\n", !ok ? "the game's choice (its code not recognised)" : choosing() ? "by distance" : "the game's choice");
}
