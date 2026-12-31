// limited.c's answer for frame rates whose limit is known, most of them measured on a Steam Deck in a busy street (2.0.2).
//   cc -std=gnu11 -O1 -I runtime -o /tmp/test_limited tools/test_limited.c && /tmp/test_limited
#include <stdio.h>

#define _GNU_SOURCE
#include "../runtime/nvn/limited.c"

Settings g_settings;
uint64_t plat_now_ns(void) { return 0; }
uint64_t rq_render_cpu_ns(void) { return 0; }
uint64_t rec_cpu_ns(void) { return 0; }
uint64_t vk_draws_total(void) { return 0; }
uint64_t vk_shown_wait_ns(void) { return 0; }
uint64_t vk_build_ns(void) { return 0; }
int64_t pace_gpu_ns(void) { return -1; }
int za_fps_target(void) { return 0; }
bool za_fps_held(void) { return false; }
int background_fps(void) { return 0; }
volatile uint32_t g_display_mhz;
void vk_gpu_ids(uint32_t *v, uint32_t *d) { *v = *d = 0; }

int main(void) {
    static const struct { const char *what; LimitLook l; Limit want; } c[] = {
        {"limit 45, reached", {.fps = 45, .target = 45, .paced = .85, .gpu = .88, .draw = .8, .draws = 2194, .longest = .022, .power = true}, LIMIT_FRAMES},
        {"V-Sync On at 30 Hz, no limit", {.fps = 30, .target = 30, .paced = .88, .gpu = .64, .draw = .56, .draws = 2205, .longest = .033, .synced = true, .held = true}, LIMIT_VSYNC},
        {"V-Sync On, waits for images", {.fps = 58, .target = 0, .shown = .4, .gpu = .5, .draw = .4, .draws = 2000, .longest = .02, .synced = true}, LIMIT_VSYNC},
        {"V-Sync On at 30 Hz, limit 30", {.fps = 30, .target = 30, .paced = .88, .gpu = .64, .draws = 2205, .longest = .033, .synced = true}, LIMIT_FRAMES},
        {"V-Sync On, the GPU too slow", {.fps = 25, .target = 60, .shown = .3, .gpu = .99, .draws = 2205, .longest = .045, .synced = true}, LIMIT_GPU},
        {"2x frame generation at 144 Hz, no V-Sync", {.fps = 69, .target = 69, .paced = .5, .gpu = .6, .draws = 2205, .longest = .016, .held = true}, LIMIT_DISPLAY},
        {"SteamOS's limit, 40", {.fps = 40, .target = 1000, .shown = .3, .gpu = .5, .draw = .5, .draws = 2205, .longest = .026}, LIMIT_OUTSIDE},
        {"12 and 24 ms frames under a limit of 60", {.fps = 49, .target = 60, .chosen = true, .paced = .115, .gpu = .5, .draw = .9, .draws = 2205, .longest = .024}, LIMIT_DRAW},
        {"version 1.0.0's 30 fps mode", {.fps = 30, .target = 60, .paced = .3, .gpu = .6, .draws = 2205, .longest = .034}, LIMIT_FRAMES},
        {"shaders prepared beside a steady 60", {.fps = 60, .target = 60, .paced = .3, .build = 2, .draws = 2205, .longest = .017}, LIMIT_FRAMES},
        {"150 % on a Deck", {.fps = 23.6, .target = 1000, .gpu = 1, .draw = .68, .draws = 2182, .longest = .043, .power = true}, LIMIT_GPU_POWER},
        {"100 % on a Deck", {.fps = 40.4, .target = 1000, .gpu = .89, .draw = .74, .draws = 1829, .longest = .028, .power = true}, LIMIT_POWER},
        {"75 % on a Deck", {.fps = 43.8, .target = 1000, .gpu = .76, .draw = .69, .draws = 1603, .longest = .027, .power = true}, LIMIT_POWER},
        {"25 % on a Deck", {.fps = 43.4, .target = 1000, .gpu = .45, .draw = .73, .draws = 1822, .longest = .026, .power = true}, LIMIT_CPU},
        {"a desktop card at its limit", {.fps = 70, .target = 1000, .gpu = .97, .draw = .4, .draws = 2000, .longest = .016}, LIMIT_GPU},
        {"both at their limit", {.fps = 70, .target = 1000, .gpu = .95, .draw = .95, .draws = 2000, .longest = .016}, LIMIT_BOTH},
        {"render thread at its limit", {.fps = 110, .target = 1000, .gpu = .5, .draw = .97, .draws = 3000, .longest = .012}, LIMIT_DRAW},
        {"720p on a fast PC", {.fps = 215, .target = 1000, .gpu = .32, .draw = .82, .draws = 2000, .longest = .006}, LIMIT_DRAW},
        {"25 % on a Deck, the busiest look", {.fps = 43.7, .target = 1000, .gpu = .47, .draw = .79, .draws = 1934, .longest = .027, .power = true}, LIMIT_CPU},
        {"nothing of ours busy", {.fps = 90, .target = 1000, .gpu = .5, .draw = .5, .draws = 2000, .longest = .013}, LIMIT_CPU},
        {"57 of 60, the GPU never done", {.fps = 57.5, .target = 60, .chosen = true, .gpu = .99, .draw = .5, .draws = 2000, .longest = .02}, LIMIT_GPU},
        {"43.5 of 45 on a Deck, its power used up", {.fps = 43.5, .target = 45, .chosen = true, .paced = .01, .gpu = .9, .draw = .7, .draws = 2000, .longest = .026, .power = true}, LIMIT_POWER},
        {"61 of 63 on a Deck, its power used up", {.fps = 61, .target = 63, .chosen = true, .shown = .03, .gpu = .93, .draw = .86, .draws = 1887, .longest = .018, .power = true}, LIMIT_POWER},
        {"57 of 60, a hitch now and then", {.fps = 57.5, .target = 60, .chosen = true, .paced = .3, .gpu = .6, .draw = .5, .draws = 2000, .longest = .06}, LIMIT_FRAMES},
        {"no GPU timer, waits for images", {.fps = 90, .target = 1000, .shown = .3, .gpu = -1, .draw = .5, .draws = 2000, .longest = .013}, LIMIT_NONE},
        {"no GPU timer", {.fps = 90, .target = 1000, .gpu = -1, .draw = .5, .draws = 2000, .longest = .013}, LIMIT_CPU},
        {"shaders built", {.fps = 20, .target = 60, .gpu = .3, .draw = .9, .build = .5, .draws = 2000, .longest = .2}, LIMIT_SHADERS},
        {"a menu", {.fps = 45, .target = 45, .paced = .92, .gpu = .3, .draws = 76, .longest = .022}, LIMIT_NONE},
        {"a load", {.fps = 4, .target = 45, .gpu = .1, .draws = 1500, .longest = 1.2}, LIMIT_NONE},
    };
    int bad = 0;
    for (int i = 0; i < (int)(sizeof c / sizeof *c); i++) {
        Limit is = limit_of(&c[i].l);
        if (is != c[i].want) printf("%s: %d, not %d\n", c[i].what, is, c[i].want), bad++;
    }
    printf("limited: %s\n", bad ? "FAILED" : "ok");
    return bad != 0;
}
