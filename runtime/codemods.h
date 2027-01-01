// Where code mods and the SDK go in guest memory (modlib.c, codemods.c).
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The guest address of each of n code mods (at most MAX_CODE_MODS, in load order) in bases, 0: no room for it. Returns
// the SDK's: SDK_BASE, or SDK_BASE_FAR when the mods need more room than there is before SDK_BASE. (Not in modlib.h:
// a change there builds every code mod's library again.)
uint64_t mods_place(uint64_t main_size, int n, const uint64_t *sizes, uint64_t *bases);
// The SDK's guest address with the code mods that are on now: the game code library has to be built for it.
uint64_t codemods_sdk_base(const char *game_dir);
// The SDK's guest address in the game code library that is loaded.
uint64_t gamelib_sdk_base(void);

#ifdef __cplusplus
}
#endif
