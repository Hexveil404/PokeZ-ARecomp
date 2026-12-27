// F1 > HUD width: pieces of the HUD that belong together get one answer (widescreen_ui_hud_side, widescreen.c). Pure code, no
// game or renderer state: tools/test_hud_groups.c calls it directly.
// A panel, its icon and its text are separate draws, and only a text's origin is known, not its size. Judged one by one, a
// panel that just reached past a limit went out while its text just short of it stayed: the first row of a battle's log at 4:3.
// So the pieces that touch and are drawn soon after each other (one layout's) are a group, and the group's bounds decide. The
// frame's draws come one at a time: the groups are the last HUD frame's, and a piece finds itself there by its place in the order.
#ifndef HUD_GROUPS_H
#define HUD_GROUPS_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define HUD_PIECES 512
#define HUD_NEAR 16      // (draws apart)
#define HUD_GAP 0.05f    // (of a half-screen: 48 pixels across, 27 up and down at 1920x1080)
#define HUD_LARGE 1.2f   // (a shade behind half the HUD ties nothing together)
#define HUD_OUT 0.4f     // how far out a piece or group must reach to go with that side, across
#define HUD_OUT_V 0.5f   // the same up and down: the battle's log, 0.43 to -0.2 with a varying number of rows, stays in the middle

// (-1..1, y up; a text: its origin, lo = hi; marks: 2 drawn at a place in the world, 1 the place's mark is left in one
// direction only; kind: its shader and image, the same from frame to frame; cut: drawn with a second image, which may cut
// it: a zone on the minimap is far larger than what shows of it)
typedef struct { float lo[2], hi[2]; int marks; uint32_t kind; bool cut; } HudPiece;
typedef struct {
    int n;
    HudPiece p[HUD_PIECES];
    int from[HUD_PIECES], side[HUD_PIECES];             // while drawn: the piece of the last frame it goes by or -1, the answer
    bool bare[HUD_PIECES];                              // seen without any mark, now or before: not at a place in the world (a
                                                        // whole one is believed again in the frame after)
    int group[HUD_PIECES];                              // after it: the group, its bounds (by group)
    float lo[HUD_PIECES][2], hi[HUD_PIECES][2];
    bool world[HUD_PIECES];                             // (by piece)
} HudFrame;
typedef struct { HudFrame f[2]; int cur; uint64_t frame; } HudGroups;

// -1 / 1: goes with the left (lower) / right (upper) side, 0: stays in the middle. Not a piece that reaches 10% into the other half.
static int hud_side_of(float lo, float hi, int axis) {
    float out = axis ? HUD_OUT_V : HUD_OUT;
    return lo < -out && hi <= 0.1f ? -1 : hi > out && lo >= -0.1f ? 1 : 0;
}
static float hud_area(const HudPiece *p) { return (p->hi[0] - p->lo[0]) * (p->hi[1] - p->lo[1]); }
static bool hud_inside(const HudPiece *a, const HudPiece *b, float gap) {  // (touching: gap below 0)
    for (int k = 0; k < 2; k++)
        if (gap < 0 ? a->lo[k] > b->hi[k] - gap || b->lo[k] > a->hi[k] - gap : a->lo[k] < b->lo[k] - gap || a->hi[k] > b->hi[k] + gap) return false;
    return true;
}
static bool hud_ties(const HudPiece *p) {  // (not one that waits outside the screen, and not a shade)
    for (int k = 0; k < 2; k++) if (p->hi[k] - p->lo[k] > HUD_LARGE || p->hi[k] < -1 || p->lo[k] > 1) return false;
    return true;
}
// a belongs with b: a cut one with whatever it lies on, the others with each other
static bool hud_tied(const HudPiece *a, const HudPiece *b) {
    return !b->cut && hud_ties(b) && (a->cut || hud_ties(a)) && hud_inside(a, b, -HUD_GAP);
}
static int hud_root(int *g, int i) { while (g[i] != i) i = g[i] = g[g[i]]; return i; }

// The frame is drawn: its groups.
static void hud_group(HudFrame *f) {
    static bool whole[HUD_PIECES], none[HUD_PIECES], cut[HUD_PIECES];  // (render thread)
    static float large[HUD_PIECES];
    static int order[HUD_PIECES];  // the pieces that aren't cut
    int n = 0;
    for (int i = 0; i < f->n; i++) {
        f->group[i] = i, cut[i] = f->p[i].cut;
        if (cut[i]) continue;
        for (int k = n - 1; k >= 0 && k >= n - HUD_NEAR; k--)
            if (hud_tied(&f->p[i], &f->p[order[k]])) f->group[hud_root(f->group, i)] = hud_root(f->group, order[k]);
        order[n++] = i;
    }
    // a cut one: with the nearest before it that it lies on, or the nearest after it; one on nothing is a piece like the others
    for (int i = 0, at = 0; i < f->n; i++) {
        if (!f->p[i].cut) { at++; continue; }
        int on = -1;
        for (int k = at - 1; on < 0 && k >= 0 && k >= at - HUD_NEAR; k--) if (hud_tied(&f->p[i], &f->p[order[k]])) on = order[k];
        for (int k = at; on < 0 && k < n && k < at + HUD_NEAR; k++) if (hud_tied(&f->p[i], &f->p[order[k]])) on = order[k];
        if (on >= 0) { f->group[i] = hud_root(f->group, on); continue; }
        cut[i] = false;
        for (int j = i > HUD_NEAR ? i - HUD_NEAR : 0; j < i; j++)
            if (f->p[j].cut && !cut[j] && hud_ties(&f->p[i]) && hud_ties(&f->p[j]) && hud_inside(&f->p[i], &f->p[j], -HUD_GAP))
                f->group[hud_root(f->group, i)] = hud_root(f->group, j);
    }
    for (int i = 0; i < f->n; i++) {
        f->group[i] = hud_root(f->group, i), whole[i] = none[i] = false, large[i] = 0;
        for (int k = 0; k < 2; k++) f->lo[i][k] = 9, f->hi[i][k] = -9;
    }
    // Half a mark is a place's in a group with a whole one (the target's panel: some of its icons), next to another (the
    // brackets around the target), or alone; else, and on one that had none before, it is chance (an icon on the minimap).
#define HALF(i) (f->p[i].marks == 1 && !f->bare[i])
    for (int i = 0; i < f->n; i++) whole[f->group[i]] |= f->p[i].marks == 2, none[f->group[i]] |= !f->p[i].marks || f->bare[i];
    for (int i = 0; i < f->n; i++)
        f->world[i] = f->p[i].marks == 2 || (HALF(i) && (whole[f->group[i]] || !none[f->group[i]] ||
                                                         (!cut[i] && ((i && HALF(i - 1)) || (i + 1 < f->n && HALF(i + 1))))));
#undef HALF
    // The bounds: of the others. Small pieces, a marker over the world that passes a panel, don't stretch them, nor cut ones.
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < f->n; i++) {
            int r = f->group[i];
            float area = hud_area(&f->p[i]);
            if (f->world[i]) continue;
            if (!pass) large[r] = cut[i] ? large[r] : fmaxf(large[r], area);
            else if (cut[i] ? large[r] <= 0 : area >= large[r] / 8)
                for (int k = 0; k < 2; k++) f->lo[r][k] = fminf(f->lo[r][k], f->p[i].lo[k]), f->hi[r][k] = fmaxf(f->hi[r][k], f->p[i].hi[k]);
        }
}
// The same piece in the last frame: of its kind and size, the nearest to where it is now; for a new one (a row that joins a
// list) one that it touches; -1: none.
static int hud_find(const HudFrame *l, const HudFrame *f, const HudPiece *p, bool *same_one) {
    int i = f->n, best = -1;
    float least = 0.3f;
    for (int j = 0; j < l->n; j++) {
        const HudPiece *q = &l->p[j];
        if (q->kind != p->kind) continue;
        float far = 0.0001f * (float)abs(j - i);  // (two at one place: by the order)
        bool same = true;
        for (int k = 0; k < 2 && same; k++) {
            float d = fabsf(p->lo[k] - q->lo[k]);
            same = fabsf((p->hi[k] - p->lo[k]) - (q->hi[k] - q->lo[k])) < 0.02f && d < 0.1f, far += d;
        }
        if (same && far < least) least = far, best = j;
    }
    if ((*same_one = best >= 0)) return best;
    for (int j = i - 1; j >= 0 && j >= i - HUD_NEAR; j--) if (f->from[j] >= 0 && hud_tied(p, &f->p[j])) return f->from[j];
    int mid = i && f->from[i - 1] >= 0 ? f->from[i - 1] + 1 : i;  // (after the piece before it)
    for (int d = 0; d <= HUD_NEAR; d++)
        for (int j = mid - d; j <= mid + d; j += d ? 2 * d : 1) if (j >= 0 && j < l->n && hud_tied(p, &l->p[j])) return j;
    return -1;
}
// The side for a piece of this frame, in the order drawn.
static int hud_groups_side(HudGroups *h, const HudPiece *p, int axis, uint64_t frame) {
    if (h->frame != frame) {
        hud_group(&h->f[h->cur]);  // (also after a menu: the HUD comes back as it was)
        h->cur = !h->cur, h->f[h->cur].n = 0, h->frame = frame;
    }
    HudFrame *f = &h->f[h->cur];
    const HudFrame *l = &h->f[!h->cur];
    bool same;
    int n = f->n, j = hud_find(l, f, p, &same), g = j < 0 ? -1 : l->group[j], side;
    bool bare = !p->marks || (same && l->bare[j]);
    if (!bare && (p->marks == 2 || !same || l->world[j]))
        side = 0;
    else if (g >= 0 && l->lo[g][0] <= l->hi[g][0])
        side = hud_side_of(l->lo[g][axis], l->hi[g][axis], axis);
    else {  // (nothing to go by: with the panel of this frame it lies on, or by itself)
        side = hud_side_of(p->lo[axis], p->hi[axis], axis);
        for (int k = n - 1; k >= 0 && k >= n - HUD_NEAR; k--)
            if (f->from[k] < 0 && !f->p[k].marks && !f->p[k].cut && hud_ties(&f->p[k]) && (p->cut ? hud_tied(p, &f->p[k]) : hud_inside(p, &f->p[k], 0.001f))) {
                side = f->side[k];
                break;
            }
    }
    if (n < HUD_PIECES) f->from[n] = j, f->side[n] = side, f->bare[n] = bare && p->marks < 2, f->p[f->n++] = *p;
    return side;
}
#endif
