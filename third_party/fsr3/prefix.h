// (ZA Recomp) Included before everything else in FSR 3.1's files (the Makefile's -include); AMD's own files are as shipped, but for
// FFX_FSR3UPSCALER_CONTEXT_SIZE (ffx_fsr3upscaler.h) and ZA_ARRAY_ALIGN (ffx_vk.cpp).
// - FSR 2's library (third_party/fsr2) exports functions of the same names: these are prefixed here.
// - The Microsoft C library's names the SDK uses, for the other compilers.
#pragma once
#define addBarrier ffx3_addBarrier
#define flushBarriers ffx3_flushBarriers
#define setVKObjectName ffx3_setVKObjectName
#define getVKAccessFlagsFromResourceState ffx3_getVKAccessFlagsFromResourceState
#define getVKImageLayoutFromResourceState ffx3_getVKImageLayoutFromResourceState
#define getVKImageUsageFlagsFromResourceUsage ffx3_getVKImageUsageFlagsFromResourceUsage
#define getVKPipelineStageFlagsFromResourceState ffx3_getVKPipelineStageFlagsFromResourceState
#define findMemoryTypeIndex ffx3FindMemoryTypeIndex
#define ffxAssertReport ffx3AssertReport
#define ffxAssertSetPrintingCallback ffx3AssertSetPrintingCallback
#define ffxGetCommandListVK ffx3GetCommandListVK
#define ffxGetDeviceVK ffx3GetDeviceVK
#define ffxGetSurfaceFormatVK ffx3GetSurfaceFormatVK

#ifndef _WIN32
#include <locale>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <wchar.h>
#ifndef FFX_UNUSED
#define FFX_UNUSED(x) ((void)(x))
#endif
#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof((a)[0]))
#endif
static inline int wcscpy_s(wchar_t *d, size_t n, const wchar_t *s) {
    if (!n) return 1;
    wcsncpy(d, s, n - 1), d[n - 1] = 0;
    return 0;
}
#define sprintf_s snprintf
template <size_t N> static inline int wcscpy_s(wchar_t (&d)[N], const wchar_t *s) { return wcscpy_s(d, N, s); }
static inline int strcpy_s(char *d, size_t n, const char *s) {
    if (!n) return 1;
    strncpy(d, s, n - 1), d[n - 1] = 0;
    return 0;
}
#endif
