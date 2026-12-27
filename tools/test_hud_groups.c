// F1 > HUD width: which way the pieces of the HUD go (runtime/hle/hud_groups.h), with rectangles read from Pokémon Z-A's own
// screens (the 16:9 screen is -1..1, y up). A group must get one answer, and the same one from frame to frame.
#include <stdio.h>
#include "hle/hud_groups.h"

static int bad;
static HudGroups h;
static uint64_t frame;
static void fresh(void) { h = (HudGroups){.frame = ~0ull}; }
typedef struct { HudPiece p; int want; } Case;
// the pieces drawn in two frames, the second one's answers
static void run(const char *name, int axis, const Case *c, int n) {
    fresh();
    for (int f = 0; f < 2; f++, frame++)
        for (int i = 0; i < n; i++) {
            int got = hud_groups_side(&h, &c[i].p, axis, frame);
            if (f && got != c[i].want) printf("%s, piece %d: %d, not %d\n", name, i, got, c[i].want), bad++;
        }
}
#define RUN(name, axis, ...) do { const Case c[] = {__VA_ARGS__}; run(name, axis, c, (int)(sizeof c / sizeof c[0])); } while (0)
#define PANE(x0, y0, x1, y1, want) {{{x0, y0}, {x1, y1}, 0, 0, false}, want}
#define TEXT(x, y, want) {{{x, y}, {x, y}, 0, 1, false}, want}
#define MARKED(m, x0, y0, x1, y1, want) {{{x0, y0}, {x1, y1}, m, 0, false}, want}
#define CUT(m, x0, y0, x1, y1, want) {{{x0, y0}, {x1, y1}, m, 2, true}, want}  // (with a mask)
// a row of a battle's log at the height y: dark panel, red panel, icon, text, edge
#define ROW(y, want) PANE(0.404f, y, 1.0f, y + 0.156f, want), PANE(0.404f, y, 0.617f, y + 0.156f, want), \
    PANE(0.415f, y + 0.019f, 0.481f, y + 0.137f, want), TEXT(0.492f, y + 0.078f, want), PANE(0.398f, y, 0.41f, y + 0.156f, want)

int main(void) {
    // taller windows: the log's rows, one to three, stay in the middle, wherever a new one pushes them
    for (float y = 0.2f; y <= 0.28f; y += 0.01f) {
        RUN("log, one row", 1, ROW(y, 0));
        RUN("log, three rows", 1, ROW(y - 0.348f, 0), ROW(y - 0.174f, 0), ROW(y, 0));
    }
    RUN("log, wider window", 0, ROW(0.27f, 1), ROW(0.096f, 1));
    // the party's panel with its button hint and level, down as a whole; its icon bounces
    for (float d = 0; d < 0.03f; d += 0.005f)
        RUN("party", 1, PANE(-1.71f, -1.302f, -0.171f, -0.302f, -1), PANE(-1, -0.383f, -0.883f, -0.328f, -1), PANE(-0.992f, -0.448f, -0.888f, -0.263f, -1),
            PANE(-0.91f, -0.693f - d, -0.779f, -0.459f - d, -1), PANE(-0.827f, -0.737f, -0.457f, -0.419f, -1), TEXT(-0.71f, -0.494f, -1));
    // a battle's message, its "go on" arrow and the speaker's name: in the middle of a wider window
    RUN("message", 0, PANE(-1, -1, 1, -0.296f, 0), PANE(-0.499f, -0.924f, 0.505f, -0.576f, 0), TEXT(-0.438f, -0.674f, 0), PANE(0.458f, -0.902f, 0.498f, -0.844f, 0));
    RUN("message, taller", 1, PANE(-1, -1, 1, -0.296f, -1), PANE(-0.499f, -0.924f, 0.505f, -0.576f, -1), TEXT(-0.438f, -0.674f, -1));
    // the big "VS" at a battle's start: the V is two panes, the S a third, and the small one over them; growing
    for (float k = 0.7f; k < 1.5f; k += 0.1f)
        RUN("VS", 0, PANE(-0.433f * k, -0.327f * k, -0.223f * k, 0.239f * k, 0), PANE(-0.223f * k, -0.327f * k, -0.013f * k, 0.239f * k, 0),
            PANE(0.035f * k, -0.345f * k, 0.568f * k, 0.256f * k, 0), PANE(-0.263f * k, -0.365f * k, 0.263f * k, 0.269f * k, 0));
    // (the same of panes with a mask, on nothing)
    RUN("VS, masked", 0, CUT(0, -0.46f, -0.3f, -0.25f, 0.2f, 0), CUT(0, -0.25f, -0.3f, -0.01f, 0.2f, 0), CUT(0, 0.035f, -0.3f, 0.5f, 0.2f, 0));
    // the target's panel, at a place in the world: some of its icons keep half of the place's mark, and a row of the log slides under it
    for (int axis = 0; axis < 2; axis++)
        RUN("target", axis, MARKED(1, 0.38f, 0.42f, 0.42f, 0.47f, 0), MARKED(1, 0.319f, 0.42f, 0.387f, 0.44f, 0), MARKED(2, 0.17f, 0.42f, 0.536f, 0.56f, 0),
            MARKED(1, 0.41f, 0.51f, 0.41f, 0.51f, 0), ROW(0.27f, axis ? 0 : 1));
    RUN("brackets", 0, MARKED(1, 0.18f, -0.178f, 0.233f, 0.093f, 0), MARKED(1, 0.362f, -0.178f, 0.415f, 0.093f, 0), ROW(-0.078f, 1));
    RUN("bracket", 0, MARKED(1, 0.425f, -0.16f, 0.47f, 0.073f, 0));
    // the minimap: its frame, the map (far bigger than the screen, clipped; its middle anywhere), an icon whose place looks
    // like half a mark by chance, and a small marker of the world below it
    for (float x = -0.4f; x <= 0.4f; x += 0.1f) {
        RUN("minimap", 0, PANE(-0.969f, 0.389f, -0.656f, 0.944f, -1), CUT(0, x - 2.67f, -3.3f, x + 2.67f, 6.2f, -1), PANE(-0.95f, 0.422f, -0.675f, 0.911f, -1));
        RUN("minimap, taller", 1, PANE(-0.969f, 0.389f, -0.656f, 0.944f, 1), CUT(0, -2.8f, x - 4.7f, 2.5f, x + 4.7f, 1), PANE(-0.95f, 0.422f, -0.675f, 0.911f, 1),
            MARKED(1, -0.8f, 0.6f, -0.78f, 0.63f, 1), TEXT(-0.815f, 0.92f, 1), PANE(-0.92f, 0.38f, -0.88f, 0.43f, 1));
    }
    // zones on it, cut by its round mask: they reach to the middle of the screen and hang together, and their places look
    // like half a mark by chance, all at once, after some frames without
    fresh();
    for (int f = 0; f < 6; f++, frame++) {
        int m = f == 3 ? 1 : f == 4 ? 2 : 0;
        const Case c[] = {PANE(-0.969f, 0.389f, -0.656f, 0.944f, -1), CUT(m, -0.7f, 0.5f, -0.3f, 0.9f, -1), CUT(m, -0.32f, 0.515f, 0.22f, 0.996f, 9),
                          CUT(m, -1.075f, 0.547f, -0.778f, 0.982f, -1), CUT(m, -0.95f, 0.3f, 0.3f, 0.8f, -1), MARKED(m, -0.81f, 0.84f, -0.76f, 0.93f, -1),
                          MARKED(m, -0.812f, 0.842f, -0.762f, 0.932f, -1)};
        for (int i = 0; i < 7; i++) {
            int got = hud_groups_side(&h, &c[i].p, 0, frame);
            if (f && c[i].want != 9 && got != c[i].want) printf("zones, frame %d, piece %d: %d\n", f, i, got), bad++;  // (9: not on it, not seen)
        }
    }
    // a new row takes the answer of the list it joins, in its first frame
    {
        const Case one[] = {ROW(0.27f, 0)}, two[] = {ROW(0.27f, 0), ROW(0.444f, 0)};
        fresh();
        for (int f = 0; f < 3; f++, frame++)
            for (int i = 0; i < (f < 2 ? 5 : 10); i++) {
                int got = hud_groups_side(&h, f < 2 ? &one[i].p : &two[i].p, 1, frame);
                if (f && got) printf("a new row, piece %d: %d\n", i, got), bad++;
            }
    }
    // a message that comes up: its arrow lies on its panel in the first frame already
    {
        const Case c[] = {PANE(-0.499f, -0.924f, 0.505f, -0.576f, 0), PANE(0.458f, -0.924f, 0.498f, -0.866f, 0)};
        fresh();
        for (int i = 0; i < 2; i++) if (hud_groups_side(&h, &c[i].p, 0, frame)) printf("a new message, piece %d\n", i), bad++;
        frame++;
    }
    // the brackets come up over the party's panel: at their place from the first frame on
    fresh();
    for (int f = 0; f < 4; f++, frame++) {
        const Case c[] = {PANE(-0.6f, -0.95f, -0.38f, -0.6f, -1), PANE(-0.9f, -0.95f, -0.58f, -0.6f, -1), MARKED(1, -0.52f, -0.88f, -0.47f, -0.64f, 0), MARKED(1, -0.36f, -0.88f, -0.31f, -0.64f, 0)};
        for (int i = 0; i < (f < 2 ? 2 : 4); i++) {
            int got = hud_groups_side(&h, &c[i].p, 0, frame);
            if (f && got != c[i].want) printf("brackets over the party, frame %d, piece %d: %d\n", f, i, got), bad++;
        }
    }
    // a menu for a while: the HUD comes back the way it went, in its first frame
    {
        const Case c[] = {PANE(-1, -0.383f, -0.883f, -0.328f, -1), PANE(-0.992f, -0.448f, -0.888f, -0.263f, -1), PANE(-0.91f, -0.693f, -0.779f, -0.459f, -1)};
        run("before a menu", 1, c, 3);
        frame += 300;
        for (int i = 0; i < 3; i++) if (hud_groups_side(&h, &c[i].p, 1, frame) != -1) printf("after a menu, piece %d\n", i), bad++;
    }
    // more pieces than there is room for: no write past the end
    fresh();
    for (int f = 0; f < 3; f++, frame++)
        for (int i = 0; i < HUD_PIECES + 100; i++) hud_groups_side(&h, &(HudPiece){{0.8f, 0.8f}, {0.9f, 0.9f}, 0, 0, i % 3 == 0}, 0, frame);
    printf(bad ? "%d wrong\n" : "HUD groups: all as expected\n", bad);
    return bad != 0;
}
