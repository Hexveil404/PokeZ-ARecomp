// Player profiles (#371): several people on one PC, each with their own save and settings (runtime/profiles.c).
//
// The main profile is the data folder itself, as before profiles existed: save/ and larecomp.ini (what RecompLauncher,
// bug reports and old installs know). Each other profile is a folder profiles/<name>/ with its own save/ (save_0 and
// its backups) and larecomp.ini. Shared by all: the game files, mods, seeds, caches, fonts.
// The profile in use is the one chosen last on the start screen (profiles/current.txt); for one start,
// LARECOMP_PROFILE=<name> or --profile=<name> (a shortcut per player; the environment wins; "<main>" names the main
// one). LARECOMP_SAVE_DIR / LARECOMP_SETTINGS (test runs) still win over the profile's folders.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RT_PROFILE_NAME_MAX 32  // bytes (UTF-8)
#define RT_PROFILES_MAX 16

// After rt_paths_init (the data root is the working directory), before anything reads the save or the settings.
// arg: --profile's value (NULL: none). A profile named but missing is created (a shortcut made before it existed).
void rt_profile_init(const char *arg);
const char *rt_profile(void);           // the profile in use: "" = the main one
const char *rt_profile_label(const char *name, bool pt);  // what the start screen shows ("Main" / "Principal" for "")
const char *rt_save_root(void);         // holds save_0 and its backups: "save" or "profiles/<name>/save"
const char *rt_settings_path(void);     // "larecomp.ini" or "profiles/<name>/larecomp.ini"
// The profiles there are: the main one ("") first, then the others by name. Returns how many.
int rt_profile_list(char names[][RT_PROFILE_NAME_MAX + 1], int max);
// A name a new profile can take: NULL, or why not (in English and Portuguese: pt).
const char *rt_profile_name_problem(const char *name, bool pt);
// A new profile: its folder, with a copy of the profile in use's settings (the same PC: its video and controller
// choices are a start) and no save (the game starts a new one). false: why says why.
bool rt_profile_create(const char *name, char *why, size_t n);
// From the next start (the start screen starts again right after, same command line): the profile chosen,
// remembered in profiles/current.txt and put in LARECOMP_PROFILE for that restart, so a --profile on the command line
// doesn't take it back. false: it couldn't be written.
bool rt_profile_choose(const char *name);

#ifdef __cplusplus
}
#endif
