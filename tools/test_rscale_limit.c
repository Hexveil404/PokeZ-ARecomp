// How far a lookup in a partly drawn image goes (Dynamic resolution): the CPU's rows (runtime/nvn/vulkan/rscale_limit.h) and the
// fragment shader that uses them (runtime/nvn/maxwell/translate.c). No game, no GPU.
// Build + run: tools/test_rscale_limit.sh
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/maxwell/shader.h"
#include "../runtime/nvn/vulkan/rscale_limit.h"
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; }  // (rt_grow, out of memory)
void rt_fatal_trace(void) { abort(); }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 20) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// The shader's uvs() (translate.c glsl_limits), one side
static float uvs(float uv, float part, float lim, float z) { const float m = uv * part; return z != 0 ? (m < lim ? m : lim) : uv; }
// The furthest texels a lookup at coordinate c of an image takes in: nearest, and with a linear filter
static int nearest(float c, uint32_t size) { return (int)floor((double)c * size); }
static int linear(float c, uint32_t size) { return (int)floor((double)c * size - 0.5) + 1; }

static float rows[RSCALE_LIMITS][4];
static int set(const float (*part)[2], const uint32_t (*size)[2], int n) {
    memset(rows, 0x55, sizeof rows);  // (rows that aren't written stand out)
    return rscale_limits(rows, part, size, n);
}
static bool untouched(int t) { uint32_t u[4]; memcpy(u, rows[t], 16); return u[0] == 0x55555555 && u[3] == 0x55555555; }

static void one_side(uint32_t size, uint32_t drawn) {  // drawn: texels
    const float part = (float)drawn / (float)size, lim = rscale_limit(part, size);
    CHECK(lim > 0 && lim < part, "size %u, drawn %u: limit %g", size, drawn, lim);
    CHECK((double)lim * size > drawn - 0.51, "size %u, drawn %u: the limit %g cuts off more than half a texel", size, drawn, lim);
    // the coordinate 1 and one far past it end at the last drawn texel, neither before nor behind it
    for (int k = 0; k < 2; k++) {
        const float c = uvs(k ? 7.5f : 1.0f, part, lim, 1);
        CHECK(nearest(c, size) == (int)drawn - 1, "size %u, drawn %u: the nearest texel is %d", size, drawn, nearest(c, size));
        CHECK(linear(c, size) <= (int)drawn - 1, "size %u, drawn %u: a linear filter reads texel %d", size, drawn, linear(c, size));
    }
    // the centre of the last drawn texel but one stays where it is
    if (drawn > 1) {
        const float uv = ((float)drawn - 1.5f) / (float)drawn;
        CHECK(uvs(uv, part, lim, 1) == uv * part, "size %u, drawn %u: a coordinate inside was moved", size, drawn);
    }
}

// TEXS r<d>, r<d + 1>, r<e>, r<e + 1> = texture <index>, 2D, at (r<a>, r<b>), all four components
#define TEXS(d, a, b, e, index) (0xd800000000070000ull | 1ull << 53 | 4ull << 50 | (uint64_t)(index) << 36 | (uint64_t)(e) << 28 | (uint64_t)(b) << 20 | (a) << 8 | (d))

// Two lookups in a fragment shader: each goes with its own slot's rows, and the table is long enough for them
static void translation(void) {
    static uint8_t code[0x80 + 0x400];
    uint64_t *w = (uint64_t *)(code + 0x80);
    *(uint32_t *)(code + 0x30 + 0x48) = 0xF;  // (writes colour 0)
    w[1] = TEXS(4, 0, 1, 6, 8), w[2] = TEXS(0, 4, 5, 2, 10), w[3] = 0xe30000000007000full;  // (EXIT)
    ShaderKey key = {.glsl = 1};
    ShaderInfo *s = maxwell_translate(code, sizeof code, STAGE_FRAGMENT, &key);
    CHECK(s && s->msl, "no translation: %s", s ? s->error : "");
    if (!s || !s->msl) return;
    CHECK(s->ntex == 2, "%d textures", s->ntex);
    char want[64];
    for (int t = 0; t < 2; t++) {
        snprintf(want, sizeof want, "rscale[%d], rscale[%d])", 1 + t, RSCALE_LIMIT + t);
        CHECK(strstr(s->msl, want), "slot %d's lookup has no \"%s\"", t, want);
    }
    snprintf(want, sizeof want, "vec4 rscale[%d];", RSCALE_ROWS);
    CHECK(strstr(s->msl, want), "the table isn't \"%s\"", want);
    CHECK(strstr(s->msl, "vec2 uvs(vec2 uv, vec4 rs, vec4 lim) { return mix(uv, min(uv * rs.zw, lim.xy), bvec2(lim.z != 0.0f)); }"),
          "uvs() isn't the one this test has");
    maxwell_free(s);
}

int main(void) {
    // every image whole: no row is written
    const float whole[3][2] = {{1, 1}, {1, 1}, {1, 1}};
    const uint32_t sizes[3][2] = {{1920, 1080}, {1, 1}, {1919, 1081}};
    CHECK(set(whole, sizes, 3) == 0 && untouched(0) && untouched(1) && untouched(2), "rows of whole images were written");
    CHECK(set(whole, sizes, 0) == 0, "no textures");
    CHECK(uvs(1.75f, 1, 0, 0) == 1.75f, "a whole image's coordinate (it may repeat) was moved");

    // two images drawn to different parts, a whole one between them, and one that is only narrower
    const float part[4][2] = {{0.5f, 0.5f}, {1, 1}, {0.7f, 0.35f}, {0.25f, 1}};
    const uint32_t size[4][2] = {{1920, 1080}, {256, 256}, {1919, 1081}, {64, 64}};
    CHECK(set(part, size, 4) == 4 && untouched(4), "how many rows were written");
    for (int t = 0; t < 4; t++)
        for (int k = 0; k < 2; k++) {
            const float want = t == 1 ? 0 : rscale_limit(part[t][k], size[t][k]);
            CHECK(rows[t][k] == want && rows[t][2] == (t == 1 ? 0 : 1) && rows[t][3] == 0, "slot %d, side %d: %g, not %g", t, k, rows[t][k], want);
        }
    CHECK(nearest(rows[0][0], 1920) == 959 && nearest(rows[2][0], 1919) == 1342 && nearest(rows[2][1], 1081) == 377, "the last texels of two parts");
    CHECK(nearest(uvs(1, 1, rows[3][1], 1), 64) == 63, "a side that is drawn whole beside one that isn't");

    // every size, odd ones too, and every number of drawn texels, from 1
    for (uint32_t n = 1; n <= 2048; n++) for (uint32_t d = 1; d < n; d++) one_side(n, d);
    for (uint32_t n = 2049; n <= 8192; n += 61) for (uint32_t d = 1; d < n; d += 7) one_side(n, d);
    CHECK(nearest(uvs(1, 0.5f, rscale_limit(0.5f, 1), 1), 1) == 0, "an image of one texel");
    CHECK(isfinite(rscale_limit(0.5f, 0)), "an image without a size");

    // The water's reflection draws the lighting again with images of half the size in the same slots (exec.c planar_light): 960
    // wide with a part of 0.54 has 518 drawn texels. The limit of the original's 1920 would end in texel 518, the first undrawn one
    CHECK(nearest(uvs(1, 0.54f, rscale_limit(0.54f, 960), 1), 960) == 517, "the half-size image's own limit");
    CHECK(nearest(uvs(1, 0.54f, rscale_limit(0.54f, 1920), 1), 960) == 518, "(this test's example shows nothing any more)");

    translation();
    if (fails) printf("%d checks failed\n", fails);
    else printf("ok\n");
    return fails != 0;
}
