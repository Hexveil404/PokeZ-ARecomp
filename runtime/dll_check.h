// Whether a DLL the program loads by its own name is there to be loaded (Windows, platform/windows.c): F1 and the
// loaders' log lines name the file, the folder and what is wrong with it.
#pragma once
#ifdef _WIN32
#ifdef __cplusplus
extern "C" {
#endif
#define DLL_MISSING 2  // (ERROR_FILE_NOT_FOUND)
// The program's folder in UTF-8 (rt_exe_dir is in the ANSI code page: not what ImGui draws)
const char *dll_folder(void);
// rel: the file, from the program's folder. 0: there and Windows can map it; else Windows' error number (DLL_MISSING;
// 193: not a DLL, or a damaged one). Only mapped as data: none of its code runs, so it can be asked again at any time - a
// file put back since the start is seen.
unsigned dll_check(const char *rel);
#ifdef __cplusplus
}
#endif
#endif
