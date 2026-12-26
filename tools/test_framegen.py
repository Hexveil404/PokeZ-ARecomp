"""Frame generation: which counts a display has room for and the frame rate they leave the game (fg_present.c vk_fg_most,
vk_fg_period), when its frames are shown (batch_start) for games at the cap, below it, uneven and after a load, and the
camera's jumps (exec.c vk_camera_cut). No GPU, no game data.

Then the wait for a window image (device.c acquire_image, framepace.c za_pace_wait): one that isn't free, and the lock.
And what the built-in engine carries to a made frame (framegen_glsl.h fg_carry): the nearest is kept, whatever the order.

Takes the functions out of the files, compiles them with a made-up clock and display, and simulates frames."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
present = (ROOT / 'runtime/nvn/vulkan/fg_present.c').read_text(encoding='utf-8')
pacing = (ROOT / 'runtime/hle/framepace.c').read_text(encoding='utf-8')
device = (ROOT / 'runtime/nvn/vulkan/device.c').read_text(encoding='utf-8')
execc = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
glsl = (ROOT / 'runtime/nvn/vulkan/framegen_glsl.h').read_text(encoding='utf-8')


def cut(s, start, end):
    i = s.index(start)
    return s[i:s.index(end, i) + len(end)]


code = '\n'.join((
    cut(present, 'static double shown_time(int n) {', '\n}\n'),
    cut(present, 'int vk_fg_most(void) {', '\n}\n'),
    cut(present, 'uint64_t vk_fg_period(void) {', '\n}\n'),
    cut(present, 'static struct {\n    uint64_t at, ready, period;', '} pace;\n'),
    cut(present, 'static uint64_t frame_time(uint64_t ready) {', '\n}\n'),
    cut(present, 'static uint64_t batch_start(uint64_t ready) {', '\n}\n'),
    cut(execc, 'static bool camera_at(', '\n}\n'),
    cut(execc, 'bool vk_camera_cut(uint64_t f) {', '\n}\n')))

harness = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { FG_MAX = 4 };
static uint32_t g_display_any_mhz, g_display_mhz;
static int fg_n = 1, fixed;
static uint64_t cap;
static int vk_fg_n(void) { return fg_n; }
static int za_fps_fixed(void) { return fixed; }
static uint64_t za_frame_period(void) { return cap; }
enum { FG_ENGINE_AUTO, FG_ENGINE_DLSS };
static struct { int fg_engine; } g_settings;
static int dlss;
static int vk_dlssg_card(void) { return dlss; }  // (also after DLSS stopped)
static uint64_t mv_frame[2];
static float mv_vp[2][16];
''' + code + r'''
static int most(uint32_t mhz, bool synced, int f) { return g_display_any_mhz = mhz, g_display_mhz = synced ? mhz : 0, fixed = f, vk_fg_most(); }
static double rate(uint32_t mhz, bool synced, int n) {
    g_display_any_mhz = mhz, g_display_mhz = synced ? mhz : 0, fg_n = n;
    return 1e9 / (double)vk_fg_period();
}
// Frames that are done every ms +- jitter (and one hitch): the time between two shown ones with n of them for each, after the
// first 60. ready: 200 frames; hitch: ms on top of the 100th. The largest and the mean difference from ms / n
static void play(const char *what, double cap_ms, double ms, double jitter, double hitch, int n, double worst_ok, double mean_ok) {
    memset(&pace, 0, sizeof pace);
    cap = (uint64_t)(cap_ms * 1e6);
    double t = 1000, worst = 0, sum = 0, last = 0, delay = 0;
    int k = 0;
    for (int i = 0; i < 400; i++) {
        t += ms + jitter * (((i * 7919) % 201) / 100. - 1) + (i == 100 ? hitch : 0);
        double at = (double)batch_start((uint64_t)(t * 1e6)) / 1e6, step = (double)pace.period / 1e6 / n;
        for (int j = 0; j < n; j++, last = at + step * (j - 1)) {
            double gap = at + step * j - last, off = fabs(gap - ms / n);
            if (i >= 60 && (!hitch || i < 100 || i > 130)) worst = off > worst ? off : worst, sum += off, k++;
        }
        if (i >= 200) delay += at - t;
    }
    printf("%s: shown every %.2f ms, off by %.2f at most, %.2f on average; waits %.2f ms\n", what, ms / n, worst, sum / k, delay / 200);
    assert(worst <= worst_ok && sum / k <= mean_ok);
    assert(delay / 200 < jitter * 2 + 1);  // (nothing kept back for good)
}
static void camera(float m[16], const float at[3], float turn) {  // a camera at `at`, turned around the vertical
    float s = sinf(turn), c = cosf(turn), r[3] = {c, 0, -s}, u[3] = {0, 1, 0}, f[3] = {s, 0, c};
    for (int i = 0; i < 3; i++) m[i * 4] = 1.5f * r[i], m[i * 4 + 1] = 2.7f * u[i], m[i * 4 + 2] = 1e-5f * f[i], m[i * 4 + 3] = f[i];
    for (int k = 0; k < 4; k++) m[12 + k] = -(m[k] * at[0] + m[4 + k] * at[1] + m[8 + k] * at[2]);
    m[14] += 0.1f;
}
static uint64_t frame_no = 100;
static bool cut_to(float x, float turn) {
    float at[3] = {-660 + x, 2.1f, -870};
    mv_frame[1] = mv_frame[0], memcpy(mv_vp[1], mv_vp[0], sizeof mv_vp[0]);
    mv_frame[0] = ++frame_no, camera(mv_vp[0], at, turn);
    return vk_camera_cut(frame_no);
}
int main(void) {
    assert(most(0, false, 0) == 4 && most(165000, false, 0) == 4 && most(165000, true, 0) == 4 && most(144000, false, 0) == 4);
    assert(most(120000, true, 0) == 4 && most(120000, false, 0) == 3 && most(119880, true, 0) == 3 && most(119880, false, 0) == 3);
    assert(most(100000, false, 0) == 3 && most(90000, true, 0) == 3 && most(90000, false, 0) == 2 && most(75000, true, 0) == 2);
    for (int s = 0; s < 2; s++) assert(most(60000, s, 0) == 2 && most(59940, s, 0) == 2 && most(50000, s, 0) == 1);
    assert(most(60000, false, 60) == 1 && most(120000, false, 60) == 2 && most(119880, false, 60) == 2 && most(165000, false, 60) == 2);
    assert(most(240000, false, 60) == 4 && most(60000, false, 30) == 2 && most(165000, false, 30) == 4);
    // every count offered: the frames shown fit the display, and the game keeps its 30 (59.94 Hz waited for: 29.97)
    for (uint32_t mhz = 59500; mhz < 500000; mhz += 10)
        for (int s = 0; s < 2; s++)
            for (int n = most(mhz, s, 0); n > 1; n--) {
                double r = rate(mhz, s, n), hz = mhz / 1000.;
                assert(r * n < hz + 1e-3 || (!s && n == 2 && hz < 61.1));
                assert(r > 29.9999 || (s && n == 2 && r > 29.7));
                assert(s || r * n < hz * .985 || (n == 2 && hz < 61.1));  // (room for G-SYNC)
            }
    dlss = 1;                                                              // (a card whose DLSS makes 2x only)
    assert(most(165000, false, 0) == 4);
    g_settings.fg_engine = FG_ENGINE_DLSS;
    assert(most(165000, false, 0) == 2 && most(50000, false, 0) == 1);
    dlss = 0;                                                              // (chosen, but it doesn't run: the built-in one)
    assert(most(165000, false, 0) == 4);
    printf("165 Hz: %.2f fps at 2x, %.2f at 3x, waited for; %.2f and %.2f with G-SYNC\n", rate(165000, true, 2), rate(165000, true, 3),
           rate(165000, false, 2), rate(165000, false, 3));
    assert(fabs(rate(165000, true, 2) - 82.5) < .01 && fabs(rate(165000, true, 3) - 55) < .01 && fabs(rate(119880, true, 2) - 59.94) < .01);
    assert(fabs(rate(165000, false, 2) - 78.72) < .01 && fabs(rate(165000, false, 3) - 52.48) < .01);
    assert(fabs(rate(59940, true, 2) - 29.97) < .001 && fabs(rate(59940, false, 2) - 30) < .001 && fabs(rate(119880, true, 3) - 39.96) < .001);
    assert(fabs(rate(60000, false, 2) - 30) < .001 && fabs(rate(90000, false, 2) - 43.875) < .001 && fabs(rate(120000, false, 3) - 38.667) < .001);
    fg_n = 1;
    assert(!vk_fg_period());

    play("60 fps at the cap, 2x", 16.666667, 16.666667, .5, 0, 2, 1.1, .3);
    play("60 fps at the cap, 4x", 16.666667, 16.666667, .5, 0, 4, 1.1, .2);
    play("45 fps, cap 60, 2x", 16.666667, 22.2, 1, 0, 2, 3, .7);
    play("50 fps, cap 208 (480 Hz), 2x", 4.8, 20, .5, 0, 2, 1.5, .4);
    play("35 fps, cap 157 (360 Hz), 2x", 6.37, 28.5, .5, 0, 2, 1.5, .4);
    play("50 fps, cap 208, a load of 2 s", 4.8, 20, .5, 2000, 2, 1.5, .4);
    play("60 fps, a hitch of 80 ms", 16.666667, 16.666667, .5, 80, 2, 1.5, .3);

    float x = 0;
    assert(cut_to(0, 0));  // (no frame before it)
    for (int i = 0; i < 50; i++) assert(!cut_to(x += .3f, i * .1f));       // (running, turning by 6 degrees a frame)
    assert(cut_to(x += 5, 49 * .1f) && !cut_to(x += .3f, 49 * .1f));       // (a teleport, the view kept)
    assert(cut_to(x, 49 * .1f + .5f));                                     // (a cut to another direction)
    for (float v = .3f; v < 6; v *= 1.5f) assert(!cut_to(x += v, 5.4f));   // (getting faster and faster)
    frame_no++;
    assert(cut_to(x, 5.4f));                                               // (a frame without a scene between them)
    printf("ok\n");
    return 0;
}
'''

images = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define WAITING_AT(i, x) x
#define VK_NULL_HANDLE 0
typedef int VkResult;
enum { VK_SUCCESS, VK_NOT_READY, VK_TIMEOUT, VK_ERROR_DEVICE_LOST };
static struct { int dev, swapchain; } g_vk;
static struct { uint32_t image; } cur_frame;
static int acquire_sem[1], slot;
uint64_t g_blocked_ns, g_vk_frame_waits[4];
static bool swapchain_synced;
static uint64_t now_ns = 1000000000, locked_until, image_at;
static uint64_t plat_now_ns(void) { return now_ns; }
static void plat_sleep_until_ns(uint64_t t) { now_ns = t; }
static uint64_t za_frame_period(void) { return 16666667; }
static int vk_fg_n(void) { return 3; }
static bool vk_fg_lost(void) { return false; }
static bool rq_stopping(void) { return false; }
static void rq_watch(const char *w, uint32_t i) {}
static void SDL_DelayNS(uint64_t ns) { now_ns += ns; }
static void vk_rfx_lock(void) { if (now_ns < locked_until) now_ns = locked_until; }
static void vk_rfx_unlock(void) {}
static VkResult vkAcquireNextImageKHR(int d, int s, uint64_t t, int sem, int f, uint32_t *i) { return now_ns < image_at ? VK_NOT_READY : VK_SUCCESS; }
''' + '\n'.join((
    cut(pacing, 'static bool za_resync;', '\n// vi.c').split('uint64_t za_frame_period(void)')[0],
    cut(pacing, 'void za_pace_wait(void) {', '\n}\n'),
    cut(device, 'static VkResult acquire_image(void) {', '\n}\n'))) + r'''
// a frame, with a window image that comes free after `image` ms and a lock held for `lock` ms: when the next one starts
static double frame(double lock, double image) {
    uint64_t start = now_ns;
    locked_until = now_ns + (uint64_t)(lock * 1e6), image_at = now_ns + (uint64_t)(image * 1e6);
    acquire_image(), za_pace_wait();
    return (double)(now_ns - start) / 1e6;
}
static void waits(const char *what, double lock, double image, double takes, double then) {
    for (int i = 0; i < 5; i++) frame(0, 0);
    double a = frame(lock, image), b = frame(0, 0), c = frame(0, 0);
    printf("%s: frames of %.1f, %.1f and %.1f ms\n", what, a, b, c);
    assert(a > takes - .3 && a < takes + .3 && b > then - .1 && b < then + .1 && c > 16.6 && c < 16.7);
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // later by the wait, a quarter of a frame at most, and nothing caught up
    waits("no image free for 25 ms", 0, 25, 25 + 16.67 / 4, 16.67);
    waits("no image free for 10 ms", 0, 10, 16.67 * 1.25, 16.67);
    waits("no image free for 1 ms", 0, 1, 16.67, 16.67);
    // a present that sleeps with the lock: caught up as ever, unless it is the display that it waits for
    waits("the lock held for 25 ms", 25, 0, 25, 2 * 16.67 - 25);
    swapchain_synced = true;
    now_ns += 2000000000;
    waits("the lock held for 25 ms, vsync on", 25, 0, 25 + 16.67 / 4, 16.67);
    // waits that never end aren't for the images still to be shown: 100 ms later in all, then 1 % of the time
    double all = 0;
    for (int i = 0; i < 200; i++) all += frame(8, 0) - 16.666667;
    printf("the lock held for 8 ms of every frame, vsync on: %.1f ms later after 200\n", all);
    assert(all > 50 && all < 100 + 2 * 16.67 + 5);
    printf("ok\n");
    return 0;
}
'''


def expression(start):  # (of a shader, as C)
    return cut(glsl, start, ';')[len(start):-1].replace('uint(', '(unsigned)(').replace(' int(', ' (int)(')


carry = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
typedef struct { int x, y; } ivec2;
static float clamp(float x, float lo, float hi) { return fminf(fmaxf(x, lo), hi); }
static unsigned key(float z, ivec2 blk, ivec2 cells) {
    struct { float z; } m = {z};
    return ''' + expression('uint key =') + r''';
}
static ivec2 block(unsigned most, ivec2 cells) {
    int blk = ''' + expression('int blk =') + r''';
    return (ivec2){blk % (cells.x * 2), blk / (cells.x * 2)};
}
int main(void) {
    static const int sizes[][2] = {{960, 540}, {1920, 1080}, {3840, 2160}, {5120, 2160}, {7680, 4320}};
    for (int s = 0; s < 5; s++) {
        ivec2 cells = {(sizes[s][0] + 7) / 8, (sizes[s][1] + 7) / 8}, first = {0, 0}, last = {cells.x * 2 - 1, cells.y * 2 - 1};
        for (float z = 1.6e-5f; z < .98f; z *= 1.012f) {  // (0.1 / z: from 10 cm to 6 km away)
            assert(key(z, first, cells) > 0 && key(z * 1.012f, first, cells) > key(z, last, cells));
            for (int i = 0; i < 1000; i++) {
                ivec2 at = {i * 7919 % (cells.x * 2), i * 104729 % (cells.y * 2)}, b = block(key(z, at, cells), cells);
                assert(b.x == at.x && b.y == at.y);
            }
        }
        assert(block(key(1, last, cells), cells).x == last.x && block(key(1, last, cells), cells).y == last.y);
    }
    printf("the nearest of what is carried to a made frame is kept, up to 7680x4320\nok\n");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    for name, text in (('framegen', harness), ('images', images), ('carry', carry)):
        src = Path(d) / (name + '.c')
        src.write_text(text, encoding='utf-8')
        exe = Path(d) / (name + ('.exe' if os.name == 'nt' else ''))
        subprocess.run(shlex.split(os.environ.get('CC', 'clang')) + ['-std=gnu11', '-O1', '-Wall', str(src), '-lm', '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print('PASS: room for the display, frame rates, pacing, camera cuts, window images and carried motion of frame generation')
