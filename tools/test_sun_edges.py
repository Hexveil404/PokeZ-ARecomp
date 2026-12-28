#!/usr/bin/env python3
"""The sun shadow mask's enlarging (edge_ in runtime/nvn/vulkan/exec.c) on made-up pictures. No game files, no GPU.

The shader's own text is taken from exec.c and compiled as C++ (clang's vectors have GLSL's swizzles), so what is tested is
what ships. Checked at several render scales, with the half-size depth holding either corner of its 2x2 pixels (which one
is up to the GPU's rounding): a shadow's edge on ground seen at a low angle is as smooth as plain bilinear, nothing leaks
across a silhouette, and a pixel with the same mask all around gets exactly that. The game's own weights have to show teeth.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = open(os.path.join(HERE, '..', 'runtime', 'nvn', 'vulkan', 'exec.c'), encoding='utf-8').read()


def shader(raw=False):
    at = SRC.index('static const char edge_glsl[] =')
    text = ''
    for line in SRC[at:SRC.index('static bool contact_patch', at)].split('\n')[1:]:
        m = re.match(r'\s*"((?:[^"\\]|\\.)*)"', line)
        if m:
            text += m.group(1).replace('\\n', '\n')
    assert text.count('%d') == 6, 'edge_glsl takes six texture numbers'
    text = text % (3, 3, 3, 3, 0, 0)  # (the mask t3, the half-size depth t0, the depth t1)
    if raw:
        return text
    text = re.sub(r'(?<![\w.])(\d+\.\d*(?:e-?\d+)?|\d+e-?\d+)(?![\w.])', r'\1f', text)
    return re.sub(r'\b(i?vec[24])\(', r'mk_\1(', text)


CPP = r'''
#include <cmath>
#include <cstdio>
#include <vector>
typedef float vec2 __attribute__((ext_vector_type(2)));
typedef float vec4 __attribute__((ext_vector_type(4)));
typedef int ivec2 __attribute__((ext_vector_type(2)));
static vec2 mk_vec2(float a) { return (vec2){a, a}; }
static vec2 mk_vec2(float a, float b) { return (vec2){a, b}; }
static vec2 mk_vec2(ivec2 a) { return (vec2){(float)a.x, (float)a.y}; }
static vec4 mk_vec4(float a) { return (vec4){a, a, a, a}; }
static vec4 mk_vec4(float a, float b, float c, float d) { return (vec4){a, b, c, d}; }
static ivec2 mk_ivec2(int a) { return (ivec2){a, a}; }
static ivec2 mk_ivec2(int a, int b) { return (ivec2){a, b}; }
static ivec2 mk_ivec2(vec2 a) { return (ivec2){(int)a.x, (int)a.y}; }
static float min(float a, float b) { return a < b ? a : b; }
static float max(float a, float b) { return a > b ? a : b; }
static float abs(float a) { return fabsf(a); }
static vec2 floor(vec2 a) { return (vec2){floorf(a.x), floorf(a.y)}; }
static vec2 min(vec2 a, vec2 b) { return (vec2){min(a.x, b.x), min(a.y, b.y)}; }
static vec2 max(vec2 a, vec2 b) { return (vec2){max(a.x, b.x), max(a.y, b.y)}; }
static vec2 max(vec2 a, float b) { return max(a, mk_vec2(b)); }
static ivec2 min(ivec2 a, ivec2 b) { return (ivec2){a.x < b.x ? a.x : b.x, a.y < b.y ? a.y : b.y}; }
static ivec2 max(ivec2 a, ivec2 b) { return (ivec2){a.x > b.x ? a.x : b.x, a.y > b.y ? a.y : b.y}; }
static vec2 clamp(vec2 a, vec2 b, vec2 c) { return min(max(a, b), c); }
#define EACH(f) ((vec4){f(a.x), f(a.y), f(a.z), f(a.w)})
static vec4 abs(vec4 a) { return EACH(fabsf); }
static vec4 exp(vec4 a) { return EACH(expf); }
static vec4 max(vec4 a, float b) { return (vec4){max(a.x, b), max(a.y, b), max(a.z, b), max(a.w, b)}; }
static float dot(vec4 a, vec4 b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
static float dot(vec2 a, vec2 b) { return a.x * b.x + a.y * b.y; }
typedef float vec3_ __attribute__((ext_vector_type(3)));
struct B3 { bool v; };
static B3 equal(vec3_ a, vec3_ b) { return {a.x == b.x && a.y == b.y && a.z == b.z}; }
static bool all(B3 b) { return b.v; }
static float as_f(unsigned u) { float f; __builtin_memcpy(&f, &u, 4); return f; }

struct Tex { int w, h; std::vector<float> p; float at(int x, int y) const { x = x < 0 ? 0 : x >= w ? w - 1 : x; y = y < 0 ? 0 : y >= h ? h - 1 : y; return p[y * w + x]; } };
static Tex t0, t1, t3;
static vec4 rscale[8];
static vec4 gl_FragCoord;
static unsigned cb5[16][4];
static ivec2 textureSize(const Tex &t, int) { return (ivec2){t.w, t.h}; }
static vec4 texelFetch(const Tex &t, ivec2 p, int) { return mk_vec4(t.at(p.x, p.y)); }
static vec4 textureGather(const Tex &t, vec2 uv, int) {  // (lower left, lower right, upper right, upper left: GL's order)
    int x = (int)floorf(uv.x * t.w - 0.5f + 1e-3f), y = (int)floorf(uv.y * t.h - 0.5f + 1e-3f);
    return (vec4){t.at(x, y + 1), t.at(x + 1, y + 1), t.at(x + 1, y), t.at(x, y)};
}
@SHADER@
// a surface's depth at a place of the picture (0..1), the mask there
typedef float (*Fn)(float, float);
static float ground(float, float y) { return 0.02f * y; }                        // (a street to the horizon, the picture's top)
static float slope(float x, float y) { return 0.004f + 0.5f * y + 0.1f * x; }    // (steep already in the first row)
static float wall(float, float) { return 0.02f; }
static float step(float x, float) { return x < 0.5f ? 0.9f : 0.02f; }
// (a shadow's edge, lying across the view: there the row nearest in distance winning shows)
static float edge(float x, float y) { float s = (y - 0.3f - 0.4f * x) * 12.0f + 0.5f; return s < 0 ? 0 : s > 1 ? 1 : s; }
static float upright(float x, float) { return edge(0.5f, x); }
static float side(float x, float) { return x < 0.5f ? 1.0f : 0.0f; }
static float lit(float, float) { return 0.625f; }

static int fails;
static vec2 view = {1, 1};  // (the lighting's viewport, of the images)
static void scene(Fn depth, Fn mask, int w, int h, int corner, float part, bool by_view = false) {
    int hw = (w + 1) / 2, hh = (h + 1) / 2;  // (853x533: 427x267)
    t1 = {(int)(w / part), (int)(h / part), {}}, t0 = {(int)(hw / part), (int)(hh / part), {}}, t3 = t0;
    t1.p.assign(t1.w * t1.h, 7.0f), t0.p.assign(t0.w * t0.h, 7.0f), t3.p.assign(t3.w * t3.h, 0.5f);  // (past the picture: rubbish)
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) t1.p[y * t1.w + x] = depth((x + 0.5f) / w, (y + 0.5f) / h);
    for (int y = 0; y < hh; y++) for (int x = 0; x < hw; x++) {
        int fx = 2 * x + corner, fy = 2 * y + corner;
        t0.p[y * t0.w + x] = depth((fx + 0.5f) / w, (fy + 0.5f) / h), t3.p[y * t3.w + x] = mask((fx + 0.5f) / w, (fy + 0.5f) / h);
    }
    for (vec4 &r : rscale) r = (vec4){1, 1, 0, 0};
    rscale[1].zw = (vec2){(float)hw / t0.w, (float)hh / t0.h}, rscale[2].zw = (vec2){(float)w / t1.w, (float)h / t1.h}, rscale[4] = rscale[1];
    view = mk_vec2(1);
    if (by_view) view = rscale[2].zw, rscale[1].zw = rscale[2].zw = rscale[4].zw = mk_vec2(1);  // (handheld: the viewport is what is smaller)
}
static bool by_view;
static void run(const char *name, Fn depth, Fn mask, int w, int h, int corner, float part, float tol, int left, int top) {
    scene(depth, mask, w, h, corner, part, by_view);
    float worst = 0;
    int at_x = 0, at_y = 0;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        gl_FragCoord = (vec4){x + 0.5f, y + 0.5f, 0, 1};
        vec4 r = edge_(1.0f, view);
        float want = mask((x + 0.5f) / w, (y + 0.5f) / h), d = fabsf(r.x - want);
        if (x < left || x >= w - left || y < top || y >= h - top) continue;
        if (!(d <= worst)) worst = d, at_x = x, at_y = y;
        if (r.x != r.y || r.x != r.z || r.x != r.w) worst = 9;
    }
    bool ok = worst <= tol;
    fails += !ok;
    printf("%s %-22s %4dx%-4d corner %d part %.2f: worst %.4f at %d,%d (at most %.4f)\n", ok ? "ok  " : "FAIL", name, w, h, corner, part, worst, at_x, at_y, tol);
}
// A shadow that gets lighter evenly from row to row has to come out evenly: how much the step from one row to the next
// changes, in steps (1: every other row stands still, as teeth do)
static float even(float x, float y) { return 0.1f + 0.5f * y + 0.2f * x; }
static void teeth(const char *name, Fn depth, int w, int h, int corner, float mode, float lo, float hi) {
    scene(depth, even, w, h, corner, 1.0f);
    float worst = 0;
    for (int x = 4; x < w - 4; x += 3) {
        float a = 0, b = 0;
        for (int y = 8; y < h - 4; y++) {
            gl_FragCoord = (vec4){x + 0.5f, y + 0.5f, 0, 1};
            float c = edge_(mode, view).x;
            if (y > 9) worst = max(worst, fabsf(c - 2 * b + a) * h / 0.5f);
            a = b, b = c;
        }
    }
    bool ok = worst >= lo && worst <= hi;
    fails += !ok;
    printf("%s %-22s %4dx%-4d corner %d: unevenness %.2f (%.2f to %.2f)\n", ok ? "ok  " : "FAIL", name, w, h, corner, worst, lo, hi);
}
int main() {
    float near = 0.1f;
    __builtin_memcpy(&cb5[11][2], &near, 4);  // (the game's distance: this / depth)
    static const int size[][2] = {{320, 180}, {216, 134}, {640, 360}, {1280, 720}, {853, 533}, {1129, 635}};  // (1x, the Steam Deck's 2/3, 2x, 4x of a small picture; odd sizes)
    for (auto &s : size) for (int corner = 0; corner < 2; corner++) for (int how = 0; how < 3; how++) {
        const float part = how ? 0.75f : 1.0f;
        by_view = how == 2;
        float px = 12.0f / s[1] * 1.4f;  // (the edge's change over a pixel: a corner off the texel's middle is half of one)
        // (left out: the last pixels at the sides, where the mask has no texel further out, and the rows at the horizon)
        run("edge on the ground", ground, edge, s[0], s[1], corner, part, 0.6f * px, 2, 6);
        run("edge on a slope", slope, edge, s[0], s[1], corner, part, 0.6f * px, 2, 2);
        run("up to the border", slope, upright, s[0], s[1], corner, part, 0.6f * 12.0f / s[0] * 1.4f, 2, 0);
        run("edge on a wall", wall, edge, s[0], s[1], corner, part, 0.6f * px, 2, 2);
        run("across a silhouette", step, side, s[0], s[1], corner, part, 0.01f, 0, 0);
        run("the same all around", ground, lit, s[0], s[1], corner, part, 0.0f, 0, 0);
        if (part < 1.0f) continue;
        // teeth: LARECOMP_SUN_EDGES=2 (the game's own weights) must have them, or this shows nothing
        teeth("teeth, ground", ground, s[0], s[1], corner, 1.0f, 0.0f, 0.35f);
        teeth("teeth, slope", slope, s[0], s[1], corner, 1.0f, 0.0f, 0.35f);
        teeth("teeth, game's way", ground, s[0], s[1], corner, 2.0f, 0.65f, 9.0f);
    }
    return fails != 0;
}
'''


def glsl():
    """Both functions as GLSL, in a shader with the names they use (clang takes what GLSL doesn't)."""
    tool = shutil.which('glslc') or shutil.which('glslangValidator')
    if not tool:
        print('     no GLSL compiler: only as C++')
        return not os.environ.get('CI')
    at = SRC.index('static const char flat_glsl[] =')
    lines = SRC[at:SRC.index('static bool flat_patch', at)].split('\n')[1:]
    flat = ''.join(m.group(1).replace('\\n', '\n') for m in (re.match(r'\s*"((?:[^"\\]|\\.)*)"', x) for x in lines) if m)
    text = ('#version 450\nlayout(binding = 0) uniform sampler2D t0;\nlayout(binding = 1) uniform sampler2D t1;\nlayout(binding = 3) uniform sampler2D t3;\n'
            'layout(binding = 4) uniform A { uvec4 cb5[32]; };\nlayout(binding = 5) uniform B { vec4 rscale[64]; };\n'
            'layout(location = 0) in vec4 v0;\nlayout(location = 0) out vec4 o0;\nfloat as_f(uint u) { return uintBitsToFloat(u); }\n' + shader(True) + flat +
            'void main() { flat_c = v0 / v0.w; flat_x = vec2(dFdx(flat_c.x), dFdy(flat_c.y)); o0 = edge_(1.0, vec2(1.0)) + vec4(flat_(v0.rgb), 0.0); }\n')
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, 'edges.frag')
        with open(src, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text)
        subprocess.run([tool] + ([] if 'glslc' in tool else ['-V']) + [src, '-o', os.path.join(d, 'edges.spv')], check=True)
    print('ok   both functions compile as GLSL')
    return True


def gate(cxx, d):
    """sun_edges_on and sun_flat_on: by themselves on 2.0.2 only, the environment's choice on every version."""
    code = ('#include <stdio.h>\n#include <stdlib.h>\n#include "game_addresses.h"\nuint8_t g_main_build_id[8];\nstatic int g_game_is_la;\n'
            + ''.join(SRC[SRC.index(f'static {kind} {name}(void) {{'):].split('\n}\n')[0] + '\n}\n'
                      for kind, name in [('int', 'sun_edges_on'), ('bool', 'sun_flat_on')])
            + 'int main(int argc, char **argv) {\n    unsigned long long id = strtoull(argv[1], 0, 16);\n'
              '    for (int i = 0; i < 8; i++) g_main_build_id[i] = (uint8_t)(id >> (56 - 8 * i));\n'
              '    printf("%d %d\\n", sun_edges_on(), sun_flat_on());\n}\n')
    src, exe = os.path.join(d, 'gate.cpp'), os.path.join(d, 'gate')
    with open(src, 'w', encoding='utf-8', newline='\n') as f:
        f.write(code)
    subprocess.run(cxx.split() + ['-std=c++17', '-Wno-everything', '-I' + os.path.join(HERE, '..', 'runtime'), src, '-o', exe], check=True)
    plain = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_SUN_')}
    for build, on in [('b1f12fd919eae86a', 1), ('7222e13ecf6adb32', 0), ('8a1c86c437394b69', 0), ('0123456789abcdef', 0), ('0', 0)]:
        for set_, want in [(None, f'{on} {on}'), ('1', '1 1'), ('0', '0 0')]:
            env = plain if set_ is None else dict(plain, LARECOMP_SUN_EDGES=set_, LARECOMP_SUN_FLAT=set_)
            out = subprocess.run([exe, build], env=env, check=True, capture_output=True, text=True).stdout.strip()
            if out != want:
                print(f'FAIL gate: build {build}, LARECOMP_SUN_*={set_}: {out}, not {want}')
                return False
    print('ok   on by themselves on 2.0.2 only')
    return True


def main():
    cxx = next((c for c in (os.environ.get('CXX'), 'clang++') if c and 'clang' in c and shutil.which(c.split()[-1])), None)
    if not cxx:
        print('test_sun_edges: skipped (needs clang++)')
        return 1 if os.environ.get('CI') else 0
    if not glsl():
        return 1
    with tempfile.TemporaryDirectory() as d:
        src, exe = os.path.join(d, 'edges.cpp'), os.path.join(d, 'edges')
        with open(src, 'w', encoding='utf-8', newline='\n') as f:
            f.write(CPP.replace('@SHADER@', shader()))
        subprocess.run(cxx.split() + ['-std=c++17', '-O2', '-Wno-everything', src, '-o', exe], check=True)
        r = subprocess.run([exe], capture_output=True, text=True)
        gated = gate(cxx, d)
    print(r.stdout, end='')
    print('test_sun_edges:', 'FAILED' if r.returncode or not gated else 'passed')
    return 1 if r.returncode or not gated else 0


if __name__ == '__main__':
    sys.exit(main())
