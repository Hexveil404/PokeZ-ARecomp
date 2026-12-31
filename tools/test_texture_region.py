#!/usr/bin/env python3
"""tegra_swizzle_region (runtime/nvn/tegra.c, nvnTextureWriteTexels of a part): a level written in parts is the level written
whole. No game files, no GPU."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parent.parent
SRC = r'''
#include "nvn/tegra.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint32_t seed = 1;
static uint32_t rnd(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }
int main(void) {
    static const uint32_t bpbs[] = {1, 2, 4, 8, 16};
    int bad = 0, n = 0;
    for (int t = 0; t < 400; t++) {
        const uint32_t bpb = bpbs[rnd(5)];
        LevelLayout l = {.wb = 1 + rnd(150), .hb = 1 + rnd(150), .d = rnd(4) ? 1 : 1 + rnd(9), .block_height_log2 = rnd(5)};
        if (l.d > 1) l.block_depth_log2 = rnd(3);
        const uint64_t row = (uint64_t)l.wb * bpb, img = row * l.hb, lin = img * l.d;
        const uint64_t gobs = (l.wb * bpb + 63) / 64, bh = 8u << l.block_height_log2, bd = 1u << l.block_depth_log2;
        const uint64_t size = gobs * 64 * ((l.hb + bh - 1) / bh * bh) * ((l.d + bd - 1) / bd * bd);
        uint8_t *src = malloc(lin), *whole = calloc(1, size), *parts = calloc(1, size + 16);
        for (uint64_t i = 0; i < lin; i++) src[i] = (uint8_t)rnd(256);
        memset(parts + size, 0xA5, 16);
        tegra_swizzle(src, whole, l.wb, l.hb, l.d, bpb, l.block_height_log2, l.block_depth_log2);
        const uint32_t sx = 1 + rnd(l.wb), sy = 1 + rnd(l.hb), sz = 1 + rnd(l.d);
        for (uint32_t z = 0; z < l.d; z += sz) for (uint32_t y = 0; y < l.hb; y += sy) for (uint32_t x = 0; x < l.wb; x += sx) {
            const uint32_t at[3] = {x, y, z};
            const uint32_t s[3] = {sx < l.wb - x ? sx : l.wb - x, sy < l.hb - y ? sy : l.hb - y, sz < l.d - z ? sz : l.d - z};
            tegra_swizzle_region(src + z * img + y * row + (uint64_t)x * bpb, row, img, parts, &l, bpb, at, s);
        }
        n++;
        for (int i = 0; i < 16; i++) if (parts[size + i] != 0xA5) { printf("wrote past the end\n"); bad++; break; }
        if (memcmp(whole, parts, size)) {
            printf("%ux%ux%u, %u bytes, block %u/%u, parts of %ux%ux%u: differs\n", l.wb, l.hb, l.d, bpb, l.block_height_log2,
                   l.block_depth_log2, sx, sy, sz);
            bad++;
        }
        free(src), free(whole), free(parts);
    }
    if (!bad) printf("texture regions: %d levels in parts - ok\n", n);
    return bad != 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    c, exe = Path(d) / 't.c', Path(d) / ('t.exe' if os.name == 'nt' else 't')
    c.write_text(SRC, encoding='utf-8')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-I', str(root / 'runtime'), str(c),
                    str(root / 'runtime/nvn/tegra.c'), '-o', str(exe)], check=True)
    sys.exit(subprocess.run([str(exe)]).returncode)
