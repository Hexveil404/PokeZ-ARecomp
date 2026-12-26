// How far a lookup in a partly drawn image may go: the rows RSCALE_LIMIT.. of a fragment shader's scale table (binding 18,
// maxwell/shader.h). With Dynamic resolution an image's contents take up only its top left part. No Vulkan in here:
// tools/test_rscale_limit.c runs it.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// The last coordinate along one side, in the image's own coordinates: half a texel (and a little, for the rounding) before the
// end of the `part` that is drawn, so that a filter there takes in no undrawn texel. size: of the image that is really bound,
// its view's first level.
static inline float rscale_limit(float part, uint32_t size) {
    const float n = size ? (float)size : 1.0f;
    return (floorf(part * n + 0.5f) - 0.504f) / n;
}

// The rows of n texture slots: x, y the limits and z 1 for a partly drawn image, zeros for a whole one (the shader leaves its
// coordinates as they are). -> how many rows are set: n, or 0 if every image is whole (nearly every draw; rows isn't written).
static inline int rscale_limits(float (*rows)[4], const float (*part)[2], const uint32_t (*size)[2], int n) {
    int first = 0;
    while (first < n && part[first][0] == 1 && part[first][1] == 1) first++;
    if (first == n) return 0;
    memset(rows, 0, (size_t)n * sizeof rows[0]);
    for (int t = first; t < n; t++) {
        if (part[t][0] == 1 && part[t][1] == 1) continue;
        rows[t][0] = rscale_limit(part[t][0], size[t][0]);
        rows[t][1] = rscale_limit(part[t][1], size[t][1]);
        rows[t][2] = 1;
    }
    return n;
}
