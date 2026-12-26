// runtime/settings.c's recommended video settings, for tools/test_video_recommend.py: "pick" reads PCs, a line each, and
// writes what they get; "start <any rate> <up> <w> <h> <hz>" is a start of the program on an RTX 4070 with 16 threads
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"

bool bind_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void bind_settings_save(FILE *file) { (void)file; }
int SDL_GetNumLogicalCPUCores(void) { return 16; }
int SDL_GetSystemRAM(void) { return 32768; }
const char *rt_settings_path(void) { return getenv("LARECOMP_SETTINGS"); }

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "pick")) {
        char line[256], gpu[96];
        while (fgets(line, sizeof line, stdin)) {
            VideoPc pc = {.gpu = gpu};
            int igpu, mb;
            assert(sscanf(line, "%x|%95[^|]|%d|%d|%d|%d|%d|%d|%d|%d", &pc.vendor, gpu, &igpu, &mb, &pc.threads, &pc.ram_gb, &pc.w,
                          &pc.h, &pc.hz, &pc.up) == 10);
            pc.integrated = igpu, pc.vram = (uint64_t)mb << 20;
            VideoRec r;
            settings_video_pick(&pc, &r);
            assert(r.known && r.fps == r.fps_any && r.aniso16 == (r.profile != VPROF_LIGHT));
            printf("%s|%s|%d|%d|%d|", video_profile_name(r.profile, false), settings_res_name(r.size), r.up, r.share, r.fps);
            printf("%s\n", settings_res_name(r.res_mode));
        }
        return 0;
    }
    assert(argc == 7 && !strcmp(argv[1], "start"));
    settings_load();
    const VideoPc pc = {.vendor = 0x10de, .gpu = "NVIDIA GeForce RTX 4070", .vram = 12ull << 30, .up = atoi(argv[3]),
                        .w = atoi(argv[4]), .h = atoi(argv[5]), .hz = atoi(argv[6])};
    settings_video_recommend(&pc);
    settings_video_game(atoi(argv[2]) != 0);
    printf("%d %d\n", g_settings.video_rec, settings_video_matches_recommended(atoi(argv[2]) != 0));
    if (g_settings.video_rec == VREC_ASK) {  // ("Use the recommended")
        settings_video_apply_recommended();
        assert(settings_video_matches_recommended(atoi(argv[2]) != 0));
    }
    return 0;
}
