// Test of the shader translator's image writes by handle, SUST.B and SURED.B (runtime/nvn/maxwell/translate.c emit_image).
//
// Each case is a small fragment program written for this test. First what the translator found is checked: which images
// (ShaderInfo.img), and that everything it can't be sure of is dropped with the rest of the shader intact. Then its GLSL
// body and the image helpers it calls are written into a C++ file with stand-ins for the GLSL they use, run on the CPU
// against small images, and the texels compared; as is pack11 (float to R11G11B10F) for every value of the format and
// many between. tools/test_translate_images.sh drives it.
//
// usage: test_translate_images <out.cpp>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/maxwell/shader.h"
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; }  // (rt_grow, out of memory)
void rt_fatal_trace(void) { abort(); }

#define PT_GUARD (7ull << 16)  // @PT
#define NOP 0x50b0000000070f00ull
#define EXIT 0xe30000000007000full
#define RZ 255

static uint64_t mov32i(int d, uint32_t v) { return 0x0100000000000000ull | (uint64_t)v << 20 | 0xFull << 12 | PT_GUARD | (uint64_t)d; }

// MOV Rd, c[idx][off] (the images' handles: c[2][0x120 + 8 * slot])
static uint64_t movc(int d, int idx, uint32_t off) {
    return 0x4c98000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)(off / 4) << 20 | (uint64_t)idx << 34 | 0xFull << 39;
}

// SUST.B: texel Rd.., x y (layer) Ra.., handle Rh; mask 15 rgba; dim 3 2D, 4 2D array
static uint64_t sust(int d, int a, int h, int dim, int mask) {
    return 0xeb20000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)mask << 20 | (uint64_t)dim << 33 | (uint64_t)h << 39;
}

// SURED.B: the same with an operation (0 add, 1 min, 2 max, 5 and, 6 or, 7 xor) and a data type (0 U32)
static uint64_t sured(int d, int a, int h, int dim, int op, int type) {
    return 0xeb50000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | (uint64_t)type << 20 | (uint64_t)op << 24 |
           (uint64_t)dim << 33 | (uint64_t)h << 39;
}

// ISETP.LT.U32 Pp, Ra, Rb
static uint64_t isetp(int p, int a, int b) {
    return 0x5b60000000000000ull | PT_GUARD | 7 | (uint64_t)p << 3 | (uint64_t)a << 8 | (uint64_t)b << 20 | 7ull << 39 | 1ull << 49;
}

// What writes more than one register: LDC.64 (Rd, Rd+1), TEXS 2D rgba (Rd, Rd+1, Re, Re+1), TEX 2D rgba (Rd..Rd+3)
static uint64_t ldc64(int d) { return 0xef90000000000000ull | PT_GUARD | (uint64_t)d | 255ull << 8 | 3ull << 36 | 5ull << 48; }
static uint64_t texs(int d, int e) {
    return 0xd000000000000000ull | PT_GUARD | (uint64_t)d | 20ull << 8 | 21ull << 20 | (uint64_t)e << 28 | 8ull << 36 | 4ull << 50 | 1ull << 53;
}
static uint64_t tex(int d) { return 0xc038000000000000ull | PT_GUARD | (uint64_t)d | 20ull << 8 | 255ull << 20 | 1ull << 28 | 15ull << 31 | 8ull << 36; }

// LDG.U32 Rd, g[Ra, Ra+1]
static uint64_t ldg(int d, int a) { return 0xeed0000000000000ull | PT_GUARD | (uint64_t)d | (uint64_t)a << 8 | 1ull << 45 | 4ull << 48; }

static uint64_t bra(int skip) { return 0xe240000000000000ull | PT_GUARD | (uint64_t)(skip * 8) << 20 | 0xF; }  // (words, scheduling ones too)
static uint64_t guard(uint64_t w, int p) { return (w & ~(15ull << 16)) | (uint64_t)p << 16; }  // (8 + p: @!Pp)

// The images: 4 x 3 x 2 texels of 100. fmt: ShaderInfo's IMG_*, IMG_NONE one that can't be written
typedef struct {
    const char *name;
    int nimg, slot[2];         // expected images
    int fmt, x, y, layer;      // the first one's format, and the texel that must have changed (x < 0: none)
    uint32_t want;
    uint64_t insn[14];
} Case;

#define XYL(x, y, l) mov32i(4, x), mov32i(5, y), mov32i(6, l)
#define F1 0x3F800000u  // 1.0f
static const Case *cases(int *n) {
    static Case c[48];
    int k = 0;
#define CASE(nm, ...) c[k++] = (Case){nm, __VA_ARGS__}
    CASE("SUST raw", 1, {2}, IMG_RAW32, 3, 2, 1, 77, {XYL(3, 2, 1), mov32i(8, 77), movc(3, 2, 0x130), sust(8, 4, 3, 4, 15)});
    CASE("SUST raw, 2D: layer 0", 1, {0}, IMG_RAW32, 1, 2, 0, 77, {XYL(1, 2, 1), mov32i(8, 77), movc(3, 2, 0x120), sust(8, 4, 3, 3, 15)});
    CASE("SUST R11G11B10F", 1, {1}, IMG_R11G11B10F, 0, 1, 1, 0x3C0u | 0x380u << 11 | 0x200u << 22,
         {XYL(0, 1, 1), mov32i(8, F1), mov32i(9, 0x3F000000u), mov32i(10, 0x40000000u), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15)});
    CASE("SUST to nothing writable", 1, {1}, IMG_NONE, -1, 0, 0, 0, {XYL(0, 1, 1), mov32i(8, 77), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15)});
    CASE("SUST outside: x", 1, {1}, IMG_RAW32, -1, 0, 0, 0, {XYL(4, 1, 1), mov32i(8, 77), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15)});
    CASE("SUST outside: y -1", 1, {1}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, ~0u, 1), mov32i(8, 77), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15)});
    CASE("SUST outside: layer", 1, {1}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 2), mov32i(8, 77), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15)});
    CASE("SURED.ADD", 1, {1}, IMG_RAW32, 0, 1, 1, 177, {XYL(0, 1, 1), mov32i(8, 77), movc(3, 2, 0x128), sured(8, 4, 3, 4, 0, 0)});
    CASE("SURED.MIN", 1, {1}, IMG_RAW32, 0, 1, 1, 77, {XYL(0, 1, 1), mov32i(8, 77), movc(3, 2, 0x128), sured(8, 4, 3, 4, 1, 0)});
    CASE("SURED.MAX", 1, {1}, IMG_RAW32, 0, 1, 1, 0x80000000u, {XYL(0, 1, 1), mov32i(8, 0x80000000u), movc(3, 2, 0x128), sured(8, 4, 3, 4, 2, 0)});
    CASE("SURED.MAX, smaller", 1, {1}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), mov32i(8, 77), movc(3, 2, 0x128), sured(8, 4, 3, 4, 2, 0)});
    CASE("SURED on R11G11B10F", 1, {1}, IMG_R11G11B10F, -1, 0, 0, 0, {XYL(0, 1, 1), mov32i(8, 200), movc(3, 2, 0x128), sured(8, 4, 3, 4, 2, 0)});
    // a handle register used again, by an instruction before the store that doesn't write it and one that does
    CASE("handle behind another write", 1, {1}, IMG_RAW32, 0, 1, 1, 77, {XYL(0, 1, 1), movc(3, 2, 0x128), mov32i(8, 77), mov32i(2, 1), sust(8, 4, 3, 4, 15)});
    CASE("the same image twice", 1, {1}, IMG_RAW32, 0, 1, 1, 154, {XYL(0, 1, 1), mov32i(8, 77), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15), sured(8, 4, 3, 4, 0, 0)});
    CASE("two images", 2, {1, 7}, IMG_RAW32, 0, 1, 1, 77, {XYL(0, 1, 1), mov32i(8, 77), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15), movc(3, 2, 0x158), sust(8, 4, 3, 4, 15)});
    // under the store's own predicate, 0 < 1; another one set in between
    CASE("handle under the store's predicate", 1, {1}, IMG_RAW32, 0, 1, 1, 77,
         {XYL(0, 1, 1), mov32i(8, 77), isetp(1, 4, 5), guard(movc(3, 2, 0x128), 1), isetp(2, 5, 4), guard(sust(8, 4, 3, 4, 15), 1)});
    // dropped: the handle isn't known for certain, or the form isn't one that is translated
    CASE("handle overwritten", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), mov32i(3, 5), sust(8, 4, 3, 4, 15)});
    CASE("handle under a predicate", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), guard(movc(3, 2, 0x128), 1), sust(8, 4, 3, 4, 15)});
    CASE("handle under the opposite predicate", 0, {0}, IMG_RAW32, -1, 0, 0, 0,
         {XYL(0, 1, 1), isetp(1, 4, 5), guard(movc(3, 2, 0x128), 9), guard(sust(8, 4, 3, 4, 15), 1)});
    CASE("predicate set after the handle", 0, {0}, IMG_RAW32, -1, 0, 0, 0,
         {XYL(0, 1, 1), movc(3, 2, 0x120), isetp(1, 5, 4), guard(movc(3, 2, 0x128), 1), isetp(1, 4, 5), guard(sust(8, 4, 3, 4, 15), 1)});
    CASE("handle overwritten by LDC.64", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), ldc64(2), sust(8, 4, 3, 4, 15)});
    CASE("handle overwritten by TEXS", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), texs(10, 2), sust(8, 4, 3, 4, 15)});
    CASE("handle overwritten by TEX", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), tex(0), sust(8, 4, 3, 4, 15)});
    CASE("handle behind a jump's target", 0, {0}, IMG_RAW32, -1, 0, 0, 0,
         {XYL(0, 1, 1), movc(3, 2, 0x128), guard(bra(2), 1), mov32i(2, 1), sust(8, 4, 3, 4, 15)});
    CASE("handle of another place", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x118), sust(8, 4, 3, 4, 15)});
    CASE("handle past the eighth slot", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x160), sust(8, 4, 3, 4, 15)});
    CASE("half a handle", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x12c), sust(8, 4, 3, 4, 15)});
    CASE("handle of another buffer", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 3, 0x128), sust(8, 4, 3, 4, 15)});
    CASE("no handle", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), sust(8, 4, 3, 4, 15)});
    CASE("SUST with a mask", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), sust(8, 4, 3, 4, 7)});
    CASE("SUST 3D", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), sust(8, 4, 3, 5, 15)});
    CASE("SUST clamped", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), sust(8, 4, 3, 4, 15) | 1ull << 49});
    CASE("SURED with x in bytes", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), sured(8, 4, 3, 4, 2, 0) | 1ull << 23});
    CASE("SURED S32", 0, {0}, IMG_RAW32, -1, 0, 0, 0, {XYL(0, 1, 1), movc(3, 2, 0x128), sured(8, 4, 3, 4, 2, 1)});
#undef CASE
    *n = k;
    return c;
}

// (xyz, xy: swizzles as calls)
static const char prelude[] =
    "#include <cmath>\n#include <cstdint>\n#include <cstdio>\n#include <cstring>\n#include <initializer_list>\n"
    "typedef uint32_t uint;\n"
    "#define xyz xyz_()\n#define xy xy_()\n"
    "struct bvec3 { bool x, y, z; };\n"
    "struct vec2 { float x, y; vec2(float a, float b) : x(a), y(b) {} };\n"
    "struct vec3 { float x, y, z; vec3(float a, float b, float c) : x(a), y(b), z(c) {} explicit vec3(float a) : x(a), y(a), z(a) {}\n"
    "  vec2 xy_() const { return {x, y}; } };\n"
    "struct vec4 { float x, y, z, w; vec3 xyz_() const { return {x, y, z}; } };\n"
    "struct uvec3 { uint x, y, z; uvec3(uint a, uint b, uint c) : x(a), y(b), z(c) {} explicit uvec3(vec3 v) : x(uint(v.x)), y(uint(v.y)), z(uint(v.z)) {} };\n"
    "struct uvec4 { uint x, y, z, w; uvec4(uint a, uint b, uint c, uint d) : x(a), y(b), z(c), w(d) {} explicit uvec4(uint a) : x(a), y(a), z(a), w(a) {} };\n"
    "struct ivec3 { int x, y, z; ivec3(uint a, uint b, uint c) : x(int(a)), y(int(b)), z(int(c)) {} explicit ivec3(uvec3 v) : ivec3(v.x, v.y, v.z) {} };\n"
    "static bvec3 lessThan(uvec3 a, uvec3 b) { return {a.x < b.x, a.y < b.y, a.z < b.z}; }\n"
    "static bvec3 greaterThan(vec3 a, vec3 b) { return {a.x > b.x, a.y > b.y, a.z > b.z}; }\n"
    "static bool all(bvec3 b) { return b.x && b.y && b.z; }\n"
    "static vec3 mix(vec3 a, vec3 b, bvec3 t) { return {t.x ? b.x : a.x, t.y ? b.y : a.y, t.z ? b.z : a.z}; }\n"
    "static float min(float a, float b) { return b < a ? b : a; }\n"
    "static vec3 min(vec3 a, vec3 b) { return {min(a.x, b.x), min(a.y, b.y), min(a.z, b.z)}; }\n"
    "static uint min(uint a, uint b) { return b < a ? b : a; }\n"
    "static uint packHalf2x16(vec2 v) { _Float16 h[2] = {(_Float16)v.x, (_Float16)v.y}; uint r; memcpy(&r, h, 4); return r; }\n"
    "static vec4 stc(uvec4 v) { vec4 f; memcpy(&f, &v, 16); return f; }\n"
    "static vec4 rscale[65];\n"
    "static uint cb2[256][4], cb3[256][4];\n"
    "struct Image { uint t[2][3][4]; };\n"
    "static Image img0, img1;\n"
    "static int fails;\n"
    // (the helpers must keep every access inside: here it would be a fault)
    "static uint &texel(Image &i, ivec3 p) { static uint none; if (p.x < 0 || p.x > 3 || p.y < 0 || p.y > 2 || p.z < 0 || p.z > 1) { printf(\"FAIL access outside\\n\"); fails++; return none; } return i.t[p.z][p.y][p.x]; }\n"
    "static void imageStore(Image &i, ivec3 p, uvec4 v) { texel(i, p) = v.x; }\n"
    "static void imageAtomicAdd(Image &i, ivec3 p, uint v) { texel(i, p) += v; }\n"
    "static void imageAtomicMin(Image &i, ivec3 p, uint v) { uint &t = texel(i, p); t = min(t, v); }\n"
    "static void imageAtomicMax(Image &i, ivec3 p, uint v) { uint &t = texel(i, p); t = t < v ? v : t; }\n"
    "static void begin(float fmt) { rscale[40] = {4, 3, 2, fmt}; rscale[41] = {4, 3, 2, fmt}; for (Image *i : {&img0, &img1}) for (auto &l : i->t) for (auto &r : l) for (uint &t : r) t = 100; }\n"
    "static void check(const char *name, const Image &i, int x, int y, int l, uint want) {\n"
    "    for (int c = 0; c < 2; c++) for (int b = 0; b < 3; b++) for (int a = 0; a < 4; a++) {\n"
    "        uint w = a == x && b == y && c == l ? want : 100u;\n"
    "        if (i.t[c][b][a] != w) { printf(\"FAIL %s: texel %d %d %d is 0x%08x, not 0x%08x\\n\", name, a, b, c, i.t[c][b][a], w); fails++; }\n"
    "    }\n"
    "}\n"
    // a code of an unsigned float with 5 exponent and m mantissa bits
    "static float decode(uint c, int m) { uint e = c >> m, f = c & ((1u << m) - 1); return e ? ldexpf(1.0f + ldexpf((float)f, -m), (int)e - 15) : ldexpf((float)f, -14 - m); }\n"
    "static uint channel(uint p, int i) { return i == 0 ? p & 0x7FFu : i == 1 ? p >> 11 & 0x7FFu : p >> 22; }\n";

static const char pack_test[] =
    "static void pack_test() {\n"
    "    for (int i = 0; i < 3; i++) {\n"
    "        int m = i == 2 ? 5 : 6;\n"
    "        uint top = (31u << m) - 1;\n"
    "        auto pack = [&](float f) { uint p = pack11(vec3(i == 0 ? f : 0.0f, i == 1 ? f : 0.0f, i == 2 ? f : 0.0f));\n"
    "            for (int o = 0; o < 3; o++) if (o != i && channel(p, o)) { printf(\"FAIL pack11: channel %d in %d\\n\", i, o); fails++; }\n"
    "            return channel(p, i); };\n"
    "        auto expect = [&](float f, uint lo, uint hi) { uint g = pack(f); if (g < lo || g > hi) { printf(\"FAIL pack11 channel %d: %g gives 0x%x, not 0x%x\\n\", i, f, g, lo); fails++; } };\n"
    "        for (uint c = 0; c <= top; c++) {\n"
    "            float a = decode(c, m), b = decode(c + 1, m);\n"
    "            expect(a, c, c);\n"
    "            if (c < top) expect(a + (b - a) * 0.45f, c, c), expect(a + (b - a) * 0.55f, c + 1, c + 1), expect((a + b) / 2, c, c + 1);\n"
    "        }\n"
    "        expect(-1.0f, 0, 0), expect(-INFINITY, 0, 0), expect(NAN, 0, 0);\n"
    "        expect(65535.0f, top, top), expect(1e30f, top, top), expect(INFINITY, top, top);\n"
    "    }\n"
    "}\n";

static ShaderInfo *translate(const Case *c, int glsl, int stage) {
    uint64_t prog[0x80 / 8 + 24] = {0};
    ((uint8_t *)prog)[0x30 + 0x48] = 0xF;  // (the program header: color target 0 written)
    int m = stage == STAGE_COMPUTE ? 0 : 0x80 / 8, base = m;
    for (const uint64_t *w = c->insn; *w; w++) {
        if ((m - base) % 4 == 0) prog[m++] = 0;  // scheduling word
        prog[m++] = *w;
    }
    if ((m - base) % 4 == 0) prog[m++] = 0;
    prog[m++] = EXIT;
    while ((m - base) % 4) prog[m++] = NOP;
    ShaderKey key = {0};
    key.glsl = glsl;
    return maxwell_translate((const uint8_t *)prog, (size_t)m * 8, stage, &key);
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: %s <out.cpp>\n", argv[0]); return 2; }
    FILE *o = fopen(argv[1], "w");
    if (!o) { perror(argv[1]); return 2; }
    fputs(prelude, o);
    int n, bad = 0;
    const Case *cs = cases(&n);
#define FAIL(...) (printf("FAIL %s: ", cs[i].name), printf(__VA_ARGS__), printf("\n"), bad++)
    for (int i = 0; i < n; i++) {
        ShaderInfo *s = translate(&cs[i], 1, STAGE_FRAGMENT);
        if (!s->msl) { FAIL("translation: %s", s->error); maxwell_free(s); continue; }
        if (s->nimg != cs[i].nimg) FAIL("%d images, not %d", s->nimg, cs[i].nimg);
        for (int k = 0; k < s->nimg && k < 2; k++) if (s->img[k] != cs[i].slot[k]) FAIL("image %d is slot %d, not %d", k, s->img[k], cs[i].slot[k]);
        if (!strstr(s->msl, "surface store dropped") != (cs[i].nimg > 0)) FAIL("%s", cs[i].nimg ? "dropped" : "not dropped");
        if (!s->nimg) { maxwell_free(s); continue; }  // (nothing to run)
        const char *h = strstr(s->msl, "uint pack11("), *he = h ? strstr(h, "void main() {") : NULL;
        const char *b = strstr(s->msl, "void main() {"), *e = b ? strstr(b, "  } while (false);") : NULL;
        if (!b || !e || !he) { FAIL("unexpected layout"); maxwell_free(s); continue; }
        fprintf(o, "namespace case%d {\n", i);
        for (const char *l = h; l < he; l = strchr(l, '\n') + 1) {  // (the helpers, without the images' declarations)
            bool decl = !strncmp(l, "layout(", 7), fn = !strncmp(l, "uint pack11", 11) || !strncmp(l, "  ", 2) || !strncmp(l, "bool imgin", 10) || !strncmp(l, "void imgst", 10);
            if (!decl && !fn) break;
            if (fn) fprintf(o, "%.*s\n", (int)(strchr(l, '\n') - l), l);
        }
        if (i == 0) fputs(pack_test, o);
        fprintf(o, "static void run() %.*s  } while (false);\n}\n}\n", (int)(e - b) - 12, b + 12);
        maxwell_free(s);
    }
    // a shader that reads the game's memory in lazy chunks gets early fragment tests, unless it writes an image
    maxwell_gmem_base = 0x100000000ull, maxwell_gmem_size = 1ull << 30, maxwell_gmem_lazy = true, maxwell_gmem_chunk_shift = 21;
    for (int i = 0; i < 2; i++) {
        const Case c = {"early fragment tests", .insn = {mov32i(4, 0), mov32i(5, 1), ldg(8, 4), movc(3, 2, 0x128), i ? sust(8, 4, 3, 4, 15) : NOP}};
        ShaderInfo *s = translate(&c, 1, STAGE_FRAGMENT);
        if (!s->msl || s->nimg != i || !strstr(s->msl, "early_fragment_tests") != i)
            printf("FAIL %s %s an image write: %s\n", c.name, i ? "with" : "without", s->msl ? "wrong" : s->error), bad++;
        maxwell_free(s);
    }
    maxwell_gmem_lazy = false, maxwell_gmem_base = maxwell_gmem_size = 0, maxwell_gmem_chunk_shift = 0;
    for (int i = 0; i < n; i++) {
        // not in the other stages, not in MSL, not where the device can't: dropped, and the shader still there
        for (int k = 0; k < 4; k++) {
            maxwell_image_stores = k != 3;
            ShaderInfo *s = translate(&cs[i], k != 2, k == 0 ? STAGE_VERTEX : k == 1 ? STAGE_COMPUTE : STAGE_FRAGMENT);
            if (!s->msl || s->nimg || !strstr(s->msl, "surface store dropped")) FAIL("not dropped in %s", (const char *[]){"a vertex shader", "a compute shader", "MSL", "a device without"}[k]);
            maxwell_free(s);
        }
        maxwell_image_stores = true;
    }
    fprintf(o, "int main() {\n    case0::pack_test();\n");
    for (int i = 0; i < n; i++) if (cs[i].nimg)
        fprintf(o, "    begin(%d); case%d::run(); check(\"%s\", img0, %d, %d, %d, 0x%08xu);%s\n", cs[i].fmt, i, cs[i].name, cs[i].x, cs[i].y,
                cs[i].layer, cs[i].want, cs[i].nimg == 2 ? " check(\"the second image\", img1, 0, 1, 1, 77u);" : "");
    fprintf(o, "    printf(\"%d cases, %%d failures\\n\", fails);\n    return fails != 0;\n}\n", n);
    fclose(o);
    return bad != 0;
}
