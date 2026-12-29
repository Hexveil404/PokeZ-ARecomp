// The pipelines this driver's compiler crashed on, by their shaders' hashes, kept between runs in two lists (device.c
// vk_compile_crash_note):
//  BAD_DRAWN: the game drew with it. Never given to the driver again, by nobody: its draws are skipped.
//  BAD_GUESS: its state came out of the game's files (exec.c prep_pair), and the game may never draw with that one. Only the
//  preparation leaves the pair out; a draw's own build still tries, and goes in the first list if it crashes itself.
// The guesses have a file of their own: a version from before them reads its list as ever.
// (device.c includes this; tools/test_shader_slots.c tests it alone)
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum { BAD_DRAWN, BAD_GUESS };
#define BAD_SHADERS_MAX 256
static const char *bad_sh_file[2] = {"cache/gpu_bad_shaders", "cache/gpu_bad_guesses"};
static struct { uint64_t vs, fs; } bad_sh[2][BAD_SHADERS_MAX];
static _Atomic int nbad_sh[2];
static pthread_mutex_t bad_sh_lock = PTHREAD_MUTEX_INITIALIZER;
static bool bad_shader_listed(int list, uint64_t vs, uint64_t fs) {
    int n = atomic_load(&nbad_sh[list]);
    for (int i = 0; i < n; i++) if (bad_sh[list][i].vs == vs && bad_sh[list][i].fs == fs) return true;
    return false;
}
static void bad_shader_keep(int list, uint64_t vs, uint64_t fs) {  // (for this run)
    int n = atomic_load(&nbad_sh[list]);
    if (n < BAD_SHADERS_MAX) bad_sh[list][n].vs = vs, bad_sh[list][n].fs = fs, atomic_store(&nbad_sh[list], n + 1);
}
static bool bad_shader_add(int list, uint32_t driver, uint64_t vs, uint64_t fs) {  // (and the next ones) false: it was there
    pthread_mutex_lock(&bad_sh_lock);
    const bool had = bad_shader_listed(list, vs, fs);
    FILE *f = had ? NULL : fopen(bad_sh_file[list], "a");
    if (!had) bad_shader_keep(list, vs, fs);
    if (f) fprintf(f, "%u %llx %llx\n", driver, (unsigned long long)vs, (unsigned long long)fs), fclose(f);
    pthread_mutex_unlock(&bad_sh_lock);
    return !had;
}
static void bad_shaders_read(int list, uint32_t driver) {  // (another driver's don't count: a new one starts clean)
    FILE *f = fopen(bad_sh_file[list], "r");
    unsigned drv;
    unsigned long long v, s;
    atomic_store(&nbad_sh[list], 0);
    while (f && fscanf(f, "%u %llx %llx", &drv, &v, &s) == 3) if (drv == driver) bad_shader_keep(list, v, s);
    if (f) fclose(f);
}
