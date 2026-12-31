// Intel XeSS Super Resolution for the temporal anti-aliasing (exec.c fsr2_copy): fed what FSR 2 and DLSS are fed - the
// jittered picture, the scene's depth (reversed), the motion vectors.
//
// No file of Intel's is compiled in or shipped. libxess.dll is the player's own copy, next to lasrecomp.exe, loaded at run
// time; the few types used are declared here from the documented interface of XeSS 1.3 to 3 (plain C, 8 byte packing).
//
// XeSS makes its own images, pipelines and descriptors on our device and records compute work into a command buffer it is
// handed. It wants its inputs in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL and makes no barriers for them (to_layout).
#include "vk_xess.h"
#include "xess_rules.h"
#include "vk.h"
#include "record.h"
#include "vk_framegen.h"  // (vk_fg_queue_lock)
#include "../../rt.h"
#include "../../platform.h"
#include "../../settings.h"
#include "../../dll_check.h"

#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <wintrust.h>
#include <softpub.h>
#include <d3d12.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t x, y; } X2;  // a size, or a place in an image
typedef struct { VkImageView view; VkImage image; VkImageSubresourceRange range; VkFormat format; uint32_t w, h; } XView;
typedef struct {  // one frame
    XView color, velocity, depth, exposure_tex, mask, out;
    float jx, jy, exposure;
    uint32_t reset, w, h;  // (w, h: the part of the inputs that holds the picture)
    X2 color_base, mv_base, depth_base, mask_base, reserved, out_base;
} XExec;
typedef struct {
    X2 out;
    int quality;
    uint32_t flags, node, visible;
    VkDeviceMemory buf_heap;
    uint64_t buf_off;
    VkDeviceMemory tex_heap;
    uint64_t tex_off;
    VkPipelineCache cache;
} XInit;
typedef struct { uint16_t major, minor, patch, reserved; } XVer;
typedef struct { uint32_t descriptors; uint64_t buf, tex; } XProps;
_Static_assert(sizeof(XView) == 48 && sizeof(XExec) == 360 && sizeof(XInit) == 64 && sizeof(XVer) == 8 && sizeof(XProps) == 24, "libxess's interface");
enum { XF_INVERTED_DEPTH = 1 << 1, XF_LDR = 1 << 6, XESS_FLAGS = XF_LDR | XF_INVERTED_DEPTH };
typedef int XResult;  // 0 done, above 0 a warning, below 0 an error
enum { XE_UNSUPPORTED_DEVICE = -1, XE_UNSUPPORTED_DRIVER = -2, XE_IN_PROGRESS = -9 };
typedef struct XContext XContext;
typedef void (*XLog)(const char *msg, int level);  // (level: 0 debug, 1 info, 2 warning, 3 error)

#define XESS_FUNCTIONS(F) \
    F(GetVersion, (XVer *)) \
    F(VKGetRequiredInstanceExtensions, (uint32_t *, const char *const **, uint32_t *)) \
    F(VKGetRequiredDeviceExtensions, (VkInstance, VkPhysicalDevice, uint32_t *, const char *const **)) \
    F(VKGetRequiredDeviceFeatures, (VkInstance, VkPhysicalDevice, void **)) \
    F(VKCreateContext, (VkInstance, VkPhysicalDevice, VkDevice, XContext **)) \
    F(VKBuildPipelines, (XContext *, VkPipelineCache, bool, uint32_t)) \
    F(GetPipelineBuildStatus, (XContext *)) \
    F(VKInit, (XContext *, const XInit *)) \
    F(VKExecute, (XContext *, VkCommandBuffer, const XExec *)) \
    F(GetProperties, (XContext *, const X2 *, XProps *)) \
    F(GetOptimalInputResolution, (XContext *, const X2 *, int, X2 *, X2 *, X2 *)) \
    F(SetLoggingCallback, (XContext *, int, XLog)) \
    F(IsOptimalDriver, (XContext *)) \
    F(DestroyContext, (XContext *))
#define F(name, args) typedef XResult (*XFn_##name) args;
XESS_FUNCTIONS(F)
#undef F

// The feature structures known here: a chain of the library's is read by them, and ours compared with it. (All are a header
// and then VkBool32s. One that isn't listed can't be read, and XeSS stays off.) Vulkan's own first: is_core
#define FEATURES(S) \
    S(VkPhysicalDeviceFeatures2, FEATURES_2, features.robustBufferAccess, features.inheritedQueries) \
    S(VkPhysicalDeviceVulkan11Features, VULKAN_1_1_FEATURES, storageBuffer16BitAccess, shaderDrawParameters) \
    S(VkPhysicalDeviceVulkan12Features, VULKAN_1_2_FEATURES, samplerMirrorClampToEdge, subgroupBroadcastDynamicId) \
    S(VkPhysicalDeviceVulkan13Features, VULKAN_1_3_FEATURES, robustImageAccess, maintenance4) \
    S(VkPhysicalDeviceVulkan14Features, VULKAN_1_4_FEATURES, globalPriorityQuery, pushDescriptor) \
    S(VkPhysicalDevice16BitStorageFeatures, 16BIT_STORAGE_FEATURES, storageBuffer16BitAccess, storageInputOutput16) \
    S(VkPhysicalDeviceVariablePointersFeatures, VARIABLE_POINTERS_FEATURES, variablePointersStorageBuffer, variablePointers) \
    S(VkPhysicalDeviceShaderDrawParametersFeatures, SHADER_DRAW_PARAMETERS_FEATURES, shaderDrawParameters, shaderDrawParameters) \
    S(VkPhysicalDevice8BitStorageFeatures, 8BIT_STORAGE_FEATURES, storageBuffer8BitAccess, storagePushConstant8) \
    S(VkPhysicalDeviceShaderAtomicInt64Features, SHADER_ATOMIC_INT64_FEATURES, shaderBufferInt64Atomics, shaderSharedInt64Atomics) \
    S(VkPhysicalDeviceShaderFloat16Int8Features, SHADER_FLOAT16_INT8_FEATURES, shaderFloat16, shaderInt8) \
    S(VkPhysicalDeviceDescriptorIndexingFeatures, DESCRIPTOR_INDEXING_FEATURES, shaderInputAttachmentArrayDynamicIndexing, runtimeDescriptorArray) \
    S(VkPhysicalDeviceScalarBlockLayoutFeatures, SCALAR_BLOCK_LAYOUT_FEATURES, scalarBlockLayout, scalarBlockLayout) \
    S(VkPhysicalDeviceUniformBufferStandardLayoutFeatures, UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES, uniformBufferStandardLayout, uniformBufferStandardLayout) \
    S(VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures, SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES, shaderSubgroupExtendedTypes, shaderSubgroupExtendedTypes) \
    S(VkPhysicalDeviceHostQueryResetFeatures, HOST_QUERY_RESET_FEATURES, hostQueryReset, hostQueryReset) \
    S(VkPhysicalDeviceTimelineSemaphoreFeatures, TIMELINE_SEMAPHORE_FEATURES, timelineSemaphore, timelineSemaphore) \
    S(VkPhysicalDeviceBufferDeviceAddressFeatures, BUFFER_DEVICE_ADDRESS_FEATURES, bufferDeviceAddress, bufferDeviceAddressMultiDevice) \
    S(VkPhysicalDeviceVulkanMemoryModelFeatures, VULKAN_MEMORY_MODEL_FEATURES, vulkanMemoryModel, vulkanMemoryModelAvailabilityVisibilityChains) \
    S(VkPhysicalDeviceImageRobustnessFeatures, IMAGE_ROBUSTNESS_FEATURES, robustImageAccess, robustImageAccess) \
    S(VkPhysicalDeviceInlineUniformBlockFeatures, INLINE_UNIFORM_BLOCK_FEATURES, inlineUniformBlock, descriptorBindingInlineUniformBlockUpdateAfterBind) \
    S(VkPhysicalDevicePipelineCreationCacheControlFeatures, PIPELINE_CREATION_CACHE_CONTROL_FEATURES, pipelineCreationCacheControl, pipelineCreationCacheControl) \
    S(VkPhysicalDevicePrivateDataFeatures, PRIVATE_DATA_FEATURES, privateData, privateData) \
    S(VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures, SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES, shaderDemoteToHelperInvocation, shaderDemoteToHelperInvocation) \
    S(VkPhysicalDeviceShaderTerminateInvocationFeatures, SHADER_TERMINATE_INVOCATION_FEATURES, shaderTerminateInvocation, shaderTerminateInvocation) \
    S(VkPhysicalDeviceSubgroupSizeControlFeatures, SUBGROUP_SIZE_CONTROL_FEATURES, subgroupSizeControl, computeFullSubgroups) \
    S(VkPhysicalDeviceSynchronization2Features, SYNCHRONIZATION_2_FEATURES, synchronization2, synchronization2) \
    S(VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures, ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES, shaderZeroInitializeWorkgroupMemory, shaderZeroInitializeWorkgroupMemory) \
    S(VkPhysicalDeviceDynamicRenderingFeatures, DYNAMIC_RENDERING_FEATURES, dynamicRendering, dynamicRendering) \
    S(VkPhysicalDeviceShaderIntegerDotProductFeatures, SHADER_INTEGER_DOT_PRODUCT_FEATURES, shaderIntegerDotProduct, shaderIntegerDotProduct) \
    S(VkPhysicalDeviceMaintenance4Features, MAINTENANCE_4_FEATURES, maintenance4, maintenance4) \
    S(VkPhysicalDeviceGlobalPriorityQueryFeatures, GLOBAL_PRIORITY_QUERY_FEATURES, globalPriorityQuery, globalPriorityQuery) \
    S(VkPhysicalDeviceShaderSubgroupRotateFeatures, SHADER_SUBGROUP_ROTATE_FEATURES, shaderSubgroupRotate, shaderSubgroupRotateClustered) \
    S(VkPhysicalDeviceShaderFloatControls2Features, SHADER_FLOAT_CONTROLS_2_FEATURES, shaderFloatControls2, shaderFloatControls2) \
    S(VkPhysicalDeviceShaderExpectAssumeFeatures, SHADER_EXPECT_ASSUME_FEATURES, shaderExpectAssume, shaderExpectAssume) \
    S(VkPhysicalDeviceMaintenance5Features, MAINTENANCE_5_FEATURES, maintenance5, maintenance5) \
    S(VkPhysicalDeviceMaintenance6Features, MAINTENANCE_6_FEATURES, maintenance6, maintenance6) \
    S(VkPhysicalDevicePipelineProtectedAccessFeatures, PIPELINE_PROTECTED_ACCESS_FEATURES, pipelineProtectedAccess, pipelineProtectedAccess) \
    S(VkPhysicalDevicePipelineRobustnessFeatures, PIPELINE_ROBUSTNESS_FEATURES, pipelineRobustness, pipelineRobustness) \
    S(VkPhysicalDeviceHostImageCopyFeatures, HOST_IMAGE_COPY_FEATURES, hostImageCopy, hostImageCopy) \
    S(VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT, MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, mutableDescriptorType, mutableDescriptorType) \
    S(VkPhysicalDeviceCooperativeMatrixFeaturesKHR, COOPERATIVE_MATRIX_FEATURES_KHR, cooperativeMatrix, cooperativeMatrixRobustBufferAccess) \
    S(VkPhysicalDeviceCooperativeMatrixFeaturesNV, COOPERATIVE_MATRIX_FEATURES_NV, cooperativeMatrix, cooperativeMatrixRobustBufferAccess) \
    S(VkPhysicalDeviceCooperativeMatrix2FeaturesNV, COOPERATIVE_MATRIX_2_FEATURES_NV, cooperativeMatrixWorkgroupScope, cooperativeMatrixBlockLoads) \
    S(VkPhysicalDeviceCooperativeVectorFeaturesNV, COOPERATIVE_VECTOR_FEATURES_NV, cooperativeVector, cooperativeVectorTraining) \
    S(VkPhysicalDeviceShaderFloat8FeaturesEXT, SHADER_FLOAT8_FEATURES_EXT, shaderFloat8, shaderFloat8CooperativeMatrix) \
    S(VkPhysicalDeviceShaderBfloat16FeaturesKHR, SHADER_BFLOAT16_FEATURES_KHR, shaderBFloat16Type, shaderBFloat16CooperativeMatrix) \
    S(VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT, SHADER_REPLICATED_COMPOSITES_FEATURES_EXT, shaderReplicatedComposites, shaderReplicatedComposites) \
    S(VkPhysicalDeviceShaderAtomicFloatFeaturesEXT, SHADER_ATOMIC_FLOAT_FEATURES_EXT, shaderBufferFloat32Atomics, sparseImageFloat32AtomicAdd) \
    S(VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT, SHADER_ATOMIC_FLOAT_2_FEATURES_EXT, shaderBufferFloat16Atomics, sparseImageFloat32AtomicMinMax) \
    S(VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT, SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT, shaderImageInt64Atomics, sparseImageInt64Atomics) \
    S(VkPhysicalDeviceShaderIntegerFunctions2FeaturesINTEL, SHADER_INTEGER_FUNCTIONS_2_FEATURES_INTEL, shaderIntegerFunctions2, shaderIntegerFunctions2) \
    S(VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR, SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_FEATURES_KHR, shaderSubgroupUniformControlFlow, shaderSubgroupUniformControlFlow) \
    S(VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR, SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR, shaderMaximalReconvergence, shaderMaximalReconvergence) \
    S(VkPhysicalDeviceShaderQuadControlFeaturesKHR, SHADER_QUAD_CONTROL_FEATURES_KHR, shaderQuadControl, shaderQuadControl) \
    S(VkPhysicalDeviceShaderClockFeaturesKHR, SHADER_CLOCK_FEATURES_KHR, shaderSubgroupClock, shaderDeviceClock) \
    S(VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR, WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR, workgroupMemoryExplicitLayout, workgroupMemoryExplicitLayout16BitAccess) \
    S(VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR, COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR, computeDerivativeGroupQuads, computeDerivativeGroupLinear) \
    S(VkPhysicalDeviceRobustness2FeaturesEXT, ROBUSTNESS_2_FEATURES_EXT, robustBufferAccess2, nullDescriptor) \
    S(VkPhysicalDeviceDescriptorBufferFeaturesEXT, DESCRIPTOR_BUFFER_FEATURES_EXT, descriptorBuffer, descriptorBufferPushDescriptors) \
    S(VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT, TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT, texelBufferAlignment, texelBufferAlignment) \
    S(VkPhysicalDeviceMemoryPriorityFeaturesEXT, MEMORY_PRIORITY_FEATURES_EXT, memoryPriority, memoryPriority) \
    S(VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT, PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT, pageableDeviceLocalMemory, pageableDeviceLocalMemory) \
    S(VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR, PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, pipelineExecutableInfo, pipelineExecutableInfo) \
    S(VkPhysicalDevicePipelineBinaryFeaturesKHR, PIPELINE_BINARY_FEATURES_KHR, pipelineBinaries, pipelineBinaries) \
    S(VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT, SHADER_MODULE_IDENTIFIER_FEATURES_EXT, shaderModuleIdentifier, shaderModuleIdentifier) \
    S(VkPhysicalDeviceShaderObjectFeaturesEXT, SHADER_OBJECT_FEATURES_EXT, shaderObject, shaderObject)
#define S(type, st, a, b) K_##type,
enum { FEATURES(S) N_KNOWN };
#undef S
typedef union {
    VkBaseOutStructure head;
#define S(type, st, a, b) type u_##type;
    FEATURES(S)
#undef S
} Features;
static const struct { VkStructureType t; const char *name; size_t first; int n; } known[N_KNOWN] = {
#define S(type, st, a, b) {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_##st, #type, offsetof(type, a), (int)((offsetof(type, b) - offsetof(type, a)) / sizeof(VkBool32)) + 1},
    FEATURES(S)
#undef S
};

static struct {
#define F(name, args) XFn_##name name;
    XESS_FUNCTIONS(F)
#undef F
    bool lib;       // loaded, all of its functions there
    XVer version;
    volatile int state, why, code;  // XESS_*, XESS_WHY_* with its error number (F1 reads them from another thread)
    volatile LONG look;             // (vk_xess_look_again)
    unsigned key;   // (the settings it failed with: vk_taa_settings_key)
    int bad;
    XContext *ctx;
    int left, left_code;   // contexts left as they are after an error (abandon), the last one's
    unsigned long thread;  // (the one that made the context: the library wants all calls from one)
    uint64_t t0;           // (when the build began)
    uint32_t ow, oh;       // the output size it is set up for (0: not yet)
    int mode;              // ... and the mode (xess_modes)
    X2 least;              // the smallest input it takes then, by the library's word (0: not known)
    bool restart;          // the next frame starts the history again
    // the device (device.c)
    bool ready;    // made with the file there: what it is known to need is on where the GPU has it
    bool asked;    // ... and with what the library itself asked for
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    char ext[64][VK_MAX_EXTENSION_NAME_SIZE];  // what is on
    uint32_t n_ext;
    Features on[N_KNOWN];
    void *chain;  // (through them)
} X;

extern unsigned vk_taa_settings_key(void);  // (exec.c)
extern bool vk_upscale_fail_test(void);

static int xess_switch(void) {  // LARECOMP_XESS; -1: not set
    static int v = -2;
    if (v == -2) {
        const char *e = getenv("LARECOMP_XESS");
        v = e && *e ? atoi(e) != 0 : -1;
    }
    return v;
}
bool vk_xess_forced(void) { return xess_switch() == 1; }

static bool fail(int why, int code) {
    X.why = why, X.code = code, X.state = XESS_FAILED;
    return false;
}

// ================================================================== the library
// The version of a DLL (its resource; mapped as data, so none of its code runs): major << 16 | minor, 0: not there
static unsigned dll_version(const wchar_t *name) {
    HMODULE m = LoadLibraryExW(name, NULL, LOAD_LIBRARY_AS_DATAFILE);
    if (!m) return 0;
    unsigned v = 0;
    HRSRC r = FindResourceW(m, MAKEINTRESOURCEW(1), (LPCWSTR)RT_VERSION);
    HGLOBAL g = r ? LoadResource(m, r) : NULL;
    const char *p = g ? LockResource(g) : NULL;
    // (VS_VERSIONINFO: three 16-bit words, "VS_VERSION_INFO" with its end, then VS_FIXEDFILEINFO at the next multiple of 4)
    if (p && SizeofResource(m, r) >= 40 + sizeof(VS_FIXEDFILEINFO)) {
        VS_FIXEDFILEINFO i;
        memcpy(&i, p + 40, sizeof i);
        if (i.dwSignature == 0xFEEF04BD) v = i.dwFileVersionMS;
    }
    FreeLibrary(m);
    return v;
}

// Whether the file at path carries a valid Authenticode signature whose signer is Intel Corporation. libxess.dll is the
// player's own copy: any file of that name next to the exe would otherwise run once XeSS is chosen. Checked before it is
// loaded (WinVerifyTrust reads the file, none of its code runs). wintrust.dll and crypt32.dll from System32 only, looked up
// at run time: nothing more to link. signer: the name found (empty: none); the result: 0 Intel's, else Windows' error
// (TRUST_E_NOSIGNATURE, a broken signature...) or -1 signed, but by someone else
typedef LONG(WINAPI *WinVerifyTrustFn)(HWND, GUID *, LPVOID);
typedef CRYPT_PROVIDER_DATA *(WINAPI *ProvDataFn)(HANDLE);
typedef CRYPT_PROVIDER_SGNR *(WINAPI *ProvSignerFn)(CRYPT_PROVIDER_DATA *, DWORD, BOOL, DWORD);
typedef DWORD(WINAPI *CertNameFn)(PCCERT_CONTEXT, DWORD, DWORD, void *, LPWSTR, DWORD);
static long intel_signed(const wchar_t *path, char *signer, size_t cap) {
    signer[0] = 0;
    HMODULE wt = LoadLibraryExW(L"wintrust.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE cr = LoadLibraryExW(L"crypt32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    WinVerifyTrustFn verify = wt ? (WinVerifyTrustFn)(void *)GetProcAddress(wt, "WinVerifyTrust") : NULL;
    ProvDataFn prov = wt ? (ProvDataFn)(void *)GetProcAddress(wt, "WTHelperProvDataFromStateData") : NULL;
    ProvSignerFn sgnr = wt ? (ProvSignerFn)(void *)GetProcAddress(wt, "WTHelperGetProvSignerFromChain") : NULL;
    CertNameFn name = cr ? (CertNameFn)(void *)GetProcAddress(cr, "CertGetNameStringW") : NULL;
    if (!verify || !prov || !sgnr || !name) return GetLastError() ? (long)GetLastError() : -1;  // (never 0: not checked)
    WINTRUST_FILE_INFO fi = {.cbStruct = sizeof fi, .pcwszFilePath = path};
    WINTRUST_DATA wd = {.cbStruct = sizeof wd, .dwUIChoice = WTD_UI_NONE, .fdwRevocationChecks = WTD_REVOKE_NONE,
                        .dwUnionChoice = WTD_CHOICE_FILE, .pFile = &fi, .dwStateAction = WTD_STATEACTION_VERIFY,
                        .dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL};  // (no network: a certificate's revocation isn't fetched)
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    long r = verify((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    if (r == 0) {
        CRYPT_PROVIDER_DATA *pd = prov(wd.hWVTStateData);
        CRYPT_PROVIDER_SGNR *s = pd ? sgnr(pd, 0, FALSE, 0) : NULL;
        wchar_t w[256] = {0};
        if (s && s->csCertChain && s->pasCertChain && s->pasCertChain[0].pCert)
            name(s->pasCertChain[0].pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, w, 256);
        WideCharToMultiByte(CP_UTF8, 0, w, -1, signer, (int)cap, NULL, NULL);
        if (wcscmp(w, L"Intel Corporation")) r = -1;
    }
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    verify((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    return r;
}

static bool load(void) {
    if (X.lib) return true;
    unsigned e = dll_check("libxess.dll");
    if (e) {
        if (e == DLL_MISSING) LOG("[xess] libxess.dll is missing from %s\n", dll_folder());
        else LOG("[xess] libxess.dll in %s can't be loaded (error %u)\n", dll_folder(), e);
        return fail(XESS_WHY_FILE, (int)e);
    }
    // Microsoft's runtime, 14.40 or newer (Intel's guide): code built for it crashes in an older one, it isn't refused
    const unsigned rt = dll_version(L"msvcp140.dll");
    if (rt < (14u << 16 | 40)) {
        LOG("[xess] Microsoft's Visual C++ runtime is %u.%u here (0.0: missing), libxess.dll needs 14.40 or newer\n", rt >> 16, rt & 0xFFFF);
        return fail(XESS_WHY_RUNTIME, 0);
    }
    char u[1400];
    wchar_t path[1400];
    snprintf(u, sizeof u, "%s\\libxess.dll", dll_folder());
    if (!MultiByteToWideChar(CP_UTF8, 0, u, -1, path, 1400)) return fail(XESS_WHY_LOAD, (int)GetLastError());
    char who[256];
    const long sig = intel_signed(path, who, sizeof who);
    if (sig) {
        if (sig == -1) LOG("[xess] %s is signed by \"%s\", not Intel Corporation: not loaded\n", u, who);
        else LOG("[xess] %s has no valid signature of Intel's (error %08lx): not loaded\n", u, (unsigned long)sig);
        return fail(XESS_WHY_UNSIGNED, (int)sig);
    }
    LOG("[xess] %s is signed by Intel Corporation\n", u);
    uint64_t t0 = plat_now_ns();
    HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {  // (126: one of the DLLs it needs itself is missing - the other files of that runtime)
        e = GetLastError();
        LOG("[xess] %s didn't load: error %u\n", u, e);
        return fail(e == ERROR_MOD_NOT_FOUND ? XESS_WHY_RUNTIME : XESS_WHY_LOAD, (int)e);
    }
#define F(name, args) \
    X.name = (XFn_##name)(void *)GetProcAddress(m, "xess" #name); \
    if (!X.name) { LOG("[xess] %s has no xess" #name ": too old, or not Intel's\n", u); FreeLibrary(m); return fail(XESS_WHY_OLD, 0); }
    XESS_FUNCTIONS(F)
#undef F
    XResult r = X.GetVersion(&X.version);
    LOG("[xess] XeSS %u.%u.%u (%d), %s, loaded in %.0f ms\n", X.version.major, X.version.minor, X.version.patch, r, u, (plat_now_ns() - t0) / 1e6);
    X.lib = true;
    return true;
}

// ================================================================== the device
static bool has(const VkExtensionProperties *p, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, name)) return true;
    return false;
}
static void add_ext(const char *name, const VkExtensionProperties *have, uint32_t nh, const char **ext, uint32_t *n, uint32_t cap) {
    if (!has(have, nh, name)) return;
    for (uint32_t i = 0; i < *n; i++) if (!strcmp(ext[i], name)) return;
    if (*n < cap) ext[(*n)++] = name;  // (the library's strings: it stays loaded)
    else LOG("[xess] no room for %s\n", name);
}

void vk_xess_prepare(void) {
    if (!xess_switch() || dll_check("libxess.dll")) return;  // (no file: said when it is chosen)
    X.ready = true;
    if (vk_xess_forced() || (g_settings.taa == TAA_XESS && g_settings.upscaler != UPSCALE_DLSS)) load();
}

void vk_xess_instance_exts(const char **ext, uint32_t *n, uint32_t cap) {
    if (!X.ready || !X.lib) return;
    uint32_t want = 0, api = 0, na = 0;
    const char *const *e = NULL;
    if (X.VKGetRequiredInstanceExtensions(&want, &e, &api) < 0 || !want) return;
    vkEnumerateInstanceExtensionProperties(NULL, &na, NULL);
    VkExtensionProperties *av = calloc(na ? na : 1, sizeof *av);
    if (!av) return;
    vkEnumerateInstanceExtensionProperties(NULL, &na, av);
    for (uint32_t i = 0; i < want; i++) {
        LOG("[xess] asks for %s (instance)%s\n", e[i], has(av, na, e[i]) ? "" : ": not here");
        add_ext(e[i], av, na, ext, n, cap);
    }
    free(av);
}

void vk_xess_device_exts(VkInstance inst, VkPhysicalDevice phys, const VkExtensionProperties *have, uint32_t nh, const char **ext, uint32_t *n, uint32_t cap) {
    if (!X.ready) return;
    VkPhysicalDeviceDriverProperties d = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &d};
    vkGetPhysicalDeviceProperties2(phys, &p);
    if (d.driverID == VK_DRIVER_ID_MESA_DOZEN) {  // (DirectX 12: the device is Mesa's, not the GPU's own; g_vk.dozen comes later)
        X.ready = false;
        return;
    }
    add_ext(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME, have, nh, ext, n, cap);
    uint32_t want = 0;
    const char *const *e = NULL;
    if (!X.lib || X.VKGetRequiredDeviceExtensions(inst, phys, &want, &e) < 0) return;
    for (uint32_t i = 0; i < want; i++) add_ext(e[i], have, nh, ext, n, cap);
    X.asked = true;
}

static int known_at(VkStructureType t) {
    for (int i = 0; i < N_KNOWN; i++) if (known[i].t == t) return i;
    return -1;
}
static VkBool32 *bools(int k, void *s) { return (VkBool32 *)((char *)s + known[k].first); }
static void *in_chain(void *chain, VkStructureType t) {
    for (VkBaseOutStructure *s = chain; s; s = s->pNext) if (s->sType == t) return s;
    return NULL;
}
// What the GPU has of a structure's features
static void offered(VkPhysicalDevice phys, int k, Features *out) {
    memset(out, 0, sizeof *out);
    out->head.sType = known[k].t;
    VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = out};
    vkGetPhysicalDeviceFeatures2(phys, k == K_VkPhysicalDeviceFeatures2 ? &out->u_VkPhysicalDeviceFeatures2 : &q);
}
// The small structures whose features Vulkan 1.1 to 1.4 have among their own, in the same order from `first` on
// (a chain with one of those mustn't have the small one as well)
static const struct { int k, core; size_t first; } in_core[] = {
#define C(small, v, a) {K_VkPhysicalDevice##small##Features, K_VkPhysicalDeviceVulkan##v##Features, offsetof(VkPhysicalDeviceVulkan##v##Features, a)}
    C(16BitStorage, 11, storageBuffer16BitAccess), C(VariablePointers, 11, variablePointersStorageBuffer),
    C(ShaderDrawParameters, 11, shaderDrawParameters), C(8BitStorage, 12, storageBuffer8BitAccess),
    C(ShaderAtomicInt64, 12, shaderBufferInt64Atomics), C(ShaderFloat16Int8, 12, shaderFloat16),
    C(DescriptorIndexing, 12, shaderInputAttachmentArrayDynamicIndexing), C(ScalarBlockLayout, 12, scalarBlockLayout),
    C(UniformBufferStandardLayout, 12, uniformBufferStandardLayout),
    C(ShaderSubgroupExtendedTypes, 12, shaderSubgroupExtendedTypes), C(HostQueryReset, 12, hostQueryReset),
    C(TimelineSemaphore, 12, timelineSemaphore), C(BufferDeviceAddress, 12, bufferDeviceAddress),
    C(VulkanMemoryModel, 12, vulkanMemoryModel), C(ImageRobustness, 13, robustImageAccess),
    C(InlineUniformBlock, 13, inlineUniformBlock), C(PipelineCreationCacheControl, 13, pipelineCreationCacheControl),
    C(PrivateData, 13, privateData), C(ShaderDemoteToHelperInvocation, 13, shaderDemoteToHelperInvocation),
    C(ShaderTerminateInvocation, 13, shaderTerminateInvocation), C(SubgroupSizeControl, 13, subgroupSizeControl),
    C(Synchronization2, 13, synchronization2), C(ZeroInitializeWorkgroupMemory, 13, shaderZeroInitializeWorkgroupMemory),
    C(DynamicRendering, 13, dynamicRendering), C(ShaderIntegerDotProduct, 13, shaderIntegerDotProduct),
    C(Maintenance4, 13, maintenance4), C(GlobalPriorityQuery, 14, globalPriorityQuery),
    C(ShaderSubgroupRotate, 14, shaderSubgroupRotate), C(ShaderFloatControls2, 14, shaderFloatControls2),
    C(ShaderExpectAssume, 14, shaderExpectAssume), C(Maintenance5, 14, maintenance5), C(Maintenance6, 14, maintenance6),
    C(PipelineProtectedAccess, 14, pipelineProtectedAccess), C(PipelineRobustness, 14, pipelineRobustness),
    C(HostImageCopy, 14, hostImageCopy),
#undef C
};
enum { N_IN_CORE = sizeof in_core / sizeof *in_core };
static bool is_core(int k) { return k <= K_VkPhysicalDeviceVulkan14Features; }
// Feature i of a core structure as the small one has it; false: none has
static bool as_small(int *k, int *i) {
    const size_t at = known[*k].first + (size_t)*i * sizeof(VkBool32);
    for (int c = 0; c < N_IN_CORE; c++) {
        const int n = known[in_core[c].k].n;
        if (in_core[c].core != *k || at < in_core[c].first || at >= in_core[c].first + (size_t)n * sizeof(VkBool32)) continue;
        *i = (int)((at - in_core[c].first) / sizeof(VkBool32)), *k = in_core[c].k;
        return true;
    }
    return false;
}
// Where feature i of structure k is in a chain
static VkBool32 *place(void *chain, int k, int i) {
    for (int c = 0; c < N_IN_CORE; c++) {
        void *s = in_core[c].k == k ? in_chain(chain, known[in_core[c].core].t) : NULL;
        if (s) return (VkBool32 *)((char *)s + in_core[c].first) + i;
    }
    void *s = in_chain(chain, known[k].t);
    if (!s && is_core(k) && as_small(&k, &i)) s = in_chain(chain, known[k].t);  // (a device made the way of an older Vulkan)
    return s ? bools(k, s) + i : NULL;
}
// Turns feature i of structure k on in f's chain, where the GPU has it
static void turn_on(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *f, int k, int i) {
    static Features own[N_KNOWN];
    Features can;
    offered(phys, k, &can);
    if (!bools(k, &can)[i]) return;
    VkBool32 *b = place(f, k, i);
    if (!b) {
        if (is_core(k) && !as_small(&k, &i)) return;  // (only in a Vulkan version the device isn't made for)
        own[k].head.sType = known[k].t, own[k].head.pNext = f->pNext, f->pNext = &own[k];
        b = bools(k, &own[k]) + i;
    }
    *b = VK_TRUE;
}

void vk_xess_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan13Features *f13) {
    if (!X.ready) return;
    turn_on(phys, f, K_VkPhysicalDeviceFeatures2, (int)((offsetof(VkPhysicalDeviceFeatures, shaderStorageImageWriteWithoutFormat)) / sizeof(VkBool32)));
    if (f13) turn_on(phys, f, K_VkPhysicalDeviceShaderIntegerDotProductFeatures, 0);
    turn_on(phys, f, K_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT, 0);
    void *want = NULL;
    if (!X.asked || X.VKGetRequiredDeviceFeatures(g_vk.inst, phys, &want) < 0) { X.asked = false; return; }
    // (one of a kind not known here isn't handed to the driver: where the GPU lacks its feature the device would be refused,
    // and an overlay's Vulkan layer (RivaTuner's) crashes on that. device_fits tells the player)
    for (VkBaseOutStructure *s = want; s; s = s->pNext) {
        const int k = known_at(s->sType);
        for (int i = 0; k >= 0 && i < known[k].n; i++) if (bools(k, s)[i]) turn_on(phys, f, k, i);
    }
}

void vk_xess_device(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, const VkDeviceCreateInfo *ci) {
    X.inst = inst, X.phys = phys, X.dev = dev;
    for (uint32_t i = 0; i < ci->enabledExtensionCount && X.n_ext < 64; i++)
        snprintf(X.ext[X.n_ext++], sizeof X.ext[0], "%s", ci->ppEnabledExtensionNames[i]);
    // (a copy of the chain, so that a library loaded later can be compared with it)
    void *chain = NULL;
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
        const int k = known_at(s->sType);
        if (k < 0) continue;
        X.on[k].head.sType = s->sType, X.on[k].head.pNext = chain, chain = &X.on[k];
        memcpy(bools(k, &X.on[k]), bools(k, (void *)s), (size_t)known[k].n * sizeof(VkBool32));
    }
    X.chain = chain;
    if (X.ready) LOG("[xess] libxess.dll is there: the device is made ready for it%s\n", X.asked ? ", with what it asks for" : "");
}

// What the library asks for against what is on. Something the GPU lacks: it can't run here. Something this program doesn't
// know, a newer library's: nor does a restart help. Something only not turned on: a restart does it, if the library wasn't
// asked before the device was made (the file or the choice came later)
static bool device_fits(void) {
    int off = 0, lacks = 0, odd = 0, asks = 0;
    uint32_t n = 0, api = 0, nh = 0;
    const char *const *e = NULL;
    XResult r = X.VKGetRequiredInstanceExtensions(&n, &e, &api);
    LOG("[xess] instance: result %d, Vulkan %u.%u, %u extensions\n", r, VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), n);
    if (r < 0) return fail(XESS_WHY_START, r);
    n = 0, e = NULL;
    r = X.VKGetRequiredDeviceExtensions(X.inst, X.phys, &n, &e);
    if (r < 0) return LOG("[xess] this GPU or driver is refused (%d)\n", r), fail(XESS_WHY_CARD, r);
    vkEnumerateDeviceExtensionProperties(X.phys, NULL, &nh, NULL);
    VkExtensionProperties *have = calloc(nh ? nh : 1, sizeof *have);
    if (!have) return fail(XESS_WHY_START, 0);
    vkEnumerateDeviceExtensionProperties(X.phys, NULL, &nh, have);
    for (uint32_t i = 0; i < n; i++, asks++) {
        bool on = false;
        for (uint32_t k = 0; k < X.n_ext && !on; k++) on = !strcmp(X.ext[k], e[i]);
        if (on) continue;
        const bool can = has(have, nh, e[i]);
        LOG("[xess] asks for %s: %s\n", e[i], can ? "not on" : "this GPU's driver doesn't have it");
        if (can) off++; else lacks++;
    }
    free(have);
    void *want = NULL;
    r = X.VKGetRequiredDeviceFeatures(X.inst, X.phys, &want);
    if (r < 0) return LOG("[xess] this GPU or driver is refused (%d)\n", r), fail(XESS_WHY_CARD, r);
    for (VkBaseOutStructure *s = want; s; s = s->pNext) {
        const int k = known_at(s->sType);
        if (k < 0) {
            LOG("[xess] asks for features of a kind not known here (structure %d)\n", (int)s->sType);
            asks++, odd++;
            continue;
        }
        Features can;
        offered(X.phys, k, &can);
        for (int i = 0; i < known[k].n; i++) {
            if (!bools(k, s)[i]) continue;
            asks++;
            const VkBool32 *on = place(X.chain, k, i);
            if (on && *on) continue;
            LOG("[xess] asks for feature %d of %s: %s\n", i, known[k].name, bools(k, &can)[i] ? "not on" : "this GPU's driver doesn't have it");
            if (bools(k, &can)[i]) off++; else lacks++;
        }
    }
    LOG("[xess] asks for %d extensions and features: %d not on, %d not there, %d not known here\n", asks, off, lacks, odd);
    if (lacks) return fail(XESS_WHY_CARD, 0);
    if (odd || (off && X.asked)) return fail(XESS_WHY_UNKNOWN, 0);
    return off ? fail(XESS_WHY_RESTART, 0) : true;
}

// The library reads its shaders' layouts with Direct3D 12's own code, also on Vulkan. This program names a D3D12Core.dll of
// its own for that (platform/windows.c D3D12SDKPath, the DirectX 12 option's); while it is missing or damaged nothing of the
// kind works - and the library doesn't only fail then: it crashes (2.0.2: in xessVKInit after a build that failed unsaid, and
// in xessDestroyContext after an xessVKInit that failed). So the same is tried here first. 0: works, else its error
static HRESULT d3d12_error(void) {
    static const GUID iid = {0x34AB647B, 0x3CC8, 0x46AC, {0x84, 0x1B, 0xC0, 0x96, 0x56, 0x45, 0xC0, 0x46}};  // (ID3D12RootSignatureDeserializer)
    HMODULE m = LoadLibraryExW(L"d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return HRESULT_FROM_WIN32(GetLastError());
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE put = (void *)GetProcAddress(m, "D3D12SerializeRootSignature");
    PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER get = (void *)GetProcAddress(m, "D3D12CreateRootSignatureDeserializer");
    if (!put || !get) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    const D3D12_ROOT_SIGNATURE_DESC none = {0};
    ID3DBlob *b = NULL;
    ID3D12RootSignatureDeserializer *d = NULL;
    HRESULT r = put(&none, D3D_ROOT_SIGNATURE_VERSION_1, &b, NULL);
    if (SUCCEEDED(r)) r = get(ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), &iid, (void **)&d);
    if (d) ID3D12RootSignatureDeserializer_Release(d);
    if (b) ID3D10Blob_Release(b);
    return FAILED(r) ? r : 0;
}

// ================================================================== the context, on the thread that records
int vk_xess_state(void) { return X.state; }
double vk_xess_least_share(void) { return X.ow && X.least.x && X.least.y ? fmax((double)X.least.x / X.ow, (double)X.least.y / X.oh) : 0; }
int vk_xess_why(int *code) { return *code = X.code, X.why; }
void vk_xess_look_again(void) { InterlockedExchange(&X.look, 1); }

static void message(const char *msg, int level) {  // (from any thread)
    static const char *const kind[] = {"debug", "info", "warning", "error"};
    size_t l = msg ? strlen(msg) : 0;
    while (l && (msg[l - 1] == '\n' || msg[l - 1] == '\r')) l--;
    static LONG n;
    if (l && InterlockedIncrement(&n) <= 200) LOG("[xess] library, %s: %.*s\n", kind[level & 3], (int)l, msg);
}

// The context can't be set up: left alone from here on, not let go - after an error in there that can crash (d3d12_error)
static bool abandon(const char *what, XResult r) {
    LOG("[xess] %s failed (%d): off\n", what, r);
    X.ctx = NULL, X.left++, X.left_code = r;
    return fail(r == XE_UNSUPPORTED_DEVICE || r == XE_UNSUPPORTED_DRIVER ? XESS_WHY_CARD : XESS_WHY_START, r);
}
static bool frame_failed(const char *what, XResult r) {
    const bool stop = ++X.bad >= 3;
    X.restart = true;
    LOG("[xess] %s (%d)%s\n", what, r, stop ? ": off until its settings change" : "");
    if (stop) fail(XESS_WHY_STOPPED, r);
    return false;
}

static void start(void) {
    if (!xess_switch()) { fail(XESS_WHY_NEVER, 0); return; }
    if (g_vk.dozen) { fail(XESS_WHY_DX12, 0); return; }
    if (X.left >= 3) { fail(XESS_WHY_START, X.left_code); return; }  // (each one left holds memory)
    if (!load()) return;
    if (!device_fits()) return;
    const HRESULT d = d3d12_error();
    if (d) {
        LOG("[xess] Direct3D 12's part in it doesn't work here (%08lx): D3D12\\D3D12Core.dll in %s missing or damaged?\n", (unsigned long)d, dll_folder());
        fail(XESS_WHY_D3D12, (int)d);
        return;
    }
    XResult r = X.VKCreateContext(X.inst, X.phys, X.dev, &X.ctx);
    if (r < 0 || !X.ctx) {
        LOG("[xess] this GPU or driver is refused (%d)\n", r);
        X.ctx = NULL;
        fail(XESS_WHY_CARD, r);
        return;
    }
    X.thread = GetCurrentThreadId();
    X.ow = X.oh = 0, X.bad = 0;
    const char *e = getenv("LARECOMP_XESS_LOG");  // (=1: all of the library's messages, not only errors)
    X.SetLoggingCallback(X.ctx, e && atoi(e) ? 0 : 3, message);
    if (X.IsOptimalDriver(X.ctx)) LOG("[xess] the library calls this GPU driver old\n");
    X.t0 = plat_now_ns();
    r = X.VKBuildPipelines(X.ctx, g_vk.pcache, false, XESS_FLAGS);  // (returns at once; the same cache and flags go to VKInit)
    if (r < 0) { abandon("building its shaders", r); return; }
    X.state = XESS_BUILDING, X.why = XESS_WHY_NONE, X.code = 0;
}

void vk_xess_frame(bool chosen) {
    if (X.state == XESS_BUILDING) {  // (also when something else is chosen by now)
        XResult r = X.GetPipelineBuildStatus(X.ctx);
        if (r == XE_IN_PROGRESS) return;
        if (r < 0) { abandon("building its shaders", r); return; }
        LOG("[xess] shaders ready after %.0f ms\n", (plat_now_ns() - X.t0) / 1e6);
        X.state = XESS_READY;
    }
    if (!chosen) return;
    const bool look = InterlockedExchange(&X.look, 0), files = (X.why >= XESS_WHY_FILE && X.why <= XESS_WHY_D3D12) || X.why == XESS_WHY_UNSIGNED;  // (a file put there since)
    if (X.key != vk_taa_settings_key() || (look && files)) {  // (another choice: another chance)
        X.key = vk_taa_settings_key(), X.bad = 0;
        if (X.state == XESS_FAILED) X.state = X.ctx ? XESS_READY : XESS_OFF, X.why = XESS_WHY_NONE, X.code = 0;
    }
    if (X.state == XESS_OFF) start();
    if (X.state == XESS_OFF) X.state = XESS_FAILED;
}

static void still(void) {  // nothing of ours runs on the GPU
    rec_idle();
    vkDeviceWaitIdle(g_vk.dev);
}

void vk_xess_destroy(VkDevice dev) {
    (void)dev;
    if (!X.ctx || X.state == XESS_BUILDING) return;
    still();
    XResult r = X.DestroyContext(X.ctx);
    LOG("[xess] context let go (%d)\n", r);
    X.ctx = NULL;
    if (X.state == XESS_READY) X.state = XESS_OFF;
}

// Sets the context up for an output size and a mode: the first time uploads the network and makes the images, later ones
// are quick (0.2 to 1.4 ms on an RTX 4070, after the wait for the GPU)
static bool set_up(uint32_t ow, uint32_t oh, int mode) {
    const X2 out = {ow, oh};
    XProps p = {0};
    still();
    XInit in = {.out = out, .quality = xess_modes[mode].q, .flags = XESS_FLAGS, .cache = g_vk.pcache};
    uint64_t t0 = plat_now_ns();
    vk_fg_queue_lock();  // (it uploads by itself: no other thread may use the queues meanwhile)
    XResult r = X.VKInit(X.ctx, &in);
    vk_fg_queue_unlock();
    double ms = (plat_now_ns() - t0) / 1e6;
    if (r < 0) return abandon("setting it up", r);
    X.GetProperties(X.ctx, &out, &p);
    // (the sizes this mode takes, asked of the library: they were others before its version 1.3)
    X2 best = {0}, least = {0}, most = {0};
    const XResult q = X.GetOptimalInputResolution(X.ctx, &out, xess_modes[mode].q, &best, &least, &most);
    LOG("[xess] sizes for %ux%u, mode %d: best %ux%u, from %ux%u to %ux%u (%d)\n", ow, oh, xess_modes[mode].q, best.x, best.y, least.x, least.y, most.x, most.y, q);
    X.least = q >= 0 ? least : (X2){0};
    LOG("[xess] set up for %ux%u, mode %d (%d.%d times) in %.1f ms (%d): takes %ux%u and more, %.0f + %.0f MB of buffers and images\n", ow, oh,
        xess_modes[mode].q, xess_modes[mode].tenths / 10, xess_modes[mode].tenths % 10, ms, r, xess_least(mode, ow), xess_least(mode, oh), p.buf / 1e6, p.tex / 1e6);
    X.ow = ow, X.oh = oh, X.mode = mode, X.restart = true;
    return true;
}

// The inputs between the layout they stay in and the one XeSS reads them in
static void to_layout(VkCommandBuffer cmd, const VkFsr2Frame *f, bool back) {
    const bool stencil = f->depth_format == VK_FORMAT_D24_UNORM_S8_UINT || f->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT || f->depth_format == VK_FORMAT_D16_UNORM_S8_UINT;
    const VkImage im[3] = {f->color, f->mv, f->depth};
    VkImageMemoryBarrier b[3];
    for (int i = 0; i < 3; i++)
        b[i] = (VkImageMemoryBarrier){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = back ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = back ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = back ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = back ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
            .subresourceRange = {i < 2 ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0),
                                 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(cmd, back ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         back ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 3, b);
}

static XView view(VkImageView v, VkImage im, VkImageAspectFlags aspect, VkFormat fmt, uint32_t w, uint32_t h) {
    return (XView){v, im, {aspect, 0, 1, 0, 1}, fmt, w, h};
}

bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f, int pct) {
    if (X.state != XESS_READY) return false;
    static bool said;
    if (GetCurrentThreadId() != X.thread && !said) said = true, LOG("[xess] called from thread %lu, not the one that made it\n", GetCurrentThreadId());
    // (Dynamic: one mode for all the sizes, the one that goes down to the lowest. Another would stop the GPU and start again)
    const int mode = f->dynamic && xess_takes(xess_mode_of(pct), f->w, f->h, f->ow, f->oh) ? xess_mode_of(pct) : xess_mode(pct, f->w, f->h, f->ow, f->oh);
    if (mode < 0) {
        LOG("[xess] no mode takes %ux%u for %ux%u\n", f->w, f->h, f->ow, f->oh);
        return frame_failed("a frame of a size it doesn't take", 0);
    }
    if ((f->ow != X.ow || f->oh != X.oh || mode != X.mode) && !set_up(f->ow, f->oh, mode)) return false;
    // (a jitter past half a pixel: exec.c has filled the column and row this reads past the picture)
    X2 from;
    const float jx = xess_jitter(f->jx, &from.x), jy = xess_jitter(f->jy, &from.y);
    if (f->w + from.x > f->mw || f->h + from.y > f->mh || f->w + from.x > f->cw || f->h + from.y > f->ch) {
        static int n;  // (one frame at a change of the size)
        if (n++ < 10) LOG("[xess] %ux%u leaves no room for a jitter of %.3f %.3f\n", f->w, f->h, f->jx, f->jy);
        X.restart = true;
        return false;
    }
    to_layout(cmd, f, false);
    // (the picture and its depth: images of the shown size, drawn in their top-left w x h. The motion's holds mw x mh, and is
    // larger than that with Dynamic)
    const XExec e = {.color = view(f->color_view, f->color, VK_IMAGE_ASPECT_COLOR_BIT, f->color_format, f->cw, f->ch),
                     .velocity = view(f->mv_view, f->mv, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R16G16_SFLOAT, f->iw, f->ih),
                     .depth = view(f->depth_view, f->depth, VK_IMAGE_ASPECT_DEPTH_BIT, f->depth_format, f->cw, f->ch),
                     .out = view(f->out_view, f->out, VK_IMAGE_ASPECT_COLOR_BIT, f->out_format, f->ow, f->oh),
                     .jx = jx, .jy = jy, .exposure = 1, .reset = f->reset || X.restart, .w = f->w, .h = f->h,
                     .color_base = from, .mv_base = from, .depth_base = from};
    XResult r = vk_upscale_fail_test() ? -1000 : X.VKExecute(X.ctx, cmd, &e);
    to_layout(cmd, f, true);
    if (r < 0) return frame_failed("a frame failed", r);
    X.bad = 0, X.restart = false;
    return true;
}

#else  // (no XeSS library for other systems)
bool vk_xess_forced(void) { return false; }
void vk_xess_prepare(void) {}
void vk_xess_instance_exts(const char **ext, uint32_t *n, uint32_t cap) { (void)ext, (void)n, (void)cap; }
void vk_xess_device_exts(VkInstance inst, VkPhysicalDevice phys, const VkExtensionProperties *have, uint32_t nh, const char **ext, uint32_t *n, uint32_t cap) {
    (void)inst, (void)phys, (void)have, (void)nh, (void)ext, (void)n, (void)cap;
}
void vk_xess_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan13Features *f13) { (void)phys, (void)f, (void)f13; }
void vk_xess_device(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, const VkDeviceCreateInfo *ci) { (void)inst, (void)phys, (void)dev, (void)ci; }
int vk_xess_state(void) { return XESS_FAILED; }
double vk_xess_least_share(void) { return 0; }
void vk_xess_frame(bool chosen) { (void)chosen; }
void vk_xess_destroy(VkDevice dev) { (void)dev; }
bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f, int pct) { (void)cmd, (void)f, (void)pct; return false; }
int vk_xess_why(int *code) { return *code = 0, XESS_WHY_SYSTEM; }
void vk_xess_look_again(void) {}
#endif
