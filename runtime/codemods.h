// Where code mods and the SDK go in guest memory (modlib.c, codemods.c).
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// How many code mods run at once. Mods list the programs in memory when they start: exlaunch and Hakkun have room for 13
// (rtld, main, subsdk0-9, sdk), and exlaunch stops the game once its list is full ("TooManyStaticModules"), so one less.
// (Here, not in modlib.h, whose MAX_CODE_MODS is the old limit: a change there builds every code mod's library again.)
#define CODE_MODS 9

// The guest address of each of n code mods (at most CODE_MODS, in load order) in bases, 0: no room for it. Returns the
// SDK's: SDK_BASE, or SDK_BASE_FAR when the mods need more room than there is before SDK_BASE.
uint64_t mods_place(uint64_t main_size, int n, const uint64_t *sizes, uint64_t *bases);
// The SDK's guest address with the code mods that are on now: the game code library has to be built for it.
uint64_t codemods_sdk_base(const char *game_dir);
// The SDK's guest address in the game code library that is loaded.
uint64_t gamelib_sdk_base(void);

#ifdef __cplusplus
}
#endif
