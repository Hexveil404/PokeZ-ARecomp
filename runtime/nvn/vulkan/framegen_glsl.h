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

// Not mkw-recomp's: the scene's depth into an image that is still there when the frame is shown
static const char fg_depth_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(set = 0, binding = 5, r32f) uniform writeonly image2D dst;\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (all(lessThan(g, imageSize(dst)))) imageStore(dst, g, vec4(texelFetch(src, g, 0).r));\n"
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
// Changed here: the search starts from whichever of the coarser level's nine vectors around matches best (a patch at the
// edge of something that moves otherwise only had the wrong side's; stairs and other patterns matched a step too far).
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
    "    if (START != 0) {\n"
    "        ivec2 cm = textureSize(cand, 0) - 1, own = start;\n"
    "        float least = 1e9;\n"
    "        for (int n = 0; n < 9; n++) {\n"  // (its own first)
    "            int o = (n + 4) % 9;\n"
    "            ivec2 d = ivec2(round(texelFetch(cand, clamp((g >> SPARSE) + ivec2(o % 3 - 1, o / 3 - 1), ivec2(0), cm), 0).xy / pc.a.x));\n"
    "            if (n > 0 && d == own) continue;\n"
    "            float e = n > 0 ? 0.002 : 0.0;\n"
    "            for (int i = 0; i < SIDE * SIDE; i++) e += abs(pa[i] - lum(lb, c + d + ivec2(i % SIDE, i / SIDE) * STEP, lm)) / float(SIDE * SIDE);\n"
    "            if (e < least) least = e, start = d;\n"
    "        }\n"
    "    }\n"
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
// Changed here: the one of the nine vectors nearest to all the others, not each component's median (which can be a motion
// that none of them has).
static const char fg_median_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(set = 0, binding = 5, rg16f) uniform writeonly image2D dst;\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (any(greaterThanEqual(g, imageSize(dst)))) return;\n"
    "    ivec2 m = textureSize(src, 0) - 1;\n"
    "    vec2 v[9];\n"
    "    for (int i = 0; i < 9; i++) v[i] = texelFetch(src, clamp(g + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), m), 0).xy;\n"
    "    int best = 4;\n"
    "    float least = 1e9;\n"
    "    for (int i = 0; i < 9; i++) {\n"
    "        float d = 0.0;\n"
    "        for (int j = 0; j < 9; j++) d += abs(v[i].x - v[j].x) + abs(v[i].y - v[j].y);\n"
    "        if (i == 4) d *= 0.999;\n"  // (its own where they are as good)
    "        if (d < least) least = d, best = i;\n"
    "    }\n"
    "    imageStore(dst, g, vec4(v[best], 0.0, 0.0));\n"
    "}\n";

// Not mkw-recomp's: the vectors spread. Each takes over the one of its eight neighbours `a.z` vectors away that matches its
// own patch better, if one does by more than a.y. Run with 8, 4, 2 and 1, a right match reaches everything that moves with
// it in a few steps. The search alone kept wrong ones side by side: on stairs and paving a patch matches just as well one
// step further, more so on the coarsest level, where a step can be a whole number of its texels.
static const char fg_spread_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D la;\n"  // the last frame at a quarter of its size
    "layout(set = 0, binding = 1) uniform sampler2D lb;\n"  // the new frame's
    "layout(set = 0, binding = 2) uniform sampler2D src;\n"
    "layout(set = 0, binding = 5, rg16f) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // x: pixels per level texel; y, z: above
    "} pc;\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (any(greaterThanEqual(g, imageSize(dst)))) return;\n"
    "    ivec2 lm = textureSize(la, 0) - 1, m = textureSize(src, 0) - 1, c = g * 4 - 2;\n"
    "    float pa[64];\n"
    "    for (int i = 0; i < 64; i++) pa[i] = texelFetch(la, clamp(c + ivec2(i % 8, i / 8), ivec2(0), lm), 0).r;\n"
    "    vec2 best = vec2(0.0);\n"
    "    float least = 1e9;\n"
    "    for (int n = 0; n < 9; n++) {\n"  // (its own first)
    "        int o = (n + 4) % 9;\n"
    "        vec2 v = texelFetch(src, clamp(g + ivec2(o % 3 - 1, o / 3 - 1) * int(pc.a.z), ivec2(0), m), 0).xy;\n"
    "        ivec2 d = ivec2(round(v / pc.a.x));\n"
    "        float e = n > 0 ? pc.a.y : 0.0;\n"
    "        for (int i = 0; i < 64; i++) e += abs(pa[i] - texelFetch(lb, clamp(c + d + ivec2(i % 8, i / 8), ivec2(0), lm), 0).r) / 64.0;\n"
    "        if (e < least) least = e, best = v;\n"
    "    }\n"
    "    imageStore(dst, g, vec4(best, 0.0, 0.0));\n"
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
// Changed here: two samples agree when eight around them do as well (a pixel alone matched anything of its colour: specks on
// paving and foliage), blocks further away are tried too (thin things and the ground next to the player are often in the
// block of something else), the first candidate is taken at once where it fits, and the search may run on a smaller picture.
// Against the game's real middle frame on nine triples of running and turning, these changes, those of the search and the
// median and the spreading took the pixels that are plainly wrong (off by over 60 of 255) from 2.6 % to 1.6 %.
// In two passes, as all candidates at every pixel took 3.5 ms of a 4K picture with the camera turning (RTX 4070): fg_pick
// finds the one that fits at one point for each 2x2 pixels of the search, fg_synth tries the blend, what the four points
// around the pixel chose, and zero (together 1.4 ms, the same share of wrong pixels).
// From a mean difference of 0.12 on, the nearer frame's sample starts to replace the blend, alone from 0.4 (0.08 and 0.25
// left hard bits of blades and leaves: 0.264 % of the grass off by over 60 of 255, now 0.242 %, and nothing else worse).
static const char fg_pick_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D fa;\n"
    "layout(set = 0, binding = 1) uniform sampler2D fb;\n"
    "layout(set = 0, binding = 2) uniform sampler2D flow;\n"  // pixels of the search, one vector per 16x16 of them
    "layout(set = 0, binding = 4) uniform sampler2D motion;\n"  // fg_motion's
    "layout(set = 0, binding = 5, rg16f) uniform writeonly image2D dst;\n"  // the vector that fits, in the picture's pixels, for each 2x2 of the search's
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // x: t; y: what leaving the game's own vector costs, 0: there is none; z: how well it must fit; w: the picture's pixels per pixel of the search
    "    vec4 part;\n"  // how much of the motion's images is this frame's, x, y, and the last one's, z, w (Dynamic resolution: less than all)
    "} pc;\n"
    "vec2 inv;\n"
    "float t;\n"
    "float diff(vec3 x, vec3 y) {\n"
    "    vec3 d = abs(x - y);\n"
    "    return max(d.r, max(d.g, d.b));\n"
    "}\n"
    "float differ(vec2 p, vec2 v, float most, out vec3 a, out vec3 b) {\n"  // (over `most` it isn't exact: it can't win)
    "    vec2 pa = p - t * v, pb = p + (1.0 - t) * v;\n"
    "    a = textureLod(fa, pa * inv, 0.0).rgb;\n"
    "    b = textureLod(fb, pb * inv, 0.0).rgb;\n"
    "    float e = 2.0 * diff(a, b);\n"
    "    for (int i = 0; i < 8 && e < most * 10.0; i++) {\n"
    "        vec2 o = i < 4 ? vec2(i < 2 ? i * 6 - 3 : 0, i < 2 ? 0 : i * 6 - 15) : vec2((i & 1) * 12 - 6, (i & 2) * 6 - 6);\n"
    "        e += diff(textureLod(fa, (pa + o) * inv, 0.0).rgb, textureLod(fb, (pb + o) * inv, 0.0).rgb);\n"
    "    }\n"
    "    return e / 10.0;\n"
    "}\n"
    "int where(vec2 p, vec2 v) {\n"  // (inside the picture)
    "    vec2 size = vec2(textureSize(fa, 0)), pa = p - t * v, pb = p + (1.0 - t) * v;\n"
    "    return (all(greaterThanEqual(pa, vec2(0.0))) && all(lessThan(pa, size)) ? 1 : 0) + (all(greaterThanEqual(pb, vec2(0.0))) && all(lessThan(pb, size)) ? 2 : 0);\n"
    "}\n"
    // The vector tried first, and which of the two pictures has the place: 1 the last, 2 the new one, 3 both. The game's own
    // vector where there is one: it belongs to the new picture's pixels, so it is read where the pixel goes to with it. Next to
    // something nearer that moves otherwise that may lead from the one to the other and back: the farther one's place is
    // covered in the new picture then. (z: how near, w: covered in the last picture; fg_motion.) Else the search's, read
    // bilinearly; where that comes from outside the picture, as next to its edge, the search had nothing to find: the one from
    // as far inside
    "vec2 first(vec2 p, out int has) {\n"
    "    vec2 size = vec2(textureSize(fa, 0));\n"
    "    if (pc.a.y > 0.0) {\n"
    "        vec2 k = pc.part.xy * inv;\n"
    "        ivec2 hi = ivec2(pc.part.xy) - 1;\n"
    "        vec4 m = vec4(0.0), next = m;\n"
    "        for (int i = 0; i < 4; i++) m = next, next = texelFetch(motion, clamp(ivec2((p + (1.0 - t) * m.xy) * k), ivec2(0), hi), 0);\n"
    "        bool covered = next.z > m.z * 1.15 + 1e-5;\n"
    "        if (m.z > next.z * 1.15 + 1e-5) m = next, covered = true;\n"
    "        has = where(p, m.xy) & (covered ? 1 : 3) & (m.w > 0.5 ? 2 : 3);\n"
    "        return m.xy;\n"
    "    }\n"
    "    vec2 k = 1.0 / (16.0 * pc.a.w * vec2(textureSize(flow, 0)));\n"
    "    vec2 v = textureLod(flow, p * k, 0.0).xy * pc.a.w, in_ = abs(v) + 8.0 * pc.a.w;\n"
    "    v = textureLod(flow, clamp(p, in_, max(size - in_, in_)) * k, 0.0).xy * pc.a.w;\n"
    "    has = where(p, v);\n"
    "    return v;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (any(greaterThanEqual(g, imageSize(dst)))) return;\n"
    "    t = pc.a.x, inv = 1.0 / vec2(textureSize(fa, 0));\n"
    "    vec2 p = (vec2(g) + 0.5) * 2.0 * pc.a.w;\n"
    "    ivec2 blk = g / 8, gm = textureSize(flow, 0) - 1;\n"
    "    vec3 a, b;\n"
    // candidate 0: the first; 1..9 the 3x3 blocks; 10..18 the same three blocks apart; 19 zero. A small cost for leaving the first
    // keeps the motion smooth where the samples agree anyway (flat areas)
    "    float leave = pc.a.y > 0.0 ? pc.a.y : 0.01, enough = pc.a.y > 0.0 ? pc.a.z : 0.015;\n"
    "    int has;\n"
    "    vec2 fits = first(p, has);\n"
    "    float best = has == 1 || has == 2 ? 0.0 : differ(p, fits, 1e9, a, b);\n"
    "    vec2 tried[20];\n"  // (blocks side by side mostly have the very same vector)
    "    int n = 0;\n"
    "    for (int k = 1; k < 20 && best > enough; k++) {\n"
    "        ivec2 o = ivec2((k - 1) % 3 - 1, (k - 1) / 3 % 3 - 1) * (k < 10 ? 1 : 3);\n"
    "        vec2 v = k < 19 ? texelFetch(flow, clamp(blk + o, ivec2(0), gm), 0).xy * pc.a.w\n"
    "                        : vec2(0.0);\n"
    "        bool again = false;\n"
    "        for (int i = 0; i < n && !again; i++) again = tried[i] == v;\n"
    "        if (again) continue;\n"
    "        tried[n++] = v;\n"
    "        float e = differ(p, v, best - leave, a, b) + leave;\n"
    "        if (e < best) best = e, fits = v;\n"
    "    }\n"
    "    imageStore(dst, g, vec4(fits, 0.0, 0.0));\n"
    "}\n";

// Not mkw-recomp's: the game's motion carried to a made frame, coarsely, so that fg_synth learns what may have come in front of a
// pixel there. Each 4x4 pixels of fg_motion's go, with the nearest of them, to where that one is at time t: into one of the cells
// of 8x8 of its pixels, the nearest of all that land in it. (Kept by an atomic maximum, whatever the order: how near in the
// upper bits, 128 steps for each doubling, and which 4x4 in the lower 21, enough for a scene of 7680x4320. In a larger one the
// blocks and cells are twice or four times as wide, pc.a.y, and every second or fourth pixel is looked at.)
static const char fg_carry_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D motion;\n"
    "layout(set = 0, binding = 1) uniform sampler2D fb;\n"  // (for the picture's size)
    "layout(set = 0, binding = 5, r32ui) uniform uimage2D dst;\n"  // (cleared before)
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // x: t, y: the pixels from one that is looked at to the next
    "    vec4 part;\n"  // how much of the motion's images is this frame's, x, y, and the last one's, z, w (Dynamic resolution: less than all)
    "} pc;\n"
    // (how many cells what the picture's edge cuts off is continued at most: with the camera turning fast a block in a corner
    // would fill the whole picture, one cell after the other)
    "const int FAR = 32;\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy), hi = ivec2(pc.part.xy) - 1;\n"
    "    int e = int(pc.a.y);\n"
    "    ivec2 cells = (hi + 8 * e) / (8 * e);\n"
    "    if (any(greaterThanEqual(g, cells))) return;\n"
    "    vec2 k = (1.0 - pc.a.x) * vec2(hi + 1) / vec2(textureSize(fb, 0));\n"
    "    for (int b = 0; b < 4; b++) {\n"
    "        ivec2 blk = g * 2 + ivec2(b & 1, b >> 1), at = ivec2(0);\n"
    "        vec4 m = vec4(0.0);\n"
    "        for (int i = 0; i < 16; i++) {\n"
    "            ivec2 q = min((blk * 4 + ivec2(i & 3, i >> 2)) * e, hi);\n"
    "            vec4 o = texelFetch(motion, q, 0);\n"
    "            if (o.z > m.z) m = o, at = q;\n"
    "        }\n"
    "        ivec2 to = ivec2(floor(clamp((vec2(at) + 0.5 - k * m.xy) / float(8 * e), -9999.0, 9999.0)));\n"
    "        uint key = uint(clamp(log2(m.z) * 128.0 + 2048.0, 1.0, 2047.0)) << 21 | (uint(blk.y * cells.x * 2 + blk.x) & 0x1fffffu);\n"
    // (what the picture's edge cuts off goes on behind it: from there towards the edge as well)
    "        ivec2 lo = max(mix(to, to - FAR, equal(blk, ivec2(0))), 0), up = min(mix(to, to + FAR, greaterThanEqual((blk * 4 + 4) * e, hi + 1)), cells - 1);\n"
    "        for (int y = lo.y; y <= up.y && m.z > 0.0; y++)\n"
    "            for (int x = lo.x; x <= up.x; x++) imageAtomicMax(dst, ivec2(x, y), key);\n"
    "    }\n"
    "}\n";

// Not mkw-recomp's: the nearest that fg_carry left in a cell or the eight around it: its vector and how near it is (nothing: 0)
static const char fg_near_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D motion;\n"
    "layout(set = 0, binding = 1) uniform usampler2D carry;\n"
    "layout(set = 0, binding = 5, rgba16f) uniform writeonly image2D dst;\n"  // (always one for 8x8 pixels)
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // (as fg_carry's)
    "    vec4 part;\n"
    "} pc;\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy), hi = ivec2(pc.part.xy) - 1;\n"
    "    if (any(greaterThanEqual(g, (hi + 8) / 8))) return;\n"
    "    int e = int(pc.a.y);\n"
    "    ivec2 cells = (hi + 8 * e) / (8 * e);\n"
    "    uint most = 0u;\n"
    "    for (int i = 0; i < 9; i++) most = max(most, texelFetch(carry, clamp(g / e + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), cells - 1), 0).r);\n"
    "    int blk = int(most & 0x1fffffu);\n"
    "    vec4 m = vec4(0.0);\n"
    "    for (int i = 0; i < 16 && most != 0u; i++) {\n"
    "        vec4 o = texelFetch(motion, min((ivec2(blk % (cells.x * 2), blk / (cells.x * 2)) * 4 + ivec2(i & 3, i >> 2)) * e, hi), 0);\n"
    "        if (o.z > m.z) m = o;\n"
    "    }\n"
    "    imageStore(dst, g, m);\n"
    "}\n";

static const char fg_synth_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D fa;\n"
    "layout(set = 0, binding = 1) uniform sampler2D fb;\n"
    "layout(set = 0, binding = 2) uniform sampler2D flow;\n"  // pixels of the search, one vector per 16x16 of them
    "layout(set = 0, binding = 3) uniform sampler2D pick;\n"  // fg_pick's
    "layout(set = 0, binding = 4) uniform sampler2D motion;\n"  // fg_motion's
    "layout(set = 0, binding = 6) uniform sampler2D near;\n"  // fg_near's
    "layout(set = 0, binding = 7) uniform sampler2D before;\n"  // fg_motion's for the last picture
    "layout(set = 0, binding = 5, rgba8) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // (as fg_pick's; z below 0: there is no `before`)
    "    vec4 part;\n"
    "} pc;\n"
    "vec2 inv;\n"
    "float t;\n"
    "float diff(vec3 x, vec3 y) {\n"
    "    vec3 d = abs(x - y);\n"
    "    return max(d.r, max(d.g, d.b));\n"
    "}\n"
    "float differ(vec2 p, vec2 v, float most, out vec3 a, out vec3 b) {\n"  // (over `most` it isn't exact: it can't win)
    "    vec2 pa = p - t * v, pb = p + (1.0 - t) * v;\n"
    "    a = textureLod(fa, pa * inv, 0.0).rgb;\n"
    "    b = textureLod(fb, pb * inv, 0.0).rgb;\n"
    "    float e = 2.0 * diff(a, b);\n"
    "    for (int i = 0; i < 8 && e < most * 10.0; i++) {\n"
    "        vec2 o = i < 4 ? vec2(i < 2 ? i * 6 - 3 : 0, i < 2 ? 0 : i * 6 - 15) : vec2((i & 1) * 12 - 6, (i & 2) * 6 - 6);\n"
    "        e += diff(textureLod(fa, (pa + o) * inv, 0.0).rgb, textureLod(fb, (pb + o) * inv, 0.0).rgb);\n"
    "    }\n"
    "    return e / 10.0;\n"
    "}\n"
    "int where(vec2 p, vec2 v) {\n"  // (inside the picture)
    "    vec2 size = vec2(textureSize(fa, 0)), pa = p - t * v, pb = p + (1.0 - t) * v;\n"
    "    return (all(greaterThanEqual(pa, vec2(0.0))) && all(lessThan(pa, size)) ? 1 : 0) + (all(greaterThanEqual(pb, vec2(0.0))) && all(lessThan(pb, size)) ? 2 : 0);\n"
    "}\n"
    // As fg_pick's `first`, and two things more. The game's motion is known for the new picture's pixels only, so where a pixel of
    // the made frame comes from is found by going there and looking. Beside something nearer that moves otherwise there can be
    // two answers: it, and the ground that is behind it by now. `near` (fg_near) says what may have come here in front, and it
    // is taken if the way back confirms it, or the ground cut into heads, leaves and roofs. `other` is the farther one then, for
    // where the pictures disagree about the nearer. And `none`: something nearer hides the place in both pictures.
    "vec2 k, other = vec2(1e9);\n"
    "vec4 m = vec4(0.0);\n"
    "bool none = false;\n"
    "vec4 game(vec2 p, vec2 v) {\n"  // the motion where a pixel at p goes to with v
    "    return texelFetch(motion, clamp(ivec2((p + (1.0 - t) * v) * k), ivec2(0), ivec2(pc.part.xy) - 1), 0);\n"
    "}\n"
    "float was(vec2 p, vec2 v) {\n"  // how near the last picture was where it comes from
    "    return texelFetch(before, clamp(ivec2((p - t * v) * (pc.part.zw * inv)), ivec2(0), ivec2(pc.part.zw) - 1), 0).z;\n"
    "}\n"
    "bool nearer(float a, float b) { return a > b * 1.15 + 1e-5; }\n"
    "vec2 first(vec2 p, out int has) {\n"
    "    vec2 size = vec2(textureSize(fa, 0));\n"
    "    if (pc.a.y > 0.0) {\n"
    "        k = pc.part.xy * inv;\n"
    "        vec4 next = m;\n"
    "        for (int i = 0; i < 4; i++) m = next, next = game(p, m.xy);\n"
    "        bool covered = nearer(next.z, m.z);\n"
    "        vec2 over = next.xy;\n"
    "        if (nearer(m.z, next.z)) over = m.xy, m = next, covered = true;\n"
    "        vec4 c = texelFetch(near, clamp(ivec2(p * k / 8.0), ivec2(0), (ivec2(pc.part.xy) - 1) / 8), 0);\n"
    "        if (c.z > m.z * 1.02 && any(greaterThan(abs(c.xy - m.xy), vec2(1.0)))) {\n"
    "            vec4 n = game(p, c.xy), e = game(p, n.xy);\n"
    "            int in_ = where(p, e.xy);\n"
    "            bool there = in_ != 1 || (pc.a.z > 0.0 && !nearer(e.z, was(p, e.xy)) && !nearer(was(p, e.xy), e.z));\n"
    "            if (min(n.z, e.z) > m.z * 1.02 && abs(n.z - e.z) < e.z * 0.15 && there) {\n"
    "                if (!covered && m.w < 0.5 && where(p, m.xy) == 3) other = m.xy;\n"
    "                m = e, covered = false;\n"
    "            }\n"
    "        }\n"
    "        has = where(p, m.xy);\n"
    "        none = covered && pc.a.z > 0.0 && (has & where(p, over) & 2) != 0 && (has == 2 || was(p, m.xy) > m.z * 1.3);\n"
    "        has &= (covered ? 1 : 3) & (m.w > 0.5 ? 2 : 3);\n"
    "        return m.xy;\n"
    "    }\n"
    "    vec2 k = 1.0 / (16.0 * pc.a.w * vec2(textureSize(flow, 0)));\n"
    "    vec2 v = textureLod(flow, p * k, 0.0).xy * pc.a.w, in_ = abs(v) + 8.0 * pc.a.w;\n"
    "    v = textureLod(flow, clamp(p, in_, max(size - in_, in_)) * k, 0.0).xy * pc.a.w;\n"
    "    has = where(p, v);\n"
    "    return v;\n"
    "}\n"
    // What neither picture has, as the ground between two strands of hair: the mean of what lies as far back beside it, each way
    // the first that a picture has, the closer the more. (The hair itself was there: a black hole.)
    "bool beside(vec2 p, out vec3 c) {\n"
    "    vec4 sum = vec4(0.0);\n"
    "    for (int i = 0; i < 9; i++)\n"
    "        for (float r = 4.0; r < 70.0 && i != 4; r *= 2.0) {\n"
    "            vec2 q = p + r * vec2(i % 3 - 1, i / 3 - 1);\n"
    "            int in_ = where(q, m.xy);\n"
    "            float b = game(q, m.xy).z, a = was(q, m.xy);\n"
    "            bool now = (in_ & 2) != 0 && !nearer(b, m.z) && !nearer(m.z, b);\n"
    "            if (!now && ((in_ & 1) == 0 || nearer(a, m.z) || nearer(m.z, a))) continue;\n"
    "            sum += vec4(now ? textureLod(fb, (q + (1.0 - t) * m.xy) * inv, 0.0).rgb : textureLod(fa, (q - t * m.xy) * inv, 0.0).rgb, 1.0) / (r * r);\n"
    "            break;\n"
    "        }\n"
    "    c = sum.rgb / max(sum.w, 1e-9);\n"
    "    return sum.w > 0.0;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
    "    ivec2 size = imageSize(dst);\n"
    "    if (any(greaterThanEqual(g, size))) return;\n"
    "    t = pc.a.x, inv = 1.0 / vec2(size);\n"
    "    vec2 p = vec2(g) + 0.5;\n"
    "    vec3 best_a, best_b;\n"
    // the first; what fg_pick chose at the four points around the pixel; zero. The same small cost for leaving the first
    "    float leave = pc.a.y > 0.0 ? pc.a.y : 0.01, enough = pc.a.y > 0.0 ? abs(pc.a.z) : 0.015;\n"
    "    int has;\n"
    "    vec2 own = first(p, has);\n"
    "    if (none && beside(p, best_a)) {\n"
    "        imageStore(dst, g, vec4(best_a, 1.0));\n"
    "        return;\n"
    "    }\n"
    "    if (has == 1 || has == 2) {\n"  // at the picture's edge, or beside something nearer: there is nothing to compare
    "        vec2 q = p + ((has == 1 ? 0.0 : 1.0) - t) * own;\n"
    "        imageStore(dst, g, vec4(has == 1 ? textureLod(fa, q * inv, 0.0).rgb : textureLod(fb, q * inv, 0.0).rgb, 1.0));\n"
    "        return;\n"
    "    }\n"
    "    float best = differ(p, own, 1e9, best_a, best_b);\n"
    "    if (best > 0.05 && other.x < 1e8) {\n"
    "        vec3 a, b;\n"
    "        float e = differ(p, other, best, a, b);\n"
    "        if (e < best) best = e, best_a = a, best_b = b;\n"
    "    }\n"
    "    if (best > enough) {\n"
    "        vec2 c = p / (2.0 * pc.a.w);\n"
    "        ivec2 at = ivec2(c), to = ivec2(fract(c.x) < 0.5 ? -1 : 1, fract(c.y) < 0.5 ? -1 : 1), hi = textureSize(pick, 0) - 1;\n"
    "        vec2 one = vec2(1e9), two = vec2(1e9);\n"  // (tried already; mostly all four are the same)
    "        for (int k = 0; k < 5 && best > enough; k++) {\n"
    "            vec2 v = k < 4 ? texelFetch(pick, clamp(at + to * ivec2(k & 1, k >> 1), ivec2(0), hi), 0).xy : vec2(0.0);\n"
    "            if (v == one || v == two) continue;\n"
    "            two = one, one = v;\n"
    "            vec3 a, b;\n"
    "            float e = differ(p, v, best - leave, a, b) + leave;\n"
    "            if (e < best) best = e, best_a = a, best_b = b;\n"
    "        }\n"
    "    }\n"
    "    float agree = 1.0 - smoothstep(0.12, 0.4, best);\n"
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
// the 3x3 neighbours that have HUD in both frames. The blend is done in linear light, as the game's.
// (Not mkw-recomp's: it took k = 0, the frame's own pixel, where there is nothing to measure or the HUD itself moved. At the
// faint rim of a shade, as behind the party and the button hints, too few neighbours count as HUD, and stones of the
// ground stood still there in the moving paving. There k comes from how much the HUD changes the pixel: little, and what
// is behind it shows.)
static const char fg_hud_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(binding = 0) uniform sampler2D fCur;\n"  // this game frame's picture
    "layout(binding = 1) uniform sampler2D sCur;\n"  // ... without the HUD
    "layout(binding = 2) uniform sampler2D fPrev;\n"  // the last game frame's picture
    "layout(binding = 3) uniform sampler2D sPrev;\n"  // ... without the HUD
    "layout(binding = 5, rgba8) uniform image2D dst;\n"  // the made frame without the HUD: only the HUD's pixels are written
    "layout(push_constant) uniform P {\n"
    "    ivec4 a;\n"  // x: 0 sRGB-encoded bytes, 1 PQ (HDR10), 2 linear (scRGB); y: the last frame's pictures are valid;
    // zw: size
    "    uvec4 r[7];\n"  // the panes that move, and those in their way (framegen.c HudPush)
    "} p;\n"
    "ivec2 two(uint v) { return ivec2(bitfieldExtract(int(v), 0, 16), bitfieldExtract(int(v), 16, 16)); }\n"
    "bool in_(ivec2 q, uvec4 r) { return all(greaterThanEqual(q, two(r.x))) && all(lessThan(q, two(r.y))); }\n"
    "bool stays(ivec2 q) { for (int i = 0; i < 7; i++) if (p.r[i].w == 2u && in_(q, p.r[i])) return true; return false; }\n"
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
    // (at: where the HUD's pixel is in the new picture. A pane that moves comes from where it will be, and where it only will
    // be there is none of it yet)
    "    ivec2 at = px;\n"
    "    bool moved = false, gone = false;\n"
    "    if (p.r[0].w == 1u && !stays(px)) {\n"
    "        for (int i = 0; i < 7 && p.r[i].w == 1u && !moved; i++) {\n"
    "            ivec2 q = px + two(p.r[i].z);\n"
    "            if (in_(q, p.r[i]) && all(lessThan(q, sz)) && !stays(q)) moved = true, at = q;\n"
    "            else if (in_(px, p.r[i])) gone = true;\n"
    "        }\n"
    "        if (gone && !moved) return;\n"
    "    }\n"
    "    vec4 fc4 = texelFetch(fCur, at, 0);\n"
    "    vec3 sc = texelFetch(sCur, at, 0).rgb;\n"
    // HUD here: the picture differs from the one without it by more than a quantisation step (in the encoded values)
    "    const float EPS = 1.5 / 255.0;\n"
    "    vec3 dc = abs(fc4.rgb - sc);\n"
    "    if (max(max(dc.r, dc.g), dc.b) <= EPS) return;\n"
    "    vec4 g4 = imageLoad(dst, px);\n"
    "    vec3 fc = lin(fc4.rgb);\n"
    "    sc = lin(sc);\n"
    "    vec3 r = abs(fc - sc) / (max(fc, sc) + 0.02);\n"
    "    float k = 1.0 - smoothstep(0.0, 0.3, max(max(r.r, r.g), r.b));\n"
    "    if (p.a.y != 0 && !moved) {\n"  // (a pane that moves: the HUD isn't the same in both frames there)
    "        ivec2 lo = ivec2(0), hi = sz - 1;\n"
    "        float num = 0.0, den = 0.0, all_ = 0.0;\n"
    "        for (int y = -1; y <= 1; y++)\n"
    "            for (int x = -1; x <= 1; x++) {\n"
    "                ivec2 q = clamp(px + ivec2(x, y), lo, hi);\n"
    "                vec3 f1e = texelFetch(fCur, q, 0).rgb, s1e = texelFetch(sCur, q, 0).rgb;\n"
    "                vec3 f0e = texelFetch(fPrev, q, 0).rgb, s0e = texelFetch(sPrev, q, 0).rgb;\n"
    "                vec3 h1 = abs(f1e - s1e), h0 = abs(f0e - s0e);\n"
    "                if (max(max(h1.r, h1.g), h1.b) <= EPS || max(max(h0.r, h0.g), h0.b) <= EPS) continue;\n"  // HUD in both
    "                vec3 dF = lin(f1e) - lin(f0e), dS = lin(s1e) - lin(s0e);\n"
    "                num += dot(dF, dS), den += dot(dS, dS), all_ += dot(dF, dF);\n"
    "            }\n"
    // enough change behind the HUD to measure against (a few levels of 255 over the neighbourhood), and the picture changed
    // with it: else the HUD itself did
    "        if (den > 9.0 * 1e-4 && (all_ < 0.04 * den || num * num > 0.5 * den * all_)) k = clamp(num / den, 0.0, 1.0);\n"
    "    }\n"
    "    vec3 o = fc + k * (lin(g4.rgb) - sc);\n"
    "    imageStore(dst, px, vec4(enc(o), g4.a));\n"
    "}\n";

// Not mkw-recomp's either: the game's own motion (the camera's and the characters', made for the upscalers) as fg_synth takes
// it, from the last picture to the new one in the picture's pixels. Each pixel takes the vector of the nearest of the 3x3
// around it, so that the edge of a character, smoothed over a pixel or two, moves with it and not with the ground behind.
// Besides that one's depth, and whether something nearer was in front of it in the last picture
static const char fg_motion_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D mv;\n"  // to the last picture, in pixels of its own size
    "layout(set = 0, binding = 1) uniform sampler2D depth;\n"  // (reversed: the nearer the larger)
    "layout(set = 0, binding = 2) uniform sampler2D last;\n"  // what this wrote for the last picture
    "layout(set = 0, binding = 5, rgba16f) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform Params {\n"
    "    vec4 a;\n"  // x, y: the picture's pixels per pixel of the vectors (x below 0: there is no `last`); z, w: the scene's jitter
    "    vec4 part;\n"  // how much of the motion's images is this frame's, x, y, and the last one's, z, w (Dynamic resolution: less than all)
    "} pc;\n"
    "void main() {\n"
    "    ivec2 g = ivec2(gl_GlobalInvocationID.xy), size = ivec2(pc.part.xy);\n"
    "    if (any(greaterThanEqual(g, size))) return;\n"
    "    ivec2 c = min(ivec2(vec2(g) + 0.5 + pc.a.zw), size - 1), at = c;\n"  // (what the picture shows here was drawn there)
    "    float near = texelFetch(depth, c, 0).r;\n"
    "    for (int i = 0; i < 9; i++) {\n"
    "        ivec2 q = clamp(c + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), size - 1);\n"
    "        float d = texelFetch(depth, q, 0).r;\n"
    "        if (d > near) near = d, at = q;\n"
    "    }\n"
    "    vec2 v = texelFetch(mv, at, 0).xy, was = vec2(g) + 0.5 + v;\n"
    "    bool hid = pc.a.x > 0.0 && all(greaterThanEqual(was, vec2(0.0))) && all(lessThan(was, vec2(size))) && texelFetch(last, ivec2(was * (pc.part.zw / pc.part.xy)), 0).z > near * 1.15 + 1e-5;\n"
    "    imageStore(dst, g, vec4(-v * abs(pc.a.xy), near, hid ? 1.0 : 0.0));\n"
    "}\n";
