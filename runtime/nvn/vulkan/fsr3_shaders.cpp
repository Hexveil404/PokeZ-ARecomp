// AMD FSR 3.1's upscaler built in (third_party/fsr3, FidelityFX SDK v1.1.4): the replacement for the SDK's
// ffx_fsr3upscaler_shaderblobs.cpp, as fsr2_shaders.cpp is for FSR 2. AMD's build precompiles every permutation with its
// own (Windows) shader compiler; here the GLSL sources are built in (fsr3_shaders.inc) and each permutation a pass asks
// for is compiled once with shaderc. The names and bindings the backend needs are read from the SPIR-V (spv_reflect).
#ifdef __linux__  // (Windows: AMD's signed DLL, fsr3.cpp)
#include <shaderc/shaderc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include "../../../third_party/fsr3/src/ffx_shader_blobs.h"
#include "../../../third_party/fsr3/FidelityFX/host/ffx_fsr3upscaler.h"
#include "../../../third_party/fsr3/src/ffx_fsr3upscaler_private.h"

#include "vk_fsr2.h"
#include <stdarg.h>
static void LOG(const char *fmt, ...) {  // (as runtime/rt.h rt_log: one write per line)
    char b[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) fwrite(b, 1, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1, stderr);
}

static const struct { const char *name, *text; } k_sources[] = {
#include "fsr3_shaders.inc"
};

static shaderc_include_result *include_resolve(void *, const char *requested, int, const char *, size_t) {
    shaderc_include_result *r = (shaderc_include_result *)calloc(1, sizeof *r);
    const char *base = strrchr(requested, '/');  // ("fsr3upscaler/ffx_...h": the names are the files' own)
    base = base ? base + 1 : requested;
    for (const auto &s : k_sources)
        if (!strcmp(s.name, base)) {
            r->source_name = s.name, r->source_name_length = strlen(s.name);
            r->content = s.text, r->content_length = strlen(s.text);
            return r;
        }
    static const char missing[] = "fsr3_shaders: no such include";
    r->content = missing, r->content_length = sizeof missing - 1;  // (an empty name: shaderc reports the error)
    return r;
}
static void include_release(void *, shaderc_include_result *r) { free(r); }

struct Blob {
    uint32_t pass, options;
    std::vector<uint32_t> spv;
    std::vector<std::string> names[3];  // storage images, sampled images, uniform buffers
    std::vector<const char *> cnames[3];
    std::vector<uint32_t> bindings[3], ones[3], zeros[3];  // (counts and sets: one each, set 0)
};

// The descriptor set 0 variables of a SPIR-V module: [0] storage images, [1] sampled images, [2] uniform buffers.
// (Its samplers, bindings from 1000 up, are the backend's own and are none of these.)
static void spv_reflect(Blob &b) {
    const std::vector<uint32_t> &w = b.spv;
    size_t n = w.size();
    if (n < 5) return;
    uint32_t bound = w[3];
    std::vector<std::string> name(bound);
    std::vector<int32_t> binding(bound, -1), set(bound, -1);
    std::vector<uint32_t> op(bound), a1(bound), a2(bound), a3(bound);  // (type definitions: opcode and operands)
    struct Var { uint32_t id, type, sc; };
    std::vector<Var> vars;
    // What main reaches: a pass declares images it never touches (AMD's own compiler strips them, and the library has no
    // identifier for some, as rw_output_autocomposition: "invalid argument"). refs: per function, the pointers it reads
    // or passes on and the functions it calls.
    uint32_t fn = 0, entry = 0;
    std::vector<std::vector<uint32_t>> refs(bound);
    auto ref = [&](uint32_t id) { if (fn && id < bound) refs[fn].push_back(id); };
    for (size_t i = 5; i < n;) {
        uint32_t len = w[i] >> 16, code = w[i] & 0xFFFF;
        if (!len || i + len > n) break;
        const uint32_t *o = &w[i + 1];
        switch (code) {
        case 5:  // OpName
            if (o[0] < bound) name[o[0]] = (const char *)&o[1];
            break;
        case 71:  // OpDecorate
            if (o[0] < bound && o[1] == 33) binding[o[0]] = (int32_t)o[2];
            if (o[0] < bound && o[1] == 34) set[o[0]] = (int32_t)o[2];
            break;
        case 25:  // OpTypeImage: result, sampled type, dim, depth, arrayed, ms, sampled (1 sampled, 2 storage), format
            if (o[0] < bound) op[o[0]] = 25, a1[o[0]] = o[6];
            break;
        case 28:  // OpTypeArray: result, element type
        case 29:  // OpTypeRuntimeArray
            if (o[0] < bound) op[o[0]] = 28, a1[o[0]] = o[1];
            break;
        case 30:  // OpTypeStruct
            if (o[0] < bound) op[o[0]] = 30;
            break;
        case 32:  // OpTypePointer: result, storage class, type
            if (o[0] < bound) op[o[0]] = 32, a2[o[0]] = o[1], a3[o[0]] = o[2];
            break;
        case 15:  // OpEntryPoint: model, function
            if (o[1] < bound) entry = o[1];
            break;
        case 54:  // OpFunction: result type, result
            fn = o[1] < bound ? o[1] : 0;
            break;
        case 57:  // OpFunctionCall: result type, result, function, arguments
            for (uint32_t k = 2; k + 1 < len; k++) ref(o[k]);
            break;
        case 60:  // OpImageTexelPointer, OpLoad, OpAccessChain, OpInBoundsAccessChain, OpCopyObject: result type, result, pointer
        case 61:
        case 65:
        case 66:
        case 83:
            ref(o[2]);
            break;
        case 59:  // OpVariable: result type, result, storage class
            vars.push_back({o[1], o[0], o[2]});
            break;
        }
        i += len;
    }
    std::vector<bool> used(bound);
    std::vector<uint32_t> todo(1, entry);
    while (!todo.empty()) {
        uint32_t id = todo.back();
        todo.pop_back();
        if (used[id]) continue;
        used[id] = true;
        todo.insert(todo.end(), refs[id].begin(), refs[id].end());
    }
    for (const Var &v : vars) {
        if (v.id >= bound || !used[v.id] || set[v.id] != 0 || binding[v.id] < 0 || v.type >= bound || op[v.type] != 32) continue;
        uint32_t t = a3[v.type];
        while (t < bound && op[t] == 28) t = a1[t];
        int kind = t >= bound ? -1 : op[t] == 25 ? (a1[t] == 2 ? 0 : 1) : op[t] == 30 ? 2 : -1;
        if (kind < 0) continue;
        b.names[kind].push_back(name[v.id]);
        b.bindings[kind].push_back((uint32_t)binding[v.id]);
    }
    for (int k = 0; k < 3; k++)
        for (const std::string &s : b.names[k]) b.cnames[k].push_back(s.c_str()), b.ones[k].push_back(1), b.zeros[k].push_back(0);
}

static const char *pass_source(FfxPass pass) {
    switch (pass) {
    case FFX_FSR3UPSCALER_PASS_PREPARE_INPUTS: return "ffx_fsr3upscaler_prepare_inputs_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID: return "ffx_fsr3upscaler_luma_pyramid_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID: return "ffx_fsr3upscaler_shading_change_pyramid_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_SHADING_CHANGE: return "ffx_fsr3upscaler_shading_change_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_PREPARE_REACTIVITY: return "ffx_fsr3upscaler_prepare_reactivity_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_LUMA_INSTABILITY: return "ffx_fsr3upscaler_luma_instability_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_ACCUMULATE:
    case FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN: return "ffx_fsr3upscaler_accumulate_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_RCAS: return "ffx_fsr3upscaler_rcas_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_DEBUG_VIEW: return "ffx_fsr3upscaler_debug_view_pass.glsl";
    case FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE: return "ffx_fsr3upscaler_autogen_reactive_pass.glsl";
    default: return NULL;
    }
}

static Blob *blob_get(FfxPass pass, uint32_t options) {
    static std::vector<Blob *> cache;
    for (Blob *c : cache)
        if (c->pass == (uint32_t)pass && c->options == options) return c;
    const char *file = pass_source(pass), *text = NULL;
    for (const auto &s : k_sources)
        if (file && !strcmp(s.name, file)) text = s.text;
    if (!text) { LOG("[fsr3] no shader for pass %u\n", (unsigned)pass); return NULL; }
    shaderc_compiler_t comp = shaderc_compiler_initialize();
    shaderc_compile_options_t o = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_2);
    // (unoptimized: shaderc's optimizer strips the names the backend binds by; the driver optimizes anyway)
    shaderc_compile_options_set_optimization_level(o, shaderc_optimization_level_zero);
    shaderc_compile_options_set_include_callbacks(o, include_resolve, include_release, NULL);
    // (the values AMD's CMakeCompileFSR3UpscalerShaders.txt builds with)
    const struct { const char *d, *v; } fixed[] = {{"FFX_GLSL", "1"}, {"FFX_GPU", "1"}, 
        {"FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF", "0"},
        {"FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF", "0"},
        {"FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF", "1"},
        {"FFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF", "0"},
        {"FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE", "2"}};
    const struct { const char *d; uint32_t flag; } defs[] = {
        {"FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE", FSR3UPSCALER_SHADER_PERMUTATION_USE_LANCZOS_TYPE},
        {"FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT", FSR3UPSCALER_SHADER_PERMUTATION_HDR_COLOR_INPUT},
        {"FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS", FSR3UPSCALER_SHADER_PERMUTATION_LOW_RES_MOTION_VECTORS},
        {"FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS", FSR3UPSCALER_SHADER_PERMUTATION_JITTER_MOTION_VECTORS},
        {"FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH", FSR3UPSCALER_SHADER_PERMUTATION_DEPTH_INVERTED},
        {"FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING", FSR3UPSCALER_SHADER_PERMUTATION_ENABLE_SHARPENING},
        {"FFX_HALF", FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16}};
    for (const auto &d : fixed) shaderc_compile_options_add_macro_definition(o, d.d, strlen(d.d), d.v, 1);
    for (const auto &d : defs) shaderc_compile_options_add_macro_definition(o, d.d, strlen(d.d), options & d.flag ? "1" : "0", 1);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, text, strlen(text), shaderc_compute_shader, file, "main", o);
    Blob *b = NULL;
    if (shaderc_result_get_compilation_status(r) == shaderc_compilation_status_success) {
        b = new Blob;
        b->pass = (uint32_t)pass, b->options = options;
        size_t bytes = shaderc_result_get_length(r);
        b->spv.assign((const uint32_t *)shaderc_result_get_bytes(r), (const uint32_t *)shaderc_result_get_bytes(r) + bytes / 4);
        spv_reflect(*b);
        cache.push_back(b);
        LOG("[fsr3] %s (options %#x): %zu bytes, %zu storage / %zu sampled images, %zu buffers\n", file, options, bytes,
            b->names[0].size(), b->names[1].size(), b->names[2].size());
    } else LOG("[fsr3] %s (options %#x) failed to compile:\n%s\n", file, options, shaderc_result_get_error_message(r));
    shaderc_result_release(r);
    shaderc_compile_options_release(o);
    shaderc_compiler_release(comp);
    return b;
}

extern "C" FfxErrorCode ffxGetPermutationBlobByIndex(FfxEffect effect, FfxPass pass, FfxBindStage, uint32_t options, FfxShaderBlob *out) {
    if (effect != FFX_EFFECT_FSR3UPSCALER) return FFX_ERROR_INVALID_ENUM;
    // (16-bit types: only where the device was made with them - vulkan/device.c, vk_fsr_fp16)
    options &= ~(uint32_t)(FSR3UPSCALER_SHADER_PERMUTATION_FORCE_WAVE64 | (vk_fsr_fp16() ? 0 : FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16));
    // (nor for the two pyramids: their 16-bit functions are placeholders in AMD's source that read and write nothing)
    if (pass == FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID || pass == FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID)
        options &= ~(uint32_t)FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16;
    Blob *b = blob_get(pass, options);
    if (!b) return FFX_ERROR_BACKEND_API_ERROR;
    // (its members are const: built whole, then copied over)
    const FfxShaderBlob f = {
        .data = (const uint8_t *)b->spv.data(), .size = (uint32_t)(b->spv.size() * 4),
        .cbvCount = (uint32_t)b->names[2].size(), .srvTextureCount = (uint32_t)b->names[1].size(), .uavTextureCount = (uint32_t)b->names[0].size(),
        .boundConstantBufferNames = b->cnames[2].data(), .boundConstantBuffers = b->bindings[2].data(),
        .boundConstantBufferCounts = b->ones[2].data(), .boundConstantBufferSpaces = b->zeros[2].data(),
        .boundSRVTextureNames = b->cnames[1].data(), .boundSRVTextures = b->bindings[1].data(),
        .boundSRVTextureCounts = b->ones[1].data(), .boundSRVTextureSpaces = b->zeros[1].data(),
        .boundUAVTextureNames = b->cnames[0].data(), .boundUAVTextures = b->bindings[0].data(),
        .boundUAVTextureCounts = b->ones[0].data(), .boundUAVTextureSpaces = b->zeros[0].data()};
    memcpy((void *)out, &f, sizeof f);
    return FFX_OK;
}

// (the subgroup size is the driver's choice. LARECOMP_FSR_WAVE64=1: 64 lanes asked for)
extern "C" FfxErrorCode ffxIsWave64(FfxEffect, uint32_t, bool &wave64) {
    const char *e = getenv("LARECOMP_FSR_WAVE64");
    wave64 = e && atoi(e) != 0;
    return FFX_OK;
}

// (AMD's own frame generation, whose swapchain isn't built in: the backend's table only names it)
#include "../../../third_party/fsr3/FidelityFX/host/backends/vk/ffx_vk.h"
FFX_API FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const *) { return FFX_ERROR_INVALID_ARGUMENT; }
#endif
