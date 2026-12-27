// Programs that differ only in textures their shaders don't sample are one program (runtime/nvn/vulkan/shader_slots.h),
// no GPU:
//  1. a shader not translated yet: every slot with an integer texture counts, as before;
//  2. once translated: only the slots it samples count, and the caller learns whether the key changed;
//  3. more shaders than the table holds: the ones it has no room for keep all their slots, never lose one;
//  4. the shipped lists (runtime/nvn/shader_variants*.txt) hold no record twice, and few that differ only in their slots
//     (x=): a shader that samples a stencil texture in one draw and another kind in the next has both, 3 in 100 records.
//     A list with slots nobody samples has them for most shaders (37 in 100).
// Build: clang -std=gnu11 -O1 -pthread -Iruntime tools/test_shader_slots.c -o build/test-shader-slots (run it in the
// repository's folder)
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn/vulkan/shader_slots.h"

static void translated(uint64_t hash, const int *slots, int n, int bindless_slot) {
    static ShaderInfo si;
    memset(&si, 0, sizeof si);
    for (int i = 0; i < n; i++) si.tex[si.ntex++].handle_offset = 0x20 + slots[i] * 8;
    if (bindless_slot >= 0) si.tex[si.ntex].bindless = true, si.tex[si.ntex++].handle_offset = 0x20 + bindless_slot * 8;
    slots_note(hash, &si);
}

static const char *without_slots(const char *line, char out[4096]) {
    snprintf(out, 4096, "%s", line);
    char *x = strstr(out, " x=");
    if (x) { char *e = strchr(x + 1, ' '); if (e) memmove(x, e, strlen(e) + 1); else *x = 0; }
    return out;
}
static int by_text(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void list_check(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("%s: not found (run this in the repository's folder)\n", path); exit(1); }
    static char *line[40000], buf[4096];
    int n = 0, twice = 0, slots = 0;
    while (n < 40000 && fgets(buf, sizeof buf, f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        if (buf[0] == 'G' || buf[0] == 'C') line[n++] = strdup(buf);
    }
    fclose(f);
    qsort(line, (size_t)n, sizeof *line, by_text);
    for (int i = 1; i < n; i++) twice += !strcmp(line[i], line[i - 1]);
    for (int i = 0; i < n; i++) {
        char *l = strdup(without_slots(line[i], buf));
        free(line[i]), line[i] = l;
    }
    qsort(line, (size_t)n, sizeof *line, by_text);
    for (int i = 1; i < n; i++) slots += !strcmp(line[i], line[i - 1]);
    printf("%s: %d records, %d twice, %d differ from another only in their slots\n", path, n, twice, slots);
    assert(n > 100 && twice == 0 && slots * 20 < n);
    for (int i = 0; i < n; i++) free(line[i]);
}

int main(void) {
    const uint32_t bound = 1u << 24 | 1u << 28;  // (the two stencil textures Pokémon Z-A leaves bound)
    // 1. not translated yet
    ShaderKey k = {.stencil_slots = bound, .sint_slots = 4};
    assert(!key_slots_mask(&k, 0x1234) && k.stencil_slots == bound && k.sint_slots == 4);
    // 2. translated: samples slots 0, 2 and 24
    translated(0x1234, (const int[]){0, 2, 24}, 3, 28);
    assert(slots_sampled(0x1234) == (1u | 1u << 2 | 1u << 24));
    assert(key_slots_mask(&k, 0x1234) && k.stencil_slots == 1u << 24 && k.sint_slots == 4);
    assert(!key_slots_mask(&k, 0x1234));  // (nothing left to take out)
    translated(0x5678, (const int[]){1}, 1, -1);
    ShaderKey a = {.stencil_slots = bound}, b = {.stencil_slots = 1u << 28}, c = {0};
    key_slots_mask(&a, 0x5678), key_slots_mask(&b, 0x5678), key_slots_mask(&c, 0x5678);
    assert(!memcmp(&a, &b, sizeof a) && !memcmp(&a, &c, sizeof a));  // (three draws, one program)
    printf("keys: only the slots a shader samples count\n");
    // 3. a full table
    const int many = 100000;  // (more than SLOT_TAB)
    for (int i = 1; i <= many; i++) translated((uint64_t)i * 0x9E3779B97F4A7C15ull, (const int[]){i & 31}, 1, -1);
    int known = 0;
    for (int i = 1; i <= many; i++) {
        uint32_t m = slots_sampled((uint64_t)i * 0x9E3779B97F4A7C15ull);
        assert(m == 1u << (i & 31) || m == ~0u);
        known += m != ~0u;
    }
    assert(known >= 8192 && slots_sampled(0) == ~0u);
    printf("table: %d of %d shaders known, the others keep every slot\n", known, many);
    // 4. the shipped lists
    list_check("runtime/nvn/shader_variants.txt");
    list_check("runtime/nvn/shader_variants_za.txt");
    printf("ok\n");
    return 0;
}
