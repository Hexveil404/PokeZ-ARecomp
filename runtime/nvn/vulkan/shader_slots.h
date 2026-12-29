// Which texture slots a shader samples, by its code's hash, known once it has been translated. A program's keys hold the
// slots with an integer texture of all that the game has bound, and Pokémon Z-A leaves two stencil textures bound (24 and
// 28) that nearly no shader looks at: most programs, with their pipelines, were built twice from the same GLSL, in the
// preparation too. Slots the shader doesn't sample count for nothing (key_slots_mask).
// (runtime/nvn/vulkan/exec.c includes this; tools/test_shader_slots.c tests it alone)
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "../maxwell/shader.h"

#define SLOT_TAB 65536  // (the game has about 20000 shaders, and a first start translates most of them)
static pthread_mutex_t slot_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t h; uint32_t m; } slot_tab[SLOT_TAB];  // (under slot_lock; full: the shader's slots all count)
static void slots_note(uint64_t h, const ShaderInfo *si) {
    if (!h || !si) return;
    uint32_t m = 0;
    for (int i = 0; i < si->ntex; i++) {
        int s = ((int)si->tex[i].handle_offset - 0x20) / 8;  // (translate.c tex_slot)
        if (!si->tex[i].bindless && s >= 0 && s < 32) m |= 1u << s;
    }
    pthread_mutex_lock(&slot_lock);
    uint32_t i = (uint32_t)(h ^ (h >> 31)) & (SLOT_TAB - 1), n = 0;
    while (slot_tab[i].h && slot_tab[i].h != h && n++ < SLOT_TAB / 2) i = (i + 1) & (SLOT_TAB - 1);
    if (n < SLOT_TAB / 2) slot_tab[i].h = h, slot_tab[i].m |= m;
    pthread_mutex_unlock(&slot_lock);
}
static uint32_t slots_sampled(uint64_t h) {  // (all of them: not known yet)
    uint32_t r = ~0u;
    pthread_mutex_lock(&slot_lock);
    for (uint32_t i = (uint32_t)(h ^ (h >> 31)) & (SLOT_TAB - 1), n = 0; h && slot_tab[i].h && n < SLOT_TAB / 2; i = (i + 1) & (SLOT_TAB - 1), n++)
        if (slot_tab[i].h == h) { r = slot_tab[i].m; break; }
    pthread_mutex_unlock(&slot_lock);
    return r;
}
static bool key_slots_mask(ShaderKey *k, uint64_t h) {  // true: the key changed
    if (!k->stencil_slots && !k->sint_slots) return false;
    const uint32_t m = slots_sampled(h), was = k->stencil_slots | k->sint_slots;
    k->stencil_slots &= m, k->sint_slots &= m;
    return (was & ~m) != 0;
}
