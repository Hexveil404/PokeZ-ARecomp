// Programs that differ only in textures their shaders don't sample are one program (runtime/nvn/vulkan/shader_slots.h),
// no GPU:
//  1. a shader not translated yet: every slot with an integer texture counts, as before;
//  2. once translated: only the slots it samples count, and the caller learns whether the key changed;
//  3. more shaders than the table holds: the ones it has no room for keep all their slots, never lose one;
//  4. the shipped lists (runtime/nvn/shader_variants*.txt) hold no record twice, and few that differ only in their slots
//     (x=): a shader that samples a stencil texture in one draw and another kind in the next has both, 3 in 100 records.
//     A list with slots nobody samples has them for most shaders (37 in 100);
//  5. a pipeline the driver's compiler crashed on (runtime/nvn/vulkan/bad_shaders.h): one that only the preparation tried
//     keeps no draw from it, now and after a restart, and isn't in the file that versions from before that read.
// Build: clang -std=gnu11 -O1 -pthread -Iruntime tools/test_shader_slots.c -o build/test-shader-slots (run it in the
// repository's folder)
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn/vulkan/bad_shaders.h"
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

static void restart(uint32_t driver) { for (int i = 0; i < 2; i++) bad_shaders_read(i, driver); }
static int lines(const char *path) {
    FILE *f = fopen(path, "r");
    int n = 0, c;
    while (f && (c = fgetc(f)) != EOF) n += c == '\n';
    if (f) fclose(f);
    return n;
}
static void bad_lists(void) {
    bad_sh_file[BAD_DRAWN] = "build/test-bad-shaders", bad_sh_file[BAD_GUESS] = "build/test-bad-guesses";
    for (int i = 0; i < 2; i++) remove(bad_sh_file[i]);
    const uint32_t drv = 0x9B544000u;  // (NVIDIA's use all 32 bits)
    assert(bad_shader_add(BAD_GUESS, drv, 0xA1, 0xB1) && bad_shader_add(BAD_DRAWN, drv, 0xA2, 0xB2));
    assert(!bad_shader_add(BAD_GUESS, drv, 0xA1, 0xB1));  // (once in the file)
    for (int round = 0; round < 2; round++, restart(drv)) {
        assert(bad_shader_listed(BAD_GUESS, 0xA1, 0xB1) && !bad_shader_listed(BAD_DRAWN, 0xA1, 0xB1));
        assert(bad_shader_listed(BAD_DRAWN, 0xA2, 0xB2) && !bad_shader_listed(BAD_GUESS, 0xA2, 0xB2));
    }
    assert(lines(bad_sh_file[BAD_DRAWN]) == 1 && lines(bad_sh_file[BAD_GUESS]) == 1);
    assert(bad_shader_add(BAD_DRAWN, drv, 0xA1, 0xB1));  // the game's own draw crashes too: listed as ever
    restart(drv);
    assert(bad_shader_listed(BAD_DRAWN, 0xA1, 0xB1));
    restart(drv + 1);  // (another driver starts clean)
    assert(!nbad_sh[BAD_DRAWN] && !nbad_sh[BAD_GUESS]);
    for (int i = 0; i < 2 * BAD_SHADERS_MAX; i++) bad_shader_add(BAD_GUESS, drv, 0x1000 + (uint64_t)i, 1);  // (more than fit)
    restart(drv);
    assert(nbad_sh[BAD_GUESS] == BAD_SHADERS_MAX && nbad_sh[BAD_DRAWN] == 2);  // (and take no room from the others)
    for (int i = 0; i < 2; i++) remove(bad_sh_file[i]);
    printf("compiler crashes: a guess is left out of the preparation only\n");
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
    bad_lists();
    printf("ok\n");
    return 0;
}
