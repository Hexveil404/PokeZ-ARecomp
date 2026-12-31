// Pokémon Z-A: which of its packs a place in arc/data.trpfs belongs to, for the log (fs.c fs_log_last_reads).
// The end of data.trpfs is a FlatBuffer table: the FNV-1a 64 hashes of the packs' names (field 0) and where each pack
// begins (field 1, ascending). arc/data.trpfd has the names (field 1). Both can be a mod's or a damaged file: every
// place is checked against the size before it is read.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const uint8_t *p; uint64_t n; } PackBuf;
static inline uint64_t pack_get(PackBuf b, uint64_t at, int size) {  // (0 outside)
    uint64_t v = 0;
    if (at <= b.n && (uint64_t)size <= b.n - at) memcpy(&v, b.p + at, (size_t)size);
    return v;
}
// The root table's vector in a field: where its items begin, *count of them (0: not there, or not all of it)
static inline uint64_t pack_vector(PackBuf b, int field, uint64_t item, uint64_t *count) {
    *count = 0;
    uint64_t root = pack_get(b, 0, 4), vt = root - (uint64_t)(int64_t)(int32_t)pack_get(b, root, 4);
    if (pack_get(b, vt, 2) < (uint64_t)(6 + 2 * field)) return 0;
    uint64_t in = pack_get(b, vt + 4 + 2 * (uint64_t)field, 2), v = root + in + pack_get(b, root + in, 4), n = pack_get(b, v, 4);
    if (!in || v > b.n || b.n - v < 4 || (b.n - v - 4) / item < n) return 0;
    *count = n;
    return v + 4;
}
// index: data.trpfs from its table on, list: data.trpfd. off: a place in data.trpfs. The pack's name (not ended by a 0:
// *len) or NULL, *start: where the pack begins
static inline const char *pack_name_at(PackBuf index, PackBuf list, uint64_t off, uint64_t *start, int *len) {
    uint64_t nh, no, nn, h = pack_vector(index, 0, 8, &nh), o = pack_vector(index, 1, 8, &no), s = pack_vector(list, 1, 4, &nn);
    if (!no || nh != no || pack_get(index, o, 8) > off) return NULL;
    uint64_t lo = 0, hi = no;  // (the last pack that begins at or before off)
    while (hi - lo > 1) {
        uint64_t mid = (lo + hi) / 2;
        if (pack_get(index, o + 8 * mid, 8) <= off) lo = mid;
        else hi = mid;
    }
    uint64_t want = pack_get(index, h + 8 * lo, 8);
    *start = pack_get(index, o + 8 * lo, 8);
    for (uint64_t i = 0; i < nn; i++) {
        uint64_t e = s + 4 * i, at = e + pack_get(list, e, 4), n = pack_get(list, at, 4), x = 0xCBF29CE484222645ull;
        if (at > list.n || list.n - at < 4 || n > list.n - at - 4 || n > 512) continue;
        for (uint64_t k = 0; k < n; k++) x = (x ^ list.p[at + 4 + k]) * 0x100000001B3ull;
        if (x == want) { *len = (int)n; return (const char *)list.p + at + 4; }
    }
    return NULL;
}
