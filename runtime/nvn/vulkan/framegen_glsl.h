// Frame generation's compute shaders (framegen.c): the motion between two of the game's frames by block matching, a frame
// made between them, and the HUD laid back over it.
//
// Taken from mkw-recomp's runtime/shaders/framegen/*.comp (github.com/adriadam10/mkw-recomp, commit f2789d6), here with the
// written image at binding 5 for all of them, and fg_synth changed (see there). fg_luma, fg_flow, fg_median and fg_synth follow SkyboundTotk's
// a64-kit/gpu/render/rx_framegen.cpp (github.com/NotRexed/SkyboundTotk, commit a4495f9), MIT, Copyright (c) 2026 NotRexed.
// Both under this licence:
//
//   MIT License
//
//   Copyright (c) 2026 Adrià
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all
//   copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE.
#pragma once

// Frame generation (runtime/gfx/vk/device/vk_framegen.c): one level of the luma pyramid the motion search runs on.
// Each texel is the mean of a square of the level below: the game's picture's luma at full size (1x1), or a level (its
// r) to a quarter of its size (4x4). After SkyboundTotk's kLumaWgsl (a64-kit/gpu/render/rx_framegen.cpp,
// https://github.com/NotRexed/SkyboundTotk @ a4495f95b5e5ab6562d603058dcaa3457d0c8027, MIT, Copyright (c) 2026 NotRexed).
static const char fg_luma_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(set = 0, binding = 5, r16f) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform Params {\n"
    "    ivec4 a;\n"  // x: 1 the source is a colour picture (Rec. 601 luma), 0 a luma level (r); y: the square's side
    "} pc;\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (any(greaterThanEqual(g, imageSize(dst)))) return;\n"
    "    ivec2 m = textureSize(src, 0) - 1;\n"
    "    float s = 0.0;\n"
    "    int n = pc.a.y;\n"
    "    for (int y = 0; y < n; y++)\n"
    "        for (int x = 0; x < n; x++) {\n"
    "            vec3 c = texelFetch(src, min(g * n + ivec2(x, y), m), 0).rgb;\n"
    "            s += pc.a.x != 0 ? dot(c, vec3(0.299, 0.587, 0.114)) : c.r;\n"
    "        }\n"
    "    imageStore(dst, g, vec4(s / float(n * n)));\n"
    "}\n";

// Frame generation (runtime/gfx/vk/device/vk_framegen.c): the motion between the last frame and the new one by block
// matching on one level of a luma pyramid, one vector per 16x16 pixels of the picture (32x32 at the coarsest), in
// pixels. For each vector,
// the offset where the last frame's patch around it matches the new frame best (mean absolute difference), searched
// within RADIUS level texels around a start: zero at the coarsest level, the coarser level's vector at the others. Three
// levels (a sixteenth, a quarter, full size) reach far (+-128 pixels) and still end precise; at full size a parabola
// through the costs either side of the best gives the vector's fraction of a pixel (a quarter-size vector alone is 4
// pixels coarse: halfway, sharp edges came out doubled). A small cost per pixel away from the start keeps the motion
// smooth where the patch is flat (any offset matches); the zero vector is always tried, at a small fixed cost, so a
// still patch (the HUD), which matches it exactly, keeps still.
// After SkyboundTotk's kFlowWgsl (a64-kit/gpu/render/rx_framegen.cpp, https://github.com/NotRexed/SkyboundTotk @
// a4495f95b5e5ab6562d603058dcaa3457d0c8027, MIT, Copyright (c) 2026 NotRexed), which searches one level only.
static const char fg_flow_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(constant_id = 0) const int CELL = 4;\n"  // level texels between two vectors
    "layout(constant_id = 1) const int HALF = 4;\n"  // half the patch side, in samples
    "layout(constant_id = 2) const int RADIUS = 3;\n"  // the search, each way, in level texels
    "layout(constant_id = 3) const int START = 1;\n"  // 1: start from the coarser level's vector (cand)
    "layout(constant_id = 4) const int STEP = 1;\n"  // level texels between two samples of the patch
    "layout(constant_id = 5) const int SUBPIX = 0;\n"  // 1: the vector's fraction of a level texel (at full size)
    "layout(constant_id = 6) const int SPARSE = 0;\n"  // 1: cand has one vector per 2x2 of these
    "layout(set = 0, binding = 0) uniform sampler2D la;\n"  // the last frame at this level
    "layout(set = 0, binding = 1) uniform sampler2D lb;\n"  // the new frame's
    "layout(set = 0, binding = 2) uniform sampler2D cand;\n"  // the coarser level's vectors, in pixels (START)
    "layout(set = 0, binding = 5, rg16f) uniform writeonly image2D flow;\n"
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // x: pixels per level texel; y: cost per pixel away from the start (|x| + |y|); z: cost of zero
    "} pc;\n"
    "const int SIDE = 2 * HALF, WIN = 2 * RADIUS + 1;\n"
    "float lum(sampler2D s, ivec2 p, ivec2 m) { return texelFetch(s, clamp(p, ivec2(0), m), 0).r; }\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (any(greaterThanEqual(g, imageSize(flow)))) return;\n"
    "    ivec2 lm = textureSize(la, 0) - 1;\n"
    "    ivec2 c = g * CELL + CELL / 2 - HALF * STEP;\n"  // the patch's first texel
    "    float pa[SIDE * SIDE];\n"
    "    for (int i = 0; i < SIDE * SIDE; i++) pa[i] = lum(la, c + ivec2(i % SIDE, i / SIDE) * STEP, lm);\n"
    "    ivec2 start = START != 0 ? ivec2(round(texelFetch(cand, g >> SPARSE, 0).xy / pc.a.x)) : ivec2(0);\n"
    "    float cost[WIN * WIN];\n"
    "    float best = 1e9;\n"
    "    ivec2 bv = ivec2(0);\n"
    "    int bk = -1;\n"  // the best's place in the window, -1 the zero vector from outside it
    "    bool zero_in = all(lessThanEqual(abs(start), ivec2(RADIUS)));\n"
    "    for (int k = zero_in ? 0 : -1; k < WIN * WIN; k++) {\n"
    "        ivec2 d = k < 0 ? ivec2(0) : start + ivec2(k % WIN, k / WIN) - RADIUS;\n"
    "        float sad = 0.0;\n"
    "        for (int i = 0; i < SIDE * SIDE; i++) sad += abs(pa[i] - lum(lb, c + d + ivec2(i % SIDE, i / SIDE) * STEP, lm));\n"
    "        float e = sad / float(SIDE * SIDE);\n"
    "        ivec2 off = d - start;\n"
    "        e += d == ivec2(0) && start != ivec2(0) ? pc.a.z : pc.a.y * pc.a.x * float(abs(off.x) + abs(off.y));\n"
    "        if (k >= 0) cost[k] = e;\n"
    "        if (e < best) {\n"
    "            best = e;\n"
    "            bv = d;\n"
    "            bk = k;\n"
    "        }\n"
    "    }\n"
    "    vec2 v = vec2(bv);\n"
    "    if (SUBPIX != 0 && bk >= 0) {\n"  // the minimum of a parabola through the best and its two neighbours, each axis
    "        int x = bk % WIN, y = bk / WIN;\n"
    "        if (x > 0 && x < WIN - 1) {\n"
    "            float l = cost[bk - 1], r = cost[bk + 1], den = l - 2.0 * best + r;\n"
    "            if (den > 1e-6) v.x += clamp(0.5 * (l - r) / den, -0.5, 0.5);\n"
    "        }\n"
    "        if (y > 0 && y < WIN - 1) {\n"
    "            float u = cost[bk - WIN], dn = cost[bk + WIN], den = u - 2.0 * best + dn;\n"
    "            if (den > 1e-6) v.y += clamp(0.5 * (u - dn) / den, -0.5, 0.5);\n"
    "        }\n"
    "    }\n"
    "    imageStore(flow, g, vec4(v * pc.a.x, 0.0, 0.0));\n"
    "}\n";

// Frame generation (runtime/gfx/vk/device/vk_framegen.c): the 3x3 median of the motion vectors, each component on its
// own, so a lone wrong match takes its neighbours' motion. After SkyboundTotk's kMedianWgsl
// (a64-kit/gpu/render/rx_framegen.cpp, https://github.com/NotRexed/SkyboundTotk @
// a4495f95b5e5ab6562d603058dcaa3457d0c8027, MIT, Copyright (c) 2026 NotRexed).
static const char fg_median_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(set = 0, binding = 5, rg16f) uniform writeonly image2D dst;\n"
    "float med9(float v[9]) {\n"
    "    for (int i = 0; i < 5; i++)\n"  // the 5 smallest in order: the 5th is the median
    "        for (int j = i + 1; j < 9; j++)\n"
    "            if (v[j] < v[i]) {\n"
    "                float t = v[i];\n"
    "                v[i] = v[j];\n"
    "                v[j] = t;\n"
    "            }\n"
    "    return v[4];\n"
    "}\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (any(greaterThanEqual(g, imageSize(dst)))) return;\n"
    "    ivec2 m = textureSize(src, 0) - 1;\n"
    "    float xs[9], ys[9];\n"
    "    for (int i = 0; i < 9; i++) {\n"
    "        vec2 f = texelFetch(src, clamp(g + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), m), 0).xy;\n"
    "        xs[i] = f.x;\n"
    "        ys[i] = f.y;\n"
    "    }\n"
    "    imageStore(dst, g, vec4(med9(xs), med9(ys), 0.0, 0.0));\n"
    "}\n";

// Frame generation (runtime/gfx/vk/device/vk_framegen.c): one made frame at time t between the last frame (a) and the
// new one (b). A pixel takes a back along t of its motion and b forward along 1 - t and blends them by t, as
// SkyboundTotk's kSynthWgsl (a64-kit/gpu/render/rx_framegen.cpp, https://github.com/NotRexed/SkyboundTotk @
// a4495f95b5e5ab6562d603058dcaa3457d0c8027, MIT, Copyright (c) 2026 NotRexed), which reads the vectors (one per 16x16
// pixels) bilinearly. Ours picks the motion per pixel among candidates: that blend, the vectors of the 3x3 blocks
// around, and zero. It keeps the one whose two samples agree best, so a pixel near a block edge takes its neighbour's
// motion rather than a blend of two (white text over a still sky came out doubled), and a still pixel (the HUD) takes
// zero. Where even the best candidate's samples disagree (an occlusion, a cut, motion past the search) the pixel is the
// nearer frame's sample alone, not a double image.
// Changed here: two samples agree when their four neighbours do as well (a pixel alone matched anything of its colour: specks
// on paving and foliage), the first candidate is taken at once where it fits, and the search may run on a smaller picture.
static const char fg_synth_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D fa;\n"
    "layout(set = 0, binding = 1) uniform sampler2D fb;\n"
    "layout(set = 0, binding = 2) uniform sampler2D flow;\n"  // pixels of the search, one vector per 16x16 of them
    "layout(set = 0, binding = 5, rgba8) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // x: t; y, z: 1 / (16 w x the vector grid's width, height); w: the picture's pixels per pixel of the search
    "} pc;\n"
    "vec2 inv;\n"
    "float t;\n"
    "float diff(vec3 x, vec3 y) {\n"
    "    vec3 d = abs(x - y);\n"
    "    return max(d.r, max(d.g, d.b));\n"
    "}\n"
    "float differ(vec2 p, vec2 v, out vec3 a, out vec3 b) {\n"
    "    vec2 pa = p - t * v, pb = p + (1.0 - t) * v;\n"
    "    a = textureLod(fa, pa * inv, 0.0).rgb;\n"
    "    b = textureLod(fb, pb * inv, 0.0).rgb;\n"
    "    float e = 2.0 * diff(a, b);\n"
    "    for (int i = 0; i < 4; i++) {\n"
    "        vec2 o = i < 2 ? vec2(i * 3 - 1.5, 0.0) : vec2(0.0, i * 3 - 7.5);\n"
    "        e += diff(textureLod(fa, (pa + o) * inv, 0.0).rgb, textureLod(fb, (pb + o) * inv, 0.0).rgb);\n"
    "    }\n"
    "    return e / 6.0;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    ivec2 size = imageSize(dst);\n"
    "    if (any(greaterThanEqual(g, size))) return;\n"
    "    t = pc.a.x, inv = 1.0 / vec2(size);\n"
    "    vec2 p = vec2(g) + 0.5;\n"
    "    ivec2 blk = g / int(16.0 * pc.a.w), gm = textureSize(flow, 0) - 1;\n"
    "    vec3 best_a, best_b;\n"
    // candidate 0: the vectors read bilinearly; 1..9 the 3x3 blocks; 10 zero. A small cost for leaving the first
    // keeps the motion smooth where the samples agree anyway (flat areas)
    "    float best = differ(p, textureLod(flow, p * pc.a.yz, 0.0).xy * pc.a.w, best_a, best_b);\n"
    "    for (int k = 1; k < 11 && best > 0.015; k++) {\n"
    "        vec2 v = k < 10 ? texelFetch(flow, clamp(blk + ivec2((k - 1) % 3 - 1, (k - 1) / 3 - 1), ivec2(0), gm), 0).xy * pc.a.w\n"
    "                        : vec2(0.0);\n"
    "        vec3 a, b;\n"
    "        float e = differ(p, v, a, b) + 0.01;\n"
    "        if (e < best) best = e, best_a = a, best_b = b;\n"
    "    }\n"
    "    float agree = 1.0 - smoothstep(0.08, 0.25, best);\n"
    "    vec3 c = mix(t < 0.5 ? best_a : best_b, mix(best_a, best_b, t), agree);\n"
    "    imageStore(dst, g, vec4(c, 1.0));\n"
    "}\n";

// The HUD over a made frame (gfx/vk/device/vk_framegen.c): DLSS-G and FSR 3.1 interpolate the pictures without the HUD
// (vk_temporal.c makes them), and this puts the game frame's own HUD back on top, unmoved. Without it the HUD went
// through the interpolation: the timer's digits came out as a crossfade of two numbers and the see-through minimap moved
// with the road behind it (DLSS-G with its own HUDLess input, hl-dlss-on 15/11/2026).
//
// The game draws its HUD over the scene: F = S (1 - a) + U a per pixel (F the picture, S the one without the HUD, U and
// a the HUD's colour and coverage), so the made frame with the same HUD is F + (1 - a) (G - S), G the made frame
// without it. Where F = S there is no HUD and the result is G. Elsewhere k = 1 - a is measured where the scene behind
// the HUD changed from the last game frame to this one while the HUD stayed: F' - F = k (S' - S), least squares over
// the 3x3 neighbours that have HUD in both frames. Where the scene behind did not change there is nothing to measure
// and nothing to move either: k = 0 keeps the frame's own pixel. The blend is done in linear light, as the game's.
static const char fg_hud_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(binding = 0) uniform sampler2D fCur;\n"  // this game frame's picture
    "layout(binding = 1) uniform sampler2D sCur;\n"  // ... without the HUD
    "layout(binding = 2) uniform sampler2D fPrev;\n"  // the last game frame's picture
    "layout(binding = 3) uniform sampler2D sPrev;\n"  // ... without the HUD
    "layout(binding = 4) uniform sampler2D gen;\n"  // the made frame without the HUD (the image written below)
    "layout(binding = 5, rgba8) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform P {\n"
    "    ivec4 a;\n"  // x: 0 sRGB-encoded bytes, 1 PQ (HDR10), 2 linear (scRGB); y: the last frame's pictures are valid;
    // zw: size
    "} p;\n"
    "vec3 lin(vec3 c) {\n"
    "    if (p.a.x == 0) return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));\n"
    "    if (p.a.x == 1) {\n"  // PQ to linear, 1 = 100 nits (as SDR's white): the measure's threshold below means the same
    "        vec3 e = pow(max(c, vec3(0.0)), vec3(1.0 / 78.84375));\n"
    "        return 100.0 * pow(max(e - 0.8359375, vec3(0.0)) / (18.8515625 - 18.6875 * e), vec3(1.0 / 0.1593017578125));\n"
    "    }\n"
    "    return c;\n"
    "}\n"
    "vec3 enc(vec3 c) {\n"
    "    c = max(c, vec3(0.0));\n"
    "    if (p.a.x == 0) return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));\n"
    "    if (p.a.x == 1) {\n"
    "        vec3 y = pow(c * 0.01, vec3(0.1593017578125));\n"
    "        return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));\n"
    "    }\n"
    "    return c;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 px = ivec2(gl_GlobalInvocationID.xy);\n"
    "    ivec2 sz = p.a.zw;\n"
    "    if (px.x >= sz.x || px.y >= sz.y) return;\n"
    "    vec4 g4 = texelFetch(gen, px, 0);\n"
    "    vec4 fc4 = texelFetch(fCur, px, 0);\n"
    "    vec3 fc = lin(fc4.rgb), sc = lin(texelFetch(sCur, px, 0).rgb);\n"
    // HUD here: the picture differs from the one without it by more than a quantisation step (in the encoded values)
    "    const float EPS = 1.5 / 255.0;\n"
    "    vec3 dc = abs(fc4.rgb - texelFetch(sCur, px, 0).rgb);\n"
    "    if (max(max(dc.r, dc.g), dc.b) <= EPS) {\n"
    "        imageStore(dst, px, g4);\n"
    "        return;\n"
    "    }\n"
    "    float k = 0.0;\n"
    "    if (p.a.y != 0) {\n"
    "        ivec2 lo = ivec2(0), hi = sz - 1;\n"
    "        float num = 0.0, den = 0.0;\n"
    "        for (int y = -1; y <= 1; y++)\n"
    "            for (int x = -1; x <= 1; x++) {\n"
    "                ivec2 q = clamp(px + ivec2(x, y), lo, hi);\n"
    "                vec3 f1e = texelFetch(fCur, q, 0).rgb, s1e = texelFetch(sCur, q, 0).rgb;\n"
    "                vec3 f0e = texelFetch(fPrev, q, 0).rgb, s0e = texelFetch(sPrev, q, 0).rgb;\n"
    "                vec3 h1 = abs(f1e - s1e), h0 = abs(f0e - s0e);\n"
    "                if (max(max(h1.r, h1.g), h1.b) <= EPS || max(max(h0.r, h0.g), h0.b) <= EPS) continue;\n"  // HUD in both
    "                vec3 dF = lin(f1e) - lin(f0e), dS = lin(s1e) - lin(s0e);\n"
    "                num += dot(dF, dS), den += dot(dS, dS);\n"
    "            }\n"
    // enough change behind the HUD to measure against (a few levels of 255 over the neighbourhood)
    "        if (den > 9.0 * 1e-4) k = clamp(num / den, 0.0, 1.0);\n"
    "    }\n"
    "    vec3 o = fc + k * (lin(g4.rgb) - sc);\n"
    "    imageStore(dst, px, vec4(enc(o), g4.a));\n"
    "}\n";
