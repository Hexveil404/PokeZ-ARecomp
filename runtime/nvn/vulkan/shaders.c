// GLSL -> SPIR-V (shaderc), descriptor layouts from the SPIR-V itself, translated NVN programs, built-in shaders.
#include <dirent.h>
#include <pthread.h>
#include <shaderc/shaderc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <sys/utime.h>
#else
#include <utime.h>
#endif

#include "shaders.h"
#include "../screen_filter.h"

void vk_shaders_init(void) {  // (compilers are per thread: check shaderc works at all)
    shaderc_compiler_t c = shaderc_compiler_initialize();
    if (!c) FATAL("shaderc_compiler_initialize failed\n");
    shaderc_compiler_release(c);
}

static shaderc_shader_kind kind_of(int stage) {
    return stage == STAGE_VERTEX ? shaderc_vertex_shader : stage == STAGE_FRAGMENT ? shaderc_fragment_shader
         : stage == STAGE_GEOMETRY ? shaderc_geometry_shader : shaderc_compute_shader;
}

// SPIR-V disk cache: cache/spirv/<hash of stage + source>.spv, so a known shader costs a file read instead of a
// GLSL compile (the driver's pipeline cache only covers the step after this one).
static uint64_t src_hash(const char *src, int stage) {
    uint64_t h = (0xcbf29ce484222325ull ^ (uint64_t)stage) + 3;  // + version of the post-processing (no_contraction)
    if (g_vkc.api < VK_API_VERSION_1_3) h ^= (uint64_t)g_vkc.api << 32;  // (SPIR-V 1.5 for Vulkan 1.2: other files)
    for (const char *p = src; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    return h;
}

// Another translator writes other sources, and nothing asks for most of the files of the one before again (they stayed for
// good, up to 1 GB after a few updates). So the first start with another translator removes the files that were last read a
// month before the newest one; cache/spirv/build says who was last. By age, because two builds may take turns in one data
// folder: a file's time is when it was written or last read (cache_load, to a week). Not by the clock alone: it may be wrong.
#ifndef SHADER_TRANSLATOR_ID
#define SHADER_TRANSLATOR_ID "dev"
#endif
enum { CACHE_DAY = 24 * 60 * 60, CACHE_SEEN = 7 * CACHE_DAY, CACHE_KEEP = 30 * CACHE_DAY };
static void cache_open(void) {
    static const char build[] = SHADER_TRANSLATOR_ID;
    char had[sizeof build] = {0};
    mkdir("cache", 0755), mkdir("cache/spirv", 0755);
    FILE *f = fopen("cache/spirv/build", "rb");
    if (f) { if (fread(had, 1, sizeof had, f) != sizeof had) had[0] = 0; fclose(f); }
    if (!memcmp(had, build, sizeof had)) return;
    f = fopen("cache/spirv/build", "wb");
    bool marked = f && fwrite(build, 1, sizeof build, f) == sizeof build;
    if (f && fclose(f) != 0) marked = false;
    if (!marked) return;  // (or every start would look through the folder)
    int n = 0;
    time_t newest = 0, now = time(NULL);
    for (int pass = 0; pass < 2; pass++) {  // (the newest file's time, then the old ones)
        DIR *d = opendir("cache/spirv");
        for (struct dirent *e; d && (e = readdir(d));) {
            char path[300];
            struct stat st;
            snprintf(path, sizeof path, "cache/spirv/%s", e->d_name);
            if (!strstr(e->d_name, ".spv") || stat(path, &st) != 0) continue;
            if (pass == 0 && st.st_mtime > newest && st.st_mtime <= now) newest = st.st_mtime;
            if (pass == 1 && newest - st.st_mtime > CACHE_KEEP && remove(path) == 0) n++;
        }
        if (d) closedir(d);
    }
    if (n) LOG("[shader] %d compiled shaders removed that weren't used for a month\n", n);
}
static pthread_once_t cache_once = PTHREAD_ONCE_INIT;

static uint32_t *cache_load(uint64_t h, size_t *nwords) {
    pthread_once(&cache_once, cache_open);
    char path[64];
    snprintf(path, sizeof path, "cache/spirv/%016llx.spv", (unsigned long long)h);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *d = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    struct stat st;
    const bool old = fstat(fileno(f), &st) == 0 && time(NULL) - st.st_mtime > CACHE_SEEN;
    fclose(f);
    if (old) utime(path, NULL);  // (still in use: cache_open)
    // (cut short by a full disk: a module ends with its last function's end, one word. Compiled again, then)
    if (d && (d[0] != 0x07230203 || d[n / 4 - 1] != 0x00010038)) { free(d); d = NULL; }
    if (d) *nwords = (size_t)n / 4;
    else remove(path);  // (Windows' rename puts no file in the place of another: cache_store)
    return d;
}

static void cache_store(uint64_t h, const uint32_t *spv, size_t nwords) {
    static int made;  // (its address: this process's temporary names)
    pthread_once(&cache_once, cache_open);
    char path[64], tmp[80];
    snprintf(path, sizeof path, "cache/spirv/%016llx.spv", (unsigned long long)h);
    snprintf(tmp, sizeof tmp, "%s.%llx", path, (unsigned long long)(uintptr_t)&made ^ (unsigned long long)(uintptr_t)spv);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    bool ok = fwrite(spv, 4, nwords, f) == nwords;
    ok = fclose(f) == 0 && ok;  // (a full disk can fail only at the flush)
    if (!ok || rename(tmp, path) != 0) remove(tmp);  // (another thread may have stored it first)
}

// Vertex shaders: every float add/sub/mul/div/fma gets NoContraction, so no compiler fuses or splits them. Depth
// pre-pass and colour pass are different shaders computing the same position, and the colour pass tests EQUAL:
// any difference in fusing leaves holes (foliage flickered black). GLSL's `precise gl_Position` only covers what
// glslang traces back from the position, which the translated register code defeats.
static bool float_arith(const uint32_t *w, uint32_t wc, uint32_t op) {
    switch (op) {
    case 127: case 129: case 131: case 133: case 136:  // FNegate FAdd FSub FMul FDiv
    case 142: case 143: case 144: case 145: case 146: case 148:  // vector/matrix products, Dot
        return true;
    case 12: return wc >= 5 && w[4] == 50;  // ExtInst GLSL.std.450 Fma
    default: return false;
    }
}

static uint32_t *no_contraction(uint32_t *spv, size_t *nwords) {
    enum { OP_DECORATE = 71, DEC_NO_CONTRACTION = 42 };
    size_t n = *nwords, insert = 0, count = 0;
    uint32_t bound = spv[3];
    uint8_t *done = calloc(bound, 1);  // already decorated (glslang does it for what it traces from precise)
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (!insert && op >= 19 && op <= 39) insert = i;  // first type declaration: end of the annotations
        if (op == OP_DECORATE && wc >= 3 && spv[i + 2] == DEC_NO_CONTRACTION && spv[i + 1] < bound) done[spv[i + 1]] = 1;
        i += wc;
    }
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) count++;
        i += wc;
    }
    if (!insert || !count) { free(done); return spv; }
    uint32_t *out = malloc((n + count * 3) * 4);
    memcpy(out, spv, insert * 4);
    size_t o = insert;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) {
            done[spv[i + 2]] = 1;
            out[o++] = 3u << 16 | OP_DECORATE;
            out[o++] = spv[i + 2];  // result id
            out[o++] = DEC_NO_CONTRACTION;
        }
        i += wc;
    }
    memcpy(out + o, spv + insert, (n - insert) * 4);
    *nwords = o + (n - insert);
    free(done);
    free(spv);
    return out;
}

// SPIR-V words of src, or NULL (error logged with the source). *nwords set on success. Thread-safe: one shaderc
// compiler per thread (a shared one behind a lock serialised all the pipeline workers).
// No spirv-opt by default: it rewrote the depth pre-pass and colour-pass vertex shaders differently enough that
// their depths stopped matching (EQUAL test: black holes in foliage), and it was most of the compile time; the
// driver optimises anyway. LARECOMP_VK_OPT=1 turns it back on (experiments).
// (exec.c's compute sweep, #315) this thread's next compiles with the SPIR-V optimizer (LARECOMP_VK_OPT for all)
__thread int vk_spirv_opt_perf;
uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords) {
    uint64_t h = src_hash(src, stage);
    if (vk_spirv_opt_perf) h = (h ^ 0x9E3779B97F4A7C15ull) * 0x100000001B3ull;  // (its own cache entry)
    static int nocache = -1;
    if (nocache < 0) nocache = ENV("LARECOMP_VK_NO_SPIRV_CACHE") != NULL;
    uint32_t *out = nocache ? NULL : cache_load(h, nwords);
    if (out) return out;
    static __thread shaderc_compiler_t comp;
    if (!comp) comp = shaderc_compiler_initialize();
    shaderc_compile_options_t o = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan,  // (SPIR-V 1.6 / 1.5: compat.c)
                                           g_vkc.api >= VK_API_VERSION_1_3 ? shaderc_env_version_vulkan_1_3 : shaderc_env_version_vulkan_1_2);
    shaderc_compile_options_set_optimization_level(o, ENV("LARECOMP_VK_OPT") || vk_spirv_opt_perf ? shaderc_optimization_level_performance
                                                                                  : shaderc_optimization_level_zero);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, src, strlen(src), kind_of(stage), name, "main", o);
    shaderc_compile_options_release(o);
    if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
        static int nlog;
        if (nlog++ < 20) LOG("[shader] %s: GLSL compile failed:\n%s\n%s\n", name, shaderc_result_get_error_message(r), src);
    } else {
        size_t n = shaderc_result_get_length(r);
        out = malloc(n);
        memcpy(out, shaderc_result_get_bytes(r), n);
        *nwords = n / 4;
        if (stage == STAGE_VERTEX) out = no_contraction(out, nwords);
        if (!nocache) cache_store(h, out, *nwords);
    }
    shaderc_result_release(r);
    return out;
}

VkShaderModule vk_module(const uint32_t *spv, size_t nwords) {
    extern uint32_t g_vk_spirv_salt;  // (device.c vk_bad_code_note: a shader the driver's own disk cache doesn't know)
    uint32_t *salted = NULL;
    if (g_vk_spirv_salt && nwords > 5) {
        salted = malloc(nwords * 4);
        memcpy(salted, spv, nwords * 4);
        salted[2] ^= g_vk_spirv_salt << 16;  // (the generator's tool id: read by no one)
    }
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nwords * 4,
                                   .pCode = salted ? salted : spv};
    VkShaderModule m;
    VkResult r = vkCreateShaderModule(g_vk.dev, &ci, NULL, &m);
    free(salted);
    return r == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name) {
    size_t n;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, name, &n);
    if (!spv) return VK_NULL_HANDLE;
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    return m;
}

// ================================================================== reflection
// Just enough SPIR-V parsing to list the descriptor bindings a module declares (set, binding, type).
enum { OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_SAMPLED_IMAGE = 27, OP_TYPE_ARRAY = 28, OP_TYPE_RUNTIME_ARRAY = 29,
       OP_TYPE_STRUCT = 30, OP_TYPE_POINTER = 32, OP_VARIABLE = 59, OP_DECORATE = 71 };
enum { DEC_BLOCK = 2, DEC_BUFFER_BLOCK = 3, DEC_BINDING = 33, DEC_SET = 34 };
enum { SC_UNIFORM_CONSTANT = 0, SC_UNIFORM = 2, SC_STORAGE_BUFFER = 12 };

int vk_reflect(const uint32_t *spv, size_t n, VkBindingInfo *out, int max) {
    if (n < 5 || spv[0] != 0x07230203) return 0;
    uint32_t bound = spv[3];
    int32_t *binding = malloc(bound * sizeof *binding), *set = malloc(bound * sizeof *set);
    uint8_t *flags = calloc(bound, 1);    // 1 Block, 2 BufferBlock
    uint32_t *op = calloc(bound, sizeof *op), *ref = calloc(bound, sizeof *ref), *sc = calloc(bound, sizeof *sc);
    for (uint32_t i = 0; i < bound; i++) binding[i] = set[i] = -1;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, o = spv[i] & 0xFFFF;
        if (!wc) break;
        const uint32_t *w = spv + i;
        if (o == OP_DECORATE && wc >= 3 && w[1] < bound) {
            if (w[2] == DEC_BINDING && wc >= 4) binding[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_SET && wc >= 4) set[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_BLOCK) flags[w[1]] |= 1;
            else if (w[2] == DEC_BUFFER_BLOCK) flags[w[1]] |= 2;
        } else if ((o == OP_TYPE_IMAGE || o == OP_TYPE_SAMPLER || o == OP_TYPE_SAMPLED_IMAGE || o == OP_TYPE_STRUCT) && wc >= 2 && w[1] < bound) {
            op[w[1]] = o;
            if (o == OP_TYPE_IMAGE && wc >= 9) ref[w[1]] = w[7];  // (2: a storage image)
        } else if ((o == OP_TYPE_ARRAY || o == OP_TYPE_RUNTIME_ARRAY) && wc >= 3 && w[1] < bound) {
            op[w[1]] = o;
            ref[w[1]] = w[2];
        } else if (o == OP_TYPE_POINTER && wc >= 4 && w[1] < bound) {
            op[w[1]] = o;
            sc[w[1]] = w[2];
            ref[w[1]] = w[3];
        } else if (o == OP_VARIABLE && wc >= 4 && w[2] < bound && w[1] < bound) {
            op[w[2]] = o;
            ref[w[2]] = w[1];  // pointer type
            sc[w[2]] = w[3];
        }
        i += wc;
    }
    int cnt = 0;
    for (uint32_t id = 0; id < bound && cnt < max; id++) {
        if (op[id] != OP_VARIABLE || binding[id] < 0) continue;
        uint32_t t = ref[ref[id]];  // pointee
        while (t < bound && (op[t] == OP_TYPE_ARRAY || op[t] == OP_TYPE_RUNTIME_ARRAY)) t = ref[t];
        VkDescriptorType dt;
        if (t >= bound) continue;
        if (op[t] == OP_TYPE_SAMPLED_IMAGE) dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (op[t] == OP_TYPE_IMAGE) dt = ref[t] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (op[t] == OP_TYPE_SAMPLER) dt = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (op[t] == OP_TYPE_STRUCT && (sc[id] == SC_STORAGE_BUFFER || (flags[t] & 2))) dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (op[t] == OP_TYPE_STRUCT && sc[id] == SC_UNIFORM) dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else continue;
        out[cnt++] = (VkBindingInfo){(uint32_t)(set[id] < 0 ? 0 : set[id]), (uint32_t)binding[id], dt};
    }
    free(binding); free(set); free(flags); free(op); free(ref); free(sc);
    return cnt;
}

VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages) {
    VkDescriptorSetLayoutBinding lb[96];
    uint32_t k = 0;
    for (int i = 0; i < n && k < 96; i++)
        if (b[i].set == set) lb[k++] = (VkDescriptorSetLayoutBinding){b[i].binding, b[i].type, 1, stages, NULL};
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = k, .pBindings = lb};
    VkDescriptorSetLayout l;
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

// ================================================================== built-in shaders
// The lighting effects' marches and filters in the camera's own axes (exec.c view_camera): a point is xy across and down
// the picture, z ahead of the camera, in metres from it. A full-size pixel p of depth d lies at (p * k + ray.xy, 1) * w,
// w = 1 / (d * ray.z + ray.w): no matrix, and no division but that one. x, y, z: those axes in the world (.w of x and y: k);
// sz: the picture's size and its half's; m, n: each pass's own. pyr_size, pyr_place: the smaller copies beside a
// half-size image, as gtao_common's
static const char view_common[] =
    "#version 450\n"
    "layout(push_constant) uniform P { vec4 x, y, z, ray, sz, m, n; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "const float PI = 3.14159265, HALF_PI = 1.57079633;\n"
    "float view_w(float d) { return 1.0 / (d * pc.ray.z + pc.ray.w); }\n"
    "vec3 ray_at(vec2 p) { return vec3(p * vec2(pc.x.w, pc.y.w) + pc.ray.xy, 1.0); }\n"
    "ivec2 pyr_size(int k) { return (ivec2(pc.sz.zw) + (1 << k) - 1) >> k; }\n"
    "ivec2 pyr_place(int k) {\n"
    "  return k == 0 ? ivec2(0) : ivec2(int(pc.sz.z), k == 1 ? 0 : k == 2 ? pyr_size(1).y : pyr_size(1).y + pyr_size(2).y);\n"
    "}\n"
    "float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n"
    "float facos(float x) { float r = -0.156583 * abs(x) + HALF_PI; r *= sqrt(max(1.0 - abs(x), 0.0)); return x >= 0.0 ? r : PI - r; }\n"
    "vec3 normal_of(vec3 rgb) {\n"
    "  uvec3 g = uvec3(rgb * 255.0 + 0.5);\n"
    "  vec2 e = vec2(float(g.r * 16u + (g.g >> 4)), float((g.g & 15u) * 256u + g.b)) / 4095.0 * 2.0 - 1.0;\n"
    "  vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));\n"
    "  if (n.z < 0.0) n.xy = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);\n"
    "  return n;\n"
    "}\n";
static char *view_shader(const char *body) {  // (kept: the caller's static)
    size_t n = strlen(view_common) + strlen(body) + 1;
    char *s = malloc(n);
    snprintf(s, n, "%s%s", view_common, body);
    return s;
}

static const char *builtin_src(const char *name, int *stage) {
    if (!strcmp(name, "present.vert")) {
        *stage = STAGE_VERTEX;
        // pv[0].x: flip (lower-left origin), pv[1]: uv crop (origin, size). Fullscreen triangle; Vulkan NDC y points down.
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 a; vec4 crop; } pc;\n"
               "layout(location = 0) out vec2 uv;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "  vec2 u = vec2(p.x, pc.a.x > 0.5 ? 1.0 - p.y : p.y);\n"
               "  uv = pc.crop.xy + u * pc.crop.zw;\n"
               "}\n";
    }
    if (!strcmp(name, "present.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform F { layout(offset = 16) vec4 crop; vec4 pf; };\n"  // (pf: the screen filter)
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               // (only the picture's own texels: enlarged, its last ones were blended with what lies past them in the image)
               "  vec2 q = 0.5 / vec2(textureSize(t, 0)), e = crop.xy + crop.zw;\n"
               "  vec3 c = texture(t, clamp(uv, min(crop.xy, e) + q, max(crop.xy, e) - q)).rgb;\n"
               SCREEN_FILTER_SRC("vec3")
               "  o = vec4(c, 1.0);\n"
               "}\n";
    }
    // ---- decoded video, NV12 -> RGBA (exec.c vk_convert_nv12): limited range BT.601, as swscale did (the movies
    // declare no matrix). Fullscreen triangle; Vulkan NDC y points down, so uv = p.
    if (!strcmp(name, "nv12.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "layout(location = 0) out vec2 uv;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "  uv = p;\n"
               "}\n";
    }
    if (!strcmp(name, "depth_scale.frag")) {  // (exec.c depth_blit_draw) the texel under the middle of each pixel; between two: the left / upper one
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { ivec4 src, dst; } pc;\n"  // (x, y, w, h)
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy) - pc.dst.xy;\n"
               "  gl_FragDepth = texelFetch(t, pc.src.xy + ((2 * p + 1) * pc.src.zw - 1) / (2 * pc.dst.zw), 0).r;\n"
               "}\n";
    }
    if (!strcmp(name, "nv12.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D ty;\n"
               "layout(set = 0, binding = 1) uniform sampler2D tuv;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  float y = (texture(ty, uv).r - 16.0 / 255.0) * (255.0 / 219.0);\n"
               "  vec2 c = (texture(tuv, uv).rg - 128.0 / 255.0) * (255.0 / 224.0);\n"
               "  o = vec4(clamp(vec3(y + 1.402 * c.y, y - 0.344136 * c.x - 0.714136 * c.y, y + 1.772 * c.x), 0.0, 1.0), 1.0);\n"
               "}\n";
    }
    if (!strcmp(name, "texcopy.frag")) {  // (texture dumps: alpha kept - foliage, fences, decals are cut out by it)
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = texture(t, uv); }\n";
    }
    // ---- HDR output (F1 > Video > HDR; exec.c vk_hdr_encode): the window's SDR image -> its HDR10 / scRGB image.
    // Everything is paper white bright (cfg.x, in scRGB units of 80 nits) except the game's highlights: above the knee
    // (cfg.z, linear, on the brightest channel) the scene brightens smoothly up to the peak (cfg.y x paper white) - an
    // inverse tone map of the game's SDR picture, as Windows' Auto HDR does. Kept at paper white: what the overlay drew
    // (the window image against `base`, its copy from before the overlay; flags.y) and the game's HUD (the game's shown
    // image against its scene from before the HUD, at the game image's place vp / crop; flags.z, without them nothing is
    // brightened). flags.x: 1 scRGB (linear BT.709), 0 HDR10 (BT.2020, PQ); flags.w: the game image is upside down.
    if (!strcmp(name, "hdr.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D sdr;\n"
               "layout(set = 0, binding = 1) uniform sampler2D base;\n"
               "layout(set = 0, binding = 2) uniform sampler2D shown;\n"
               "layout(set = 0, binding = 3) uniform sampler2D scene;\n"
               "layout(push_constant) uniform P { vec4 vp; vec4 crop; vec4 cfg; vec4 flags; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 lin(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)); }\n"
               "float mx(vec3 v) { return max(v.r, max(v.g, v.b)); }\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec3 c = texelFetch(sdr, p, 0).rgb, l = lin(c);\n"
               "  float ui = pc.flags.y > 0.5 && mx(abs(c - texelFetch(base, p, 0).rgb)) > 1.5 / 255.0 ? 1.0 : 0.0, g = 1.0;\n"
               "  vec2 u = (gl_FragCoord.xy - pc.vp.xy) * pc.vp.zw;\n"
               "  if (pc.flags.z > 0.5 && all(greaterThanEqual(u, vec2(0.0))) && all(lessThanEqual(u, vec2(1.0)))) {\n"
               "    if (pc.flags.w > 0.5) u.y = 1.0 - u.y;\n"
               "    vec2 t = pc.crop.xy + u * pc.crop.zw;\n"
               "    float d = mx(abs(textureLod(shown, t, 0.0).rgb - textureLod(scene, t, 0.0).rgb));\n"
               "    ui = max(ui, smoothstep(2.0 / 255.0, 10.0 / 255.0, d));\n"
               "    float s = clamp((mx(l) - pc.cfg.z) / (1.0 - pc.cfg.z), 0.0, 1.0);\n"
               "    g = mix(1.0 + (pc.cfg.y - 1.0) * s * s, 1.0, ui);\n"
               "  }\n"
               "  l *= g * pc.cfg.x;\n"
               "  if (pc.flags.x > 0.5) { o = vec4(l, 1.0); return; }\n"
               "  const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956);\n"
               "  vec3 n = pow(max(to2020 * l * (80.0 / 10000.0), vec3(0.0)), vec3(0.1593017578125));\n"
               "  o = vec4(pow((0.8359375 + 18.8515625 * n) / (1.0 + 18.6875 * n), vec3(78.84375)), 1.0);\n"
               "}\n";
    }
    // ---- FSR 2's inputs (exec.c fsr2_frame): camera motion vectors and the reactive mask, at the scene's size. The
    // depth (reversed, infinite far plane) at each pixel, its point unjittered (jit.xy: the frame's jitter in pixels,
    // jit.zw: 1 / size), back through this frame's view-projection (inv_cur) and forward through the last frame's
    // (prev): where it was, in pixels from here (FSR 2: current -> previous). The game's clip space has y up (the
    // negative-height viewport). Only the camera moves things: characters (stencil 0x30-0x3F) and foliage (2) also
    // move on their own, so FSR 2 leans on the current frame there (react.x, react.y).
    if (!strcmp(name, "fsr2_mv.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D dep;\n"
               "layout(set = 0, binding = 1) uniform usampler2D sten;\n"
               "layout(set = 0, binding = 2) uniform U { mat4 to_prev; vec4 jit; vec4 react; } u;\n"
               "layout(location = 0) out vec2 mv;\n"
               "layout(location = 1) out float rx;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  float d = max(texelFetch(dep, p, 0).r, 1e-7);\n"
               "  vec2 uv = (gl_FragCoord.xy - u.jit.xy) * u.jit.zw;\n"
               "  vec4 c = u.to_prev * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
               "  vec2 puv = vec2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);\n"
               "  mv = c.w > 0.0 ? (puv - uv) / u.jit.zw : vec2(0.0);\n"
               "  uint s = texelFetch(sten, p, 0).r;\n"
               "  rx = (s & 0xF0u) == 0x30u ? u.react.x : s == 2u ? u.react.y : 0.0;\n"
               "}\n";
    }
    // The plants' motion for DLSS Frame Generation over the camera's (exec.c fg_plants says why): own is what they do besides
    // it. Reads 5 x 5 pixels each, step apart: x for one that moves otherwise, y for the average, z for a character.
    if (!strcmp(name, "fg_plants.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D own;\n"
               "layout(set = 0, binding = 1) uniform sampler2D dep;\n"
               "layout(set = 0, binding = 2) uniform usampler2D sten;\n"
               "layout(set = 0, binding = 3) uniform U { mat4 to_prev; vec4 jit; vec4 px; ivec4 step; } u;\n"
               "layout(location = 0) out vec2 mv;\n"
               "float ramp(float x, float a, float b) { return clamp((x - a) / (b - a), 0.0, 1.0); }\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), hi = ivec2(1.0 / u.jit.zw + 0.5) - 1;\n"
               "  vec2 o = texelFetch(own, p, 0).xy, sum = vec2(0.0);\n"
               "  if (o == vec2(0.0)) discard;\n"
               "  float d = max(texelFetch(dep, p, 0).r, 1e-7), n = 0.0, apart = 0.0;\n"
               "  for (int y = -2; y <= 2; y++)\n"
               "    for (int x = -2; x <= 2; x++) {\n"
               "      ivec2 i = ivec2(x, y), a = clamp(p + i * u.step.y, ivec2(0), hi);\n"
               "      if ((texelFetch(sten, clamp(p + i * u.step.z, ivec2(0), hi), 0).r & 0xF0u) == 0x30u) discard;\n"
               "      vec2 q = texelFetch(own, clamp(p + i * u.step.x, ivec2(0), hi), 0).xy;\n"
               "      if (q != vec2(0.0)) apart = max(apart, distance(q, o));\n"
               "      q = texelFetch(own, a, 0).xy;\n"
               "      if (q == vec2(0.0)) continue;\n"
               "      float k = exp(-4.0 * abs(d / max(texelFetch(dep, a, 0).r, 1e-7) - 1.0));\n"
               "      sum += q * k, n += k;\n"
               "    }\n"
               "  o = mix(o, sum / max(n, 1e-3), ramp(apart * u.px.x, u.px.y, u.px.z));\n"
               "  vec2 uv = (gl_FragCoord.xy - u.jit.xy) * u.jit.zw;\n"
               "  vec4 c = u.to_prev * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
               "  vec2 cam = c.w > 0.0 ? (vec2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) - uv) / u.jit.zw : vec2(0.0);\n"
               "  float all = length(cam) * u.px.x, of = length(o) * u.px.x;\n"
               "  float k = max(ramp(of, 0.5, 1.5), ramp(all, 0.25, 1.0)) * ramp(of / (all + 1e-3), 0.04, 0.08);\n"
               "  if (!(k > 0.0)) discard;\n"
               "  mv = cam + o * k;\n"
               "}\n";
    }
    // ---- motion blur (exec.c mblur_apply). A blur is half of its length: the picture's time is the middle of it.
    // mblur_pack.frag, a pixel of the scene: xy its blur in pixels of the shown picture (len: the share of the frame's motion,
    // what is taken off, the longest, a turn's share), z log2 of its depth, w 1 where a thing standing still begins next to it,
    // in front of it: the shown picture is finer than the scene, its edge pixels reach over by one of the scene's. scl.z 1: some
    // characters' own motion is missing. They have exactly the camera's then, and stay sharp instead (stencil 0x30, fsr2_mv.frag).
    // scl.w 1: the plants' swaying is in the motion too (objmv_plants), and is taken out again (stencil 2)
    if (!strcmp(name, "mblur_pack.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform usampler2D sten;\n"
               "layout(set = 0, binding = 1) uniform sampler2D dep;\n"
               "layout(set = 0, binding = 2) uniform sampler2D mot;\n"
               "layout(push_constant) uniform P { mat4 to_prev; vec4 jit, len, scl; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec2 camera(ivec2 i, float d) {\n"
               "  vec2 uv = (vec2(i) + 0.5 - pc.jit.xy) * pc.jit.zw;\n"
               "  vec4 c = pc.to_prev * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
               "  return c.w > 0.0 ? (vec2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) - uv) / pc.jit.zw : vec2(0.0);\n"
               "}\n"
               "vec2 blur(ivec2 i, float d) {\n"
               "  vec2 v = texelFetch(mot, i, 0).xy;\n"
               "  if (pc.scl.z + pc.scl.w > 0.0) {\n"
               "    uint s = texelFetch(sten, i, 0).r;\n"
               "    vec2 cam = camera(i, d);\n"
               "    if (pc.scl.z > 0.0 && (s & 0xF0u) == 0x30u && distance(v, cam) < 0.03 + 0.002 * length(v)) return vec2(0.0);\n"
               "    if (pc.scl.w > 0.0 && s == 2u) v = cam;\n"
               "  }\n"
               "  float vv = dot(v, v);\n"
               "  if (!(vv > 1e-6 && vv < 1e10)) return vec2(0.0);\n"
               "  float turn = clamp(dot(v, camera(i, 1e-7)) / vv, 0.0, 1.0);\n"
               "  v *= pc.scl.xy;\n"
               "  float l = length(v), t = min(max(l * pc.len.x - pc.len.y, 0.0) * mix(1.0, pc.len.w, turn), pc.len.z);\n"
               "  return v * (0.5 * t / l);\n"
               "}\n"
               "void main() {\n"
               "  ivec2 i = ivec2(gl_FragCoord.xy), hi = ivec2(1.0 / pc.jit.zw + 0.5) - 1;\n"
               "  float d = max(texelFetch(dep, i, 0).r, 1e-7), still = 0.0;\n"
               "  const ivec2 by[4] = ivec2[](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));\n"
               "  for (int k = 0; k < 4; k++) {\n"
               "    ivec2 n = clamp(i + by[k], ivec2(0), hi);\n"
               "    float e = texelFetch(dep, n, 0).r;\n"
               "    if (e > d * 1.1) still = max(still, 1.0 - min(length(blur(n, e)), 1.0));\n"
               "  }\n"
               "  o = vec4(blur(i, d), log2(d), still);\n"
               "}\n";
    }
    // xy: the longest of a.z pixels in a row (a.xy: across, then down), of a picture of b.xy pixels: a tile's. z: the largest
    // step from one pixel to the next, the next tile's first one too (a.w 1: t0 has such a z already). The edges of things that
    // move apart have one; a floor, whose motion changes evenly towards the camera, has none
    if (!strcmp(name, "mblur_tile.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(push_constant) uniform P { vec4 a, b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 dir = ivec2(pc.a.xy), hi = ivec2(pc.b.xy) - 1;\n"
               "  int k = int(pc.a.z);\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy) * (dir * (k - 1) + 1);\n"
               "  vec3 u = texelFetch(t0, min(p, hi), 0).xyz;\n"
               "  vec2 best = u.xy;\n"
               "  float edge = u.z * pc.a.w;\n"
               "  for (int i = 1; i <= k; i++) {\n"
               "    vec3 v = texelFetch(t0, min(p + dir * i, hi), 0).xyz;\n"
               "    edge = max(edge, distance(v.xy, u.xy));\n"
               "    u = v;\n"
               "    if (i == k) break;\n"
               "    edge = max(edge, v.z * pc.a.w);\n"
               "    if (dot(v.xy, v.xy) > dot(best, best)) best = v.xy;\n"
               "  }\n"
               "  o = vec4(best, edge, 0.0);\n"
               "}\n";
    }
    // ... and of the 3 x 3 tiles, a corner's only if it runs towards this one (Guertin, McGuire and Nowrouzezahrai 2014).
    // a.xy: how many tiles
    if (!strcmp(name, "mblur_around.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(push_constant) uniform P { vec4 a; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), hi = ivec2(pc.a.xy) - 1;\n"
               "  vec2 best = vec2(0.0);\n"
               "  float edge = 0.0;\n"
               "  for (int y = -1; y <= 1; y++)\n"
               "    for (int x = -1; x <= 1; x++) {\n"
               "      ivec2 n = p + ivec2(x, y);\n"
               "      if (any(lessThan(n, ivec2(0))) || any(greaterThan(n, hi))) continue;\n"
               "      vec3 v = texelFetch(t0, n, 0).xyz;\n"
               "      edge = max(edge, v.z);\n"
               "      if (x * y != 0 && v.x * v.y * float(x * y) <= 0.0) continue;\n"
               "      if (dot(v.xy, v.xy) > dot(best, best)) best = v.xy;\n"
               "    }\n"
               "  o = vec4(best, edge, 0.0);\n"
               "}\n";
    }
    // Is there anything to blur? t0: the longest of each row of tiles, a.y rows. The one pixel is the command that draws the
    // picture aside and the blur (VkDrawIndirectCommand): no corners where nothing is. As mblur.frag, below half a pixel
    if (!strcmp(name, "mblur_any.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(push_constant) uniform P { vec4 a; } pc;\n"
               "layout(location = 0) out uvec4 o;\n"
               "void main() {\n"
               "  float l = 0.0;\n"
               "  for (int y = 0; y < int(pc.a.y); y++) {\n"
               "    vec2 v = texelFetch(t0, ivec2(0, y), 0).xy;\n"
               "    l = max(l, dot(v, v));\n"
               "  }\n"
               "  o = uvec4(l < 0.25 ? 0u : 3u, 1u, 0u, 0u);\n"
               "}\n";
    }
    if (!strcmp(name, "mblur_aside.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = texelFetch(t0, ivec2(gl_FragCoord.xy), 0); }\n";
    }
    // The blur itself. to: shown pixels to the scene's, and its jitter; sz: 1 / size, a tile, the most samples to each side;
    // prm: noise (0: none), its phase, how much more a pixel next to something still keeps of itself; lim: the scene's and the
    // shown picture's size (Dynamic resolution: a part of their images).
    // Colours are averaged as light, by a square: a little under the display's 2.2, which holds small bright spots back.
    // No noise, or the edges are dotted: along the motion every pixel counts, and once. A sample lies between two of them and
    // reads both, by their weights (w: the last one's is a part). Only a blur longer than all samples reach (wide > 1) has gaps
    // between them, and noise in these.
    // Where nothing near has an edge in its motion (walls, floors, the distance), a plain blur along the pixel's own. Else, at each moment the picture is open: is there
    // something in front, on the longest motion around (m), that comes by here then? Then its colour, else what the pixel itself
    // passes on its own way - but not what stands still in front of that (the character): such a sample is left out
#define MBLUR_COMMON \
               "layout(set = 0, binding = 0) uniform sampler2D col;\n" \
               "layout(set = 0, binding = 1) uniform sampler2D pck;\n" \
               "layout(set = 0, binding = 2) uniform sampler2D til;\n" \
               "layout(push_constant) uniform P { vec4 to, sz, prm, lim; } pc;\n" \
               "layout(location = 0) out vec4 o;\n" \
               "float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n" \
               "vec4 at(vec2 p) { return texelFetch(pck, clamp(ivec2(p * pc.to.xy + pc.to.zw), ivec2(0), ivec2(pc.lim.xy) - 1), 0); }\n" \
               "vec3 light(vec2 p) { vec3 c = textureLod(col, clamp(p, vec2(0.5), pc.lim.zw - 0.5) * pc.sz.xy, 0.0).rgb; return c * c; }\n" \
               "float front(float zs, float zc) { return clamp((zs - zc) * 7.0, 0.0, 1.0); }\n"  /* 1: at least a tenth nearer */ \
               "float reach(vec2 b, vec2 u, float d) {\n"  /* does a thing with the blur b come by d pixels away, towards u? */ \
               "  float l = length(b), c = dot(b, u) / max(l, 1e-4);\n" \
               "  return clamp(l - d + 1.0, 0.0, 1.0) * clamp(2.0 * l, 0.0, 1.0) * c * c;\n" \
               "}\n" \
               "vec2 longest(vec2 p) {\n"  /* blended between tiles: no borders; -v is the same blur as v. */ \
               "  vec2 t = (p * pc.to.xy + pc.to.zw) / pc.sz.z - 0.5, f = fract(t), r = vec2(0.0), m = vec2(0.0);\n" \
               "  ivec2 hi = (ivec2(pc.lim.xy) - 1) / int(pc.sz.z);\n" \
               "  vec2 v[4];\n" \
               "  for (int i = 0; i < 4; i++) {\n" \
               "    v[i] = texelFetch(til, clamp(ivec2(floor(t)) + ivec2(i & 1, i >> 1), ivec2(0), hi), 0).xy;\n" \
               "    if (dot(v[i], v[i]) > dot(r, r)) r = v[i];\n" \
               "  }\n" \
               "  for (int i = 0; i < 4; i++) {\n" \
               "    vec2 g = mix(1.0 - f, f, vec2(i & 1, i >> 1)), w = dot(v[i], r) < 0.0 ? -v[i] : v[i];\n" \
               "    m += w * g.x * g.y;\n" \
               "  }\n" \
               "  return m;\n" \
               "}\n" \
               "bool alike(vec2 p) {\n"  /* nothing near moves apart from what is next to it: the same four tiles' z, in one read */ \
               "  vec2 t = (p * pc.to.xy + pc.to.zw) / pc.sz.z, n = floor((pc.lim.xy - 1.0) / pc.sz.z) + 1.0;\n" \
               "  return all(lessThan(textureGather(til, clamp(t, vec2(1.0), n - 1.0) / vec2(textureSize(til, 0)), 2), vec4(0.25)));\n" \
               "}\n"
    if (!strcmp(name, "mblur.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n" MBLUR_COMMON
               "void main() {\n"
               "  vec2 p = gl_FragCoord.xy;\n"
               "  bool plain = alike(p);\n"
               "  vec4 c = at(p);\n"
               "  vec2 m = plain ? c.xy : longest(p);\n"
               "  float lm = max(abs(m.x), abs(m.y));\n"
               "  if (lm < 0.5) discard;\n"
               "  vec4 pic = textureLod(col, p * pc.sz.xy, 0.0);\n"
               "  float wide = max(lm / (2.0 * pc.sz.w), 1.0), l = lm / wide, j = (fract(ign(p) + pc.prm.y) - 0.5) * pc.prm.x * 2.0 * (wide - 1.0);\n"
               "  int n = int(ceil(l * 0.5 - 0.25));\n"
               "  vec2 u = m / lm;\n"
               "  vec3 cc = pic.rgb * pic.rgb, sum = cc;\n"
               "  float all = 1.0;\n"
               "  if (plain) {\n"
               "    for (int i = 0; i < n; i++) {\n"
               "      vec2 w = clamp(l - float(2 * i) - vec2(0.5, 1.5), 0.0, 1.0);\n"
               "      float k = w.x + w.y, x = (float(2 * i) + 1.0 + w.y / max(k, 1e-4)) * wide;\n"
               "      sum += k * (light(p + u * (x + j)) + light(p + u * (j - x)));\n"
               "      all += 2.0 * k;\n"
               "    }\n"
               "    o = vec4(sqrt(sum / all), pic.a);\n"
               "    return;\n"
               "  }\n"
               "  if (dot(c.xy, u) < 0.0) c.xy = -c.xy;\n"
               "  float lc = length(c.xy), lu = length(u), moved = 0.0;\n"
               "  bool own = lc >= 0.25, same = own && distance(c.xy, m) < 0.5;\n"
               "  vec2 um = u / lu, uc = c.xy / max(lc, 1e-4);\n"
               "  all += c.w * pc.prm.z * 2.0 * l;\n"
               "  sum *= all;\n"
               "  for (int i = 0; i < 2 * n; i++) {\n"
               "    vec2 w = clamp(l - float(i & ~1) - vec2(0.5, 1.5), 0.0, 1.0);\n"
               "    float k = w.x + w.y, x = (float(i & ~1) + 1.0 + w.y / max(k, 1e-4)) * wide, y = (i & 1) == 0 ? j + x : j - x;\n"
               "    vec2 pa = p + u * y, pb = p + c.xy * (y / lm);\n"
               "    vec4 a = at(pa), b = own && !same ? at(pb) : a;\n"
               "    float f = front(a.z, c.z) * reach(a.xy, um, abs(y) * lu), g = 1.0 - f;\n"
               "    vec3 ca = vec3(0.0), cb = cc;\n"
               "    if (own) g *= (1.0 - front(b.z, c.z) * (1.0 - reach(b.xy, uc, abs(y / lm) * lc))) * (1.0 - b.w);\n"
               "    if (f > 0.0 || same) ca = light(pa);\n"
               "    if (own) cb = same ? ca : g > 0.0 ? light(pb) : vec3(0.0);\n"
               "    sum += k * (f * ca + g * cb);\n"
               "    all += k * (f + g);\n"
               "    moved += k * f;\n"
               "  }\n"
               "  if (!own && moved == 0.0) discard;\n"
               "  o = vec4(sqrt(sum / all), pic.a);\n"
               "}\n";
    }
    // (LARECOMP_MBLUR_DEBUG) prm.w 1: the tiles' longest, 2: each pixel's own, 3: next to something still, 4: not the plain blur
    if (!strcmp(name, "mblur_debug.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n" MBLUR_COMMON
               "void main() {\n"
               "  vec2 p = gl_FragCoord.xy;\n"
               "  vec2 m = longest(p);\n"
               "  vec4 c = at(p), pic = textureLod(col, p * pc.sz.xy, 0.0);\n"
               "  vec2 v = pc.prm.w < 1.5 ? m : c.xy;\n"
               "  vec3 s = vec3(length(v), abs(v)) * pc.to.x * vec3(0.05);\n"
               "  if (pc.prm.w > 2.5) s = vec3(pc.prm.w > 3.5 ? float(!alike(p)) : c.w, 0.0, 0.0);\n"
               "  o = vec4(mix(pic.rgb, s, 0.7), pic.a);\n"
               "}\n";
    }
    // DLAA for the clothing screen's character (exec.c pv_resolve), before DLSS: its motion vectors as fsr2_mv's, through
    // the character's own transform (camera x its model matrix: the camera stays, the model turns), none where nothing
    // was drawn (alpha 0); and its alpha as a grey picture, resolved by a DLSS feature of its own.
    if (!strcmp(name, "pv_prep.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D dep;\n"
               "layout(set = 0, binding = 1) uniform sampler2D col;\n"
               "layout(set = 0, binding = 2) uniform U { mat4 to_prev; vec4 jit; } u;\n"
               "layout(location = 0) out vec2 mv;\n"
               "layout(location = 1) out vec4 al;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  float a = texelFetch(col, p, 0).a;\n"
               "  al = vec4(a, a, a, 1.0);\n"
               "  if (a <= 0.0) { mv = vec2(0.0); return; }\n"
               "  float d = max(texelFetch(dep, p, 0).r, 1e-7);\n"
               "  vec2 uv = (gl_FragCoord.xy - u.jit.xy) * u.jit.zw;\n"
               "  vec4 c = u.to_prev * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
               "  vec2 puv = vec2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);\n"
               "  mv = c.w > 0.0 ? (puv - uv) / u.jit.zw : vec2(0.0);\n"
               "}\n";
    }
    // After DLSS: the colour (black where nothing was drawn: alpha-weighted already) and the alpha, each resolved, back
    // into the character's image as colour / alpha - the game blends it with SRC_ALPHA, ONE_MINUS_SRC_ALPHA.
    if (!strcmp(name, "pv_combine.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D oc;\n"
               "layout(set = 0, binding = 1) uniform sampler2D oa;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  float a = clamp(texelFetch(oa, p, 0).r, 0.0, 1.0);\n"
               "  vec3 c = max(texelFetch(oc, p, 0).rgb, vec3(0.0));\n"
               "  o = a > 1.0 / 512.0 ? vec4(min(c / a, vec3(1.0)), a) : vec4(0.0);\n"
               "}\n";
    }
    // ---- post passes before the present (Video tab "Anti-aliasing" / "Upscaler"): exec.c vk_present_draw.
    // Each draws a fullscreen triangle into an image the size of its output; push constants: two vec4.
    if (!strcmp(name, "water_surface.vert")) {  // (exec.c water_surface: p in the world, from the camera's place)
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "layout(push_constant) uniform P { mat4 m; } pc;\n"
               "layout(location = 0) in vec3 p;\n"
               "void main() { gl_Position = pc.m * vec4(p, 1.0); }\n";
    }
    if (!strcmp(name, "post.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "}\n";
    }
    // SMAA 1x (third_party/smaa, runtime/nvn/smaa_data.c): the reference SMAA.hlsl in its GLSL mode, High preset,
    // with an entry point per pass. a = SMAA_RT_METRICS (1 / size, size). The vertex-stage offset helpers run per
    // pixel here. Luma edges (t0 = colour) -> blending weights (t0 = edges, t1 = area, t2 = search) -> neighbourhood
    // blending (t0 = colour, t1 = weights). Vulkan's texture origin is top-left, as SMAA expects (no flips).
    if (!strncmp(name, "smaa_", 5)) {
        *stage = STAGE_FRAGMENT;
        static char *src[3];
        int k = !strcmp(name, "smaa_edge.frag") ? 0 : !strcmp(name, "smaa_weight.frag") ? 1 : !strcmp(name, "smaa_blend.frag") ? 2 : -1;
        if (k < 0) return NULL;
        if (!src[k]) {
            extern const char smaa_hlsl_src[];
            static const char *head =
                "#version 450\n"
                "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
                "#define SMAA_RT_METRICS pc.a\n"
                "#define SMAA_GLSL_4\n"
                "#define SMAA_PRESET_HIGH\n";
            static const char *mains[3] = {
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off[3];\n"
                "  SMAAEdgeDetectionVS(uv, off);\n"
                "  o = vec4(SMAALumaEdgeDetectionPS(uv, off, t0), 0.0, 0.0);\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy, pix;\n"
                "  vec4 off[3];\n"
                "  SMAABlendingWeightCalculationVS(uv, pix, off);\n"
                "  o = SMAABlendingWeightCalculationPS(uv, pix, off, t0, t1, t2, vec4(0.0));\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off;\n"
                "  SMAANeighborhoodBlendingVS(uv, off);\n"
                "  o = vec4(SMAANeighborhoodBlendingPS(uv, off, t0, t1).rgb, 1.0);\n"
                "}\n"};
            size_t n = strlen(head) + strlen(smaa_hlsl_src) + strlen(mains[k]) + 1;
            src[k] = malloc(n);
            snprintf(src[k], n, "%s%s%s", head, smaa_hlsl_src, mains[k]);
        }
        return src[k];
    }
    // AMD FidelityFX Super Resolution 1 (MIT), EASU: edge-adaptive upscale. a = (in / out scale xy, offset zw),
    // b.xy = input size. 12 taps around the source pixel, direction / edge length from luma, Lanczos-2-like
    // weights stretched along the edge, clamped to the nearest 4 (no ringing).
    if (!strcmp(name, "easu.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void setf(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
               "  float dx = lD - lB, dy = lE - lA;\n"
               "  float lx = clamp(abs(dx) / max(max(abs(lD - lC), abs(lC - lB)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  float ly = clamp(abs(dy) / max(max(abs(lE - lC), abs(lC - lA)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  dir += vec2(dx, dy) * w;\n"
               "  len += (lx * lx + ly * ly) * w;\n"
               "}\n"
               "void tapf(inout vec3 ac, inout float aw, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c) {\n"
               "  vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;\n"
               "  float d2 = min(dot(v, v), clp);\n"
               "  float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;\n"
               "  wb *= wb; wa *= wa;\n"
               "  float w = (1.5625 * wb - 0.5625) * wa;\n"
               "  ac += c * w; aw += w;\n"
               "}\n"
               "void main() {\n"
               "  vec2 pp = floor(gl_FragCoord.xy) * pc.a.xy + pc.a.zw;\n"
               "  vec2 fpf = floor(pp); pp -= fpf;\n"
               "  ivec2 fp = ivec2(fpf);\n"
               "  //    b c\n"
               "  //  e f g h\n"
               "  //  i j k l\n"
               "  //    n o\n"
               "  vec3 bC = tap(fp + ivec2(0, -1)), cC = tap(fp + ivec2(1, -1));\n"
               "  vec3 eC = tap(fp + ivec2(-1, 0)), fC = tap(fp), gC = tap(fp + ivec2(1, 0)), hC = tap(fp + ivec2(2, 0));\n"
               "  vec3 iC = tap(fp + ivec2(-1, 1)), jC = tap(fp + ivec2(0, 1)), kC = tap(fp + ivec2(1, 1)), lC = tap(fp + ivec2(2, 1));\n"
               "  vec3 nC = tap(fp + ivec2(0, 2)), oC = tap(fp + ivec2(1, 2));\n"
               "  float bL = lum(bC), cL = lum(cC), eL = lum(eC), fL = lum(fC), gL = lum(gC), hL = lum(hC);\n"
               "  float iL = lum(iC), jL = lum(jC), kL = lum(kC), lL = lum(lC), nL = lum(nC), oL = lum(oC);\n"
               "  vec2 dir = vec2(0.0);\n"
               "  float len = 0.0;\n"
               "  setf(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
               "  setf(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
               "  setf(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
               "  setf(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
               "  float dr = dot(dir, dir);\n"
               "  bool zro = dr < 1.0 / 32768.0;\n"
               "  dir = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dr);\n"
               "  len = len * 0.5; len *= len;\n"
               "  float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
               "  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
               "  float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;\n"
               "  vec3 mn = min(min(fC, gC), min(jC, kC)), mx = max(max(fC, gC), max(jC, kC));\n"
               "  vec3 ac = vec3(0.0);\n"
               "  float aw = 0.0;\n"
               "  tapf(ac, aw, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, bC);\n"
               "  tapf(ac, aw, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, cC);\n"
               "  tapf(ac, aw, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, iC);\n"
               "  tapf(ac, aw, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, jC);\n"
               "  tapf(ac, aw, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, fC);\n"
               "  tapf(ac, aw, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, eC);\n"
               "  tapf(ac, aw, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, kC);\n"
               "  tapf(ac, aw, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, lC);\n"
               "  tapf(ac, aw, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, hC);\n"
               "  tapf(ac, aw, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, gC);\n"
               "  tapf(ac, aw, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, oC);\n"
               "  tapf(ac, aw, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, nC);\n"
               "  o = vec4(min(mx, max(mn, ac / aw)), 1.0);\n"
               "}\n";
    }
    // FSR 1 RCAS: contrast-adaptive sharpening of the EASU output (same size). a.x = sharpness (exp2(-stops)),
    // b.xy = image size. The lobe is limited so the result stays inside the neighbours' range; noise is damped.
    // Box downscale (exec.c post_process): the image is larger than its place in the window (internal resolution
    // above the window's). a = source texels per output pixel (x, y), source size. Every source texel under the
    // output pixel counts, weighted by how much of it is covered (non-integer scales); at most 9 x 9 of them.
    if (!strcmp(name, "boxdown.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  vec2 lo = floor(gl_FragCoord.xy) * pc.a.xy, hi = lo + pc.a.xy;\n"
               "  ivec2 i0 = ivec2(floor(lo)), i1 = min(ivec2(ceil(hi)) - 1, i0 + 8), sz = ivec2(pc.a.zw) - 1;\n"
               "  vec3 s = vec3(0.0);\n"
               "  float n = 0.0;\n"
               "  for (int y = i0.y; y <= i1.y; y++) {\n"
               "    float wy = min(hi.y, float(y + 1)) - max(lo.y, float(y));\n"
               "    for (int x = i0.x; x <= i1.x; x++) {\n"
               "      float w = wy * (min(hi.x, float(x + 1)) - max(lo.x, float(x)));\n"
               "      s += texelFetch(t, clamp(ivec2(x, y), ivec2(0), sz), 0).rgb * w;\n"
               "      n += w;\n"
               "    }\n"
               "  }\n"
               "  o = vec4(s / max(n, 1e-6), 1.0);\n"
               "}\n";
    }
    // Lightmap smoothing (textures.c lm_smooth): an edge-preserving (bilateral) filter per channel over the game's
    // block-compressed lightmap, into an RGBA8 image of the same size. The steps between its 4x4 blocks are small and
    // go; the edges between the atlas's regions are large and stay. Weights on the stored (sRGB-encoded) values.
    // a = sRGB source (1 / 0), sigma in texels, sigma of the values (0-1).
    if (!strcmp(name, "lightmap_smooth.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c)); }\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)); }\n"
               "vec4 load(ivec2 p) { vec4 c = texelFetch(t, p, 0); return pc.a.x > 0.5 ? vec4(enc(max(c.rgb, 0.0)), c.a) : c; }\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), sz = textureSize(t, 0) - 1;\n"
               "  float ss = pc.a.y, sr = pc.a.z;\n"
               "  int r = int(ceil(ss * 2.0));\n"
               "  vec4 c0 = load(p), num = vec4(0.0), den = vec4(0.0);\n"
               "  for (int dy = -r; dy <= r; dy++)\n"
               "    for (int dx = -r; dx <= r; dx++) {\n"
               "      vec4 c = load(clamp(p + ivec2(dx, dy), ivec2(0), sz)), d = c - c0;\n"
               "      vec4 w = exp(-float(dx * dx + dy * dy) / (2.0 * ss * ss)) * exp(-(d * d) / (2.0 * sr * sr));\n"
               "      num += w * c;\n"
               "      den += w;\n"
               "    }\n"
               "  vec4 v = num / den;\n"
               "  o = pc.a.x > 0.5 ? vec4(dec(v.rgb), v.a) : v;\n"
               "}\n";
    }
    if (!strcmp(name, "rcas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  //    b\n"
               "  //  d e f\n"
               "  //    h\n"
               "  vec3 b = tap(ip + ivec2(0, -1)), d = tap(ip + ivec2(-1, 0)), e = tap(ip), f = tap(ip + ivec2(1, 0)), h = tap(ip + ivec2(0, 1));\n"
               "  float bL = lum(b), dL = lum(d), eL = lum(e), fL = lum(f), hL = lum(h);\n"
               "  float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"
               "  float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
               "  nz = 1.0 - 0.5 * clamp(abs(nz) / max(rng, 1.0 / 65536.0), 0.0, 1.0);\n"
               "  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
               "  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1.0 / 65536.0));\n"
               "  vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, vec3(-1.0 / 65536.0));\n"
               "  vec3 lobeRGB = max(-hitMin, hitMax);\n"
               "  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * pc.a.x * nz;\n"
               "  o = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0);\n"
               "}\n";
    }
    // GTAO (exec.c gtao_*): ambient occlusion from Pokémon Z-A's scene depth, after XeGTAO (Intel, MIT licence). The
    // push constants (all three passes): m0..m3 the game's own reconstruction - world position (homogeneous) =
    // ndc.x * m0 + ndc.y * m1 + depth * m2 + m3 -, cam the camera's world position, prm (radius in metres, intensity,
    // ndc y sign, frame), sz (the AO's size, the depth's: the picture's part of those images, exec.c gtao_content - uv
    // 0..1 is that part), prj (tan of the half field of view x / y).
    static const char gtao_common[] =
        "#version 450\n"
        "layout(push_constant) uniform P { vec4 m0, m1, m2, m3, cam, prm, sz, prj; } pc;\n"
        "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
        "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
        "layout(location = 0) out vec4 o;\n"
        "const float PI = 3.14159265, HALF_PI = 1.57079633;\n"
        // depth at a uv of the full-resolution depth (nearest texel: depth isn't filtered)
        "float depth_at(sampler2D d, vec2 uv) {\n"
        "  ivec2 s = ivec2(pc.sz.zw);\n"
        "  return texelFetch(d, clamp(ivec2(uv * pc.sz.zw), ivec2(0), s - 1), 0).r;\n"
        "}\n"
        "vec4 wpos4(vec2 uv, float d) {\n"
        "  vec2 n = vec2(uv.x * 2.0 - 1.0, (uv.y * 2.0 - 1.0) * pc.prm.z);\n"
        "  return n.x * pc.m0 + n.y * pc.m1 + d * pc.m2 + pc.m3;\n"
        "}\n"
        "vec3 wpos(vec2 uv, float d) { vec4 p = wpos4(uv, d); return p.xyz / p.w; }\n"
        // where the half-size texel ip lies in the picture: at the centre of the full-size texel whose depth it goes by.
        // (Its own centre is the corner between four of those: rounding chose one of them, row by row, and a point given
        // the depth of the row above it was under flat ground, which then lit it - all of the ground at 4K, stripes below)
        "vec2 half_uv(vec2 ip) { return (ip * 2.0 + 0.5) / pc.sz.zw; }\n"
        // The marches' taps far from the pixel read smaller copies of the half-size images: 1/2, 1/4 and 1/8 of their
        // size (levels 1 to 3), one above the other to the right of the half-size one in the same image. Taps close
        // together on screen then share texels, where the half-size image alone made nearly each one a cache miss.
        // Level k's texel ip stands for the half-size texel pyr_from(ip, k), in the middle of the 2^k x 2^k it covers.
        "ivec2 pyr_size(int k) { return (ivec2(pc.sz.xy) + (1 << k) - 1) >> k; }\n"
        "ivec2 pyr_place(int k) {\n"
        "  return k == 0 ? ivec2(0) : ivec2(int(pc.sz.x), k == 1 ? 0 : k == 2 ? pyr_size(1).y : pyr_size(1).y + pyr_size(2).y);\n"
        "}\n"
        "ivec2 pyr_from(ivec2 ip, int k) { return min((ip << k) + ((1 << k) >> 1), ivec2(pc.sz.xy) - 1); }\n"
        // (which level and texel of it an image's texel p is, for the passes that make them; false: none)
        "bool pyr_which(ivec2 p, out ivec2 ip, out int k) {\n"
        "  for (k = 0; k < 4; k++) {\n"
        "    ip = p - pyr_place(k);\n"
        "    if (all(greaterThanEqual(ip, ivec2(0))) && all(lessThan(ip, pyr_size(k)))) return true;\n"
        "  }\n"
        "  return false;\n"
        "}\n"
        // (the level for a tap px half-size texels away: its texels stay about a tenth of that, as XeGTAO's)
        "int pyr_level(float px) { return clamp(int(floor(log2(max(px, 1.0)) - 3.3 + 0.5)), 0, 3); }\n"
        "ivec2 pyr_texel(vec2 u, int k) { return clamp(ivec2(u * pc.sz.xy) >> k, ivec2(0), pyr_size(k) - 1); }\n";
    // gtao_h.frag: the march's taps from gtao_down.frag's half-size depth (t2) - a 4x smaller image for the scattered
    // reads, the same as SSGI's (exec.c gtao_before_lighting, LARECOMP_GTAO_HALF). The point and its normal still read
    // the full-size depth (and t1, the G-buffer's normals, when cam.w > 0).
    // gtao_p.frag: the same with the smaller copies beside it for the far taps (gtao_pyr.frag's image in t2)
    // out .r: visibility (1 = open), .gba: the mean of the open directions (world space, * 0.5 + 0.5), for the
    // reflections' occlusion in the lighting (exec.c lit_twin)
    if (!strcmp(name, "gtao.frag") || !strcmp(name, "gtao_h.frag") || !strcmp(name, "gtao_p.frag")) {  // t0 = the scene depth
        *stage = STAGE_FRAGMENT;
        int half = name[5] == 'p' ? 2 : name[5] == 'h';
        static char *srcs[3];
        char *src = srcs[half];
        if (!src) {
            static const char body[] =
                "vec3 pos_at(vec2 uv) { return wpos(uv, depth_at(t0, uv)); }\n"
                "#if GTAO_HALF == 2\n"
                "vec3 pos_far(vec2 u, int k) {\n"
                "  if (any(lessThan(u, vec2(0.0))) || any(greaterThan(u, vec2(1.0)))) k = 0;\n"  // (past the edge: the edge's own texel)
                "  ivec2 ip = pyr_texel(u, k);\n"
                "  return wpos(half_uv(vec2(pyr_from(ip, k))), texelFetch(t2, pyr_place(k) + ip, 0).r);\n"
                "}\n"
                "#elif GTAO_HALF == 1\n"
                "vec3 pos_far(vec2 u, int k) {\n"
                "  ivec2 ip = clamp(ivec2(u * pc.sz.xy), ivec2(0), ivec2(pc.sz.xy) - 1);\n"
                "  return wpos(half_uv(vec2(ip)), texelFetch(t2, ip, 0).r);\n"
                "}\n"
                "#else\n"
                "vec3 pos_far(vec2 u, int k) { return pos_at(u); }\n"
                "#endif\n"
                "float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n"
                "float facos(float x) { float r = -0.156583 * abs(x) + HALF_PI; r *= sqrt(1.0 - abs(x)); return x >= 0.0 ? r : PI - r; }\n"
                "void main() {\n"
                "  vec2 uv = half_uv(gl_FragCoord.xy - 0.5);\n"
                "  float d = depth_at(t0, uv);\n"
                "  vec4 P4 = wpos4(uv, d);\n"
                "  if (abs(P4.w) < 1e-7) { o = vec4(1.0); return; }\n"
                "  vec3 P = P4.xyz / P4.w;\n"
                "  float dist = length(pc.cam.xyz - P);\n"
                "  if (!(dist > 0.05 && dist < 400.0)) { o = vec4(1.0); return; }\n"  // (sky, far: open)
                "  vec3 V = (pc.cam.xyz - P) / dist;\n"
                // the normal from the depth: on each axis the neighbour closer in depth (no smearing across edges)
                "  vec2 px = 1.0 / pc.sz.zw;\n"
                "  vec3 Pl = pos_at(uv - vec2(px.x * 2.0, 0.0)), Pr = pos_at(uv + vec2(px.x * 2.0, 0.0));\n"
                "  vec3 Pu = pos_at(uv - vec2(0.0, px.y * 2.0)), Pd = pos_at(uv + vec2(0.0, px.y * 2.0));\n"
                // (at the picture's edge: the neighbour inside it - past the edge there is no depth, only the edge's again)
                "  bvec2 lo = lessThan(uv, px * 2.0), hi = greaterThan(uv, 1.0 - px * 2.0);\n"
                "  vec3 dx = lo.x || !hi.x && length(Pr - P) < length(P - Pl) ? Pr - P : P - Pl;\n"
                "  vec3 dy = lo.y || !hi.y && length(Pd - P) < length(P - Pu) ? Pd - P : P - Pu;\n"
                "  vec3 N = normalize(cross(dy, dx));\n"
                // cam.w > 0: t1 is the G-buffer's normals - the game's own, smooth across a character's polygons (the
                // depth's are flat per polygon: on faces and bodies close up the AO changed at each polygon's edge, in
                // stripes). World space, octahedral, 12 bits each: x = R * 16 + G's high nibble, y = G's low nibble *
                // 256 + B (as the lighting shader decodes them)
                "  if (pc.cam.w > 0.0) {\n"
                "    uvec3 g = uvec3(texelFetch(t1, clamp(ivec2(uv * pc.sz.zw), ivec2(0), ivec2(pc.sz.zw) - 1), 0).rgb * 255.0 + 0.5);\n"
                "    vec2 e = vec2(float(g.r * 16u + (g.g >> 4)), float((g.g & 15u) * 256u + g.b)) / 4095.0 * 2.0 - 1.0;\n"
                "    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));\n"
                "    if (n.z < 0.0) n.xy = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);\n"
                "    if (dot(n, n) > 1e-6) { n = normalize(n); if (dot(n, V) > 0.0) N = n; }\n"  // (facing away: keep the depth's)
                "  }\n"
                "  if (dot(N, V) < 0.0) N = -N;\n"
                "  if (pc.prj.z == 2.0) { o = vec4(N * 0.5 + 0.5, 1.0); return; }\n"  // (debug: the normals)
                "  if (pc.prj.z == 3.0) { o = vec4(vec3(fract(dist / 5.0)), 1.0); return; }\n"  // (debug: 5 m bands)
                "  float radius = pc.prm.x;\n"
                "  vec2 rUV = 0.5 * radius / (dist * pc.prj.xy);\n"  // (the radius in uv at that distance)
                "  if (rUV.x * pc.sz.x < 1.0) { o = vec4(1.0); return; }\n"
                // |cam.w|: the widest the radius gets on screen (a fraction of its width). Close up - a face in a
                // conversation - 1.5 m spans more than the screen, and the few steps spread over it left blotches
                "  float rk = min(1.0, abs(pc.cam.w) / rUV.x);\n"
                "  rUV *= rk; radius *= rk;\n"
                "  float falloffRange = 0.615 * radius, falloffFrom = radius * (1.0 - 0.615);\n"
                "  float falloffMul = -1.0 / falloffRange, falloffAdd = falloffFrom / falloffRange + 1.0;\n"
                "  float n0 = ign(gl_FragCoord.xy + pc.prm.w * 5.588238), n1 = ign(gl_FragCoord.yx * 1.37 + 17.0 + pc.prm.w * 3.1);\n"
                "  int SLICES = int(pc.prj.w), STEPS = int(fract(pc.prj.w) * 100.0 + 0.5);\n"
                "  float vis = 0.0;\n"
                "  vec3 bent = N * 1e-3;\n"
                "  for (int s = 0; s < SLICES; s++) {\n"
                "    float phi = (float(s) + n0) * PI / float(SLICES);\n"
                "    vec2 dir = vec2(cos(phi), sin(phi));\n"
                // the slice's plane holds the view ray and the screen direction: its 3D direction from a point at the
                // same depth along that screen direction
                "    vec3 D3 = wpos(uv + dir * rUV * 0.25, d) - P;\n"
                "    vec3 orthoDir = D3 - V * dot(D3, V);\n"
                "    if (dot(orthoDir, orthoDir) < 1e-12) continue;\n"
                "    orthoDir = normalize(orthoDir);\n"
                "    vec3 axis = normalize(cross(orthoDir, V));\n"
                "    vec3 projN = N - axis * dot(N, axis);\n"
                "    float projNLen = length(projN);\n"
                "    float signN = sign(dot(orthoDir, projN));\n"
                "    float cosN = clamp(dot(projN, V) / max(projNLen, 1e-6), 0.0, 1.0);\n"
                "    float n = signN * facos(cosN);\n"
                "    float low0 = cos(n + HALF_PI), low1 = cos(n - HALF_PI);\n"
                "    float hc0 = low0, hc1 = low1, reach = length(dir * rUV * pc.sz.xy);\n"
                "    for (int j = 0; j < STEPS; j++) {\n"
                "      float t = (float(j) + fract(n1 + float(j) * 0.618034)) / float(STEPS);\n"
                "      t = t * t;\n"
                "      vec2 off = dir * (rUV * t + 1.0 / pc.sz.xy);\n"
                "      int k = pyr_level(reach * t + 1.0);\n"
                "      vec3 d0 = pos_far(uv + off, k) - P, d1 = pos_far(uv - off, k) - P;\n"
                // (XeGTAO's thin occluder compensation: a sample far in front of the point - a grass blade, a railing -
                // counts as farther away along the view axis, so it occludes less: thin things aren't solid walls)
                "      float l0 = length(d0 + V * dot(d0, V) * 2.0), l1 = length(d1 + V * dot(d1, V) * 2.0);\n"
                "      float sh0 = dot(normalize(d0 + 1e-9), V), sh1 = dot(normalize(d1 + 1e-9), V);\n"  // (the true direction)
                "      float w0 = clamp(l0 * falloffMul + falloffAdd, 0.0, 1.0), w1 = clamp(l1 * falloffMul + falloffAdd, 0.0, 1.0);\n"
                "      hc0 = max(hc0, mix(low0, sh0 - 0.1, w0));\n"
                "      hc1 = max(hc1, mix(low1, sh1 - 0.1, w1));\n"
                "    }\n"
                "    float h0 = -facos(hc1), h1 = facos(hc0);\n"
                "    h0 = n + clamp(h0 - n, -HALF_PI, HALF_PI);\n"
                "    h1 = n + clamp(h1 - n, -HALF_PI, HALF_PI);\n"
                "    float sinN = sin(n);\n"
                "    float a0 = (cosN + 2.0 * h0 * sinN - cos(2.0 * h0 - n)) * 0.25;\n"
                "    float a1 = (cosN + 2.0 * h1 * sinN - cos(2.0 * h1 - n)) * 0.25;\n"
                "    vis += projNLen * (a0 + a1);\n"
                "    float hm = 0.5 * (h0 + h1);\n"
                "    bent += (V * cos(hm) + orthoDir * sin(hm)) * projNLen * max(a0 + a1, 0.0);\n"
                "  }\n"
                "  vis = clamp(vis / float(SLICES), 0.0, 1.0);\n"
                "  vis = pow(vis, 1.6);\n"  // (XeGTAO's final power, softened: the game's lighting is soft already)
                "  o = vec4(vis, normalize(bent) * 0.5 + 0.5);\n"
                "}\n";
            const char *defs = half == 2 ? "#define GTAO_HALF 2\nlayout(set = 0, binding = 2) uniform sampler2D t2;\n"
                             : half      ? "#define GTAO_HALF 1\nlayout(set = 0, binding = 2) uniform sampler2D t2;\n"
                                         : "#define GTAO_HALF 0\n";
            size_t n = strlen(gtao_common) + strlen(defs) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s%s", gtao_common, defs, body);
            srcs[half] = src;
        }
        return src;
    }
    // gtao_p.frag so: t0 the scene depth, t1 the G-buffer's normals, t2 the half-size depth and its copies. m: the radius
    // (metres), the widest it gets on screen (a share of the width; < 0: no normals in t1), slices, steps; n: the noise pattern.
    // Each tap needs only its distance and its height along the view ray
    if (!strcmp(name, "gtao_v.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "vec3 full_at(ivec2 p) { p = clamp(p, ivec2(0), ivec2(pc.sz.xy) - 1); return ray_at(vec2(p) + 0.5) * view_w(texelFetch(t0, p, 0).r); }\n"
            "ivec2 row;\n"
            // the point the half-size picture has at h (in its texels), by its smaller copy k
            "vec3 tap(vec2 h, int k) {\n"
            "  vec2 in_ = clamp(h, vec2(0.0), pc.sz.zw - 0.5);\n"
            "  if (in_ != h) k = 0;\n"  // (past the edge: the edge's own texel)
            "  ivec2 q = ivec2(in_) >> k, at = k == 0 ? q : q + ivec2(int(pc.sz.z), k == 1 ? 0 : k == 2 ? row.x : row.y);\n"
            "  return vec3(min(vec2(q) * float(2 << k) + (k == 0 ? 0.5 : float(1 << k) + 0.5), pc.sz.zw * 2.0 - 1.5) * vec2(pc.x.w, pc.y.w) + pc.ray.xy, 1.0) * view_w(texelFetch(t2, at, 0).r);\n"
            "}\n"
            "void main() {\n"
            "  o = vec4(1.0);\n"
            "  ivec2 ip = min(ivec2(gl_FragCoord.xy) * 2, ivec2(pc.sz.xy) - 1);\n"
            "  float d = texelFetch(t0, ip, 0).r, w = view_w(d);\n"
            "  vec2 at = vec2(ip) + 0.5;\n"
            "  vec3 ray = ray_at(at), P = ray * w;\n"
            "  float dist = length(ray) * w;\n"
            "  if (d <= 0.0 || !(dist > 0.05 && dist < 400.0)) return;\n"
            "  vec3 V = -normalize(ray), N = vec3(0.0);\n"
            "  bool have = false;\n"
            "  if (pc.m.y > 0.0) {\n"
            "    vec3 n = normal_of(texelFetch(t1, ip, 0).rgb);\n"
            "    if (dot(n, n) > 1e-6) { n = normalize(n); N = vec3(dot(n, pc.x.xyz), dot(n, pc.y.xyz), dot(n, pc.z.xyz)); have = dot(N, V) > 0.0; }\n"
            "  }\n"
            // (no normal there, or one that faces away: from the depth, on each axis the neighbour closer in depth)
            "  if (!have) {\n"
            "    vec3 Pl = full_at(ip - ivec2(2, 0)), Pr = full_at(ip + ivec2(2, 0)), Pu = full_at(ip - ivec2(0, 2)), Pd = full_at(ip + ivec2(0, 2));\n"
            "    bvec2 lo = lessThan(ip, ivec2(2)), hi = greaterThanEqual(ip, ivec2(pc.sz.xy) - 2);\n"
            "    vec3 dx = lo.x || !hi.x && length(Pr - P) < length(P - Pl) ? Pr - P : P - Pl;\n"
            "    vec3 dy = lo.y || !hi.y && length(Pd - P) < length(P - Pu) ? Pd - P : P - Pu;\n"
            "    N = normalize(cross(dy, dx));\n"
            "    if (dot(N, V) < 0.0) N = -N;\n"
            "  }\n"
            "  float radius = pc.m.x;\n"
            "  vec2 px = radius / (dist * vec2(pc.x.w, pc.y.w) * pc.sz.xy) * pc.sz.zw;\n"  // (the radius in half-size texels)
            "  if (px.x < 1.0) return;\n"
            "  float rk = min(1.0, abs(pc.m.y) * pc.sz.z / px.x);\n"
            "  px *= rk; radius *= rk;\n"
            "  float mul = -1.0 / (0.615 * radius), add = (1.0 - 0.615) / 0.615 + 1.0;\n"
            "  float n0 = ign(gl_FragCoord.xy + pc.n.x * 5.588238), n1 = ign(gl_FragCoord.yx * 1.37 + 17.0 + pc.n.x * 3.1);\n"
            "  int SLICES = int(pc.m.z), STEPS = int(pc.m.w);\n"
            "  vec2 from = at / pc.sz.xy * pc.sz.zw;\n"
            "  row = ivec2(pyr_size(1).y, pyr_size(1).y + pyr_size(2).y);\n"
            "  float vis = 0.0, eps = 4e-6 * w;\n"
            "  vec3 bent = N * 1e-3;\n"
            "  for (int s = 0; s < SLICES; s++) {\n"
            "    float phi = (float(s) + n0) * PI / float(SLICES);\n"
            "    vec2 dir = vec2(cos(phi), sin(phi));\n"
            "    vec3 D = vec3(dir, 0.0), across = normalize(D - V * dot(D, V)), axis = cross(across, V);\n"
            "    vec3 pn = N - axis * dot(N, axis);\n"
            "    float pl = length(pn), side = sign(dot(across, pn)), cosN = clamp(dot(pn, V) / max(pl, 1e-6), 0.0, 1.0);\n"
            "    float n = side * facos(cosN), sinN = sin(n);\n"
            "    vec2 low = vec2(-sinN, sinN), hc = low, go = dir * px;\n"
            "    float reach = length(go);\n"
            "    for (int j = 0; j < STEPS; j++) {\n"
            "      float t = (float(j) + fract(n1 + float(j) * 0.618034)) / float(STEPS);\n"
            "      t = t * t;\n"
            "      vec2 off = go * t + dir;\n"
            "      int k = clamp(int(floor(log2(max(reach * t + 1.0, 1.0)) - 2.8)), 0, 3);\n"
            "      vec3 d0 = tap(from + off, k) - P, d1 = tap(from - off, k) - P;\n"
            // (a tap on the pixel itself has no direction: tiny behind it, so it covers nothing)
            "      vec2 c = vec2(dot(d0, V), dot(d1, V)) - eps, l2 = vec2(dot(d0, d0), dot(d1, d1)) + eps * eps;\n"
            "      vec2 far = clamp(sqrt(l2 + 8.0 * c * c) * mul + add, 0.0, 1.0);\n"
            "      hc = max(hc, mix(low, c * inversesqrt(l2) - 0.1, far));\n"
            "    }\n"
            "    float a = -facos(hc.y), b = facos(hc.x);\n"
            "    a = n + clamp(a - n, -HALF_PI, HALF_PI);\n"
            "    b = n + clamp(b - n, -HALF_PI, HALF_PI);\n"
            "    float open = (2.0 * cosN + 2.0 * (a + b) * sinN - cos(2.0 * a - n) - cos(2.0 * b - n)) * 0.25;\n"
            "    vis += pl * open;\n"
            "    float hm = 0.5 * (a + b);\n"
            "    bent += (V * cos(hm) + across * sin(hm)) * pl * max(open, 0.0);\n"
            "  }\n"
            "  vis = pow(clamp(vis / float(SLICES), 0.0, 1.0), 1.6);\n"
            "  bent = normalize(bent);\n"
            "  o = vec4(vis, (pc.x.xyz * bent.x + pc.y.xyz * bent.y + pc.z.xyz * bent.z) * 0.5 + 0.5);\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // gtao_blur.frag so: t0 the raw AO, t1 the half-size depth (a 25th of the reads at full size: in the cache)
    if (!strcmp(name, "gtao_vblur.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy), last = ivec2(pc.sz.zw) - 1;\n"
            "  float w = view_w(texelFetch(t1, ip, 0).r), far = length(ray_at(vec2(ip) * 2.0 + 0.5)), lim = -far / (0.03 * w * far + 0.01);\n"
            "  vec4 sum = texelFetch(t0, ip, 0);\n"
            "  float n = 1.0;\n"
            "  for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++) {\n"
            "    if (x == 0 && y == 0) continue;\n"
            "    ivec2 q = clamp(ip + ivec2(x, y), ivec2(0), last);\n"
            "    float a = exp(abs(view_w(texelFetch(t1, q, 0).r) - w) * lim) / (1.0 + float(x * x + y * y) * 0.25);\n"
            "    sum += texelFetch(t0, q, 0) * a;\n"
            "    n += a;\n"
            "  }\n"
            "  o = sum / n;\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // gtao_vblur.frag's second time round, mixed into the last frames' AO where those saw the same spot (exec.c gtao_fin): t0
    // the AO filtered once, t1 the last frame's, t2 the half-size depth, t3 the last frame's; x, y, z, m.xyz: where a point was
    // in the last picture, m.w how much of this frame's goes in, n: ndc y's sign, the last picture's size. The old
    // value counts as far as what is around the pixel now goes, and a little more: nothing trails behind what moves
    if (!strcmp(name, "gtao_fin.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy), last = ivec2(pc.sz.zw) - 1;\n"
            "  float d = texelFetch(t2, ip, 0).r, w = view_w(d);\n"
            "  vec3 ray = ray_at(vec2(ip) * 2.0 + 0.5);\n"
            "  float far = length(ray), lim = -far / (0.03 * w * far + 0.01), n = 0.0;\n"
            "  vec4 lo = vec4(1.0), hi = vec4(0.0);\n"
            "  o = vec4(0.0);\n"
            "  for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++) {\n"
            "    ivec2 q = clamp(ip + ivec2(x, y), ivec2(0), last);\n"
            "    float a = exp(abs(view_w(texelFetch(t2, q, 0).r) - w) * lim) / (1.0 + float(x * x + y * y) * 0.25);\n"
            "    vec4 v = texelFetch(t0, q, 0);\n"
            "    lo = min(lo, v); hi = max(hi, v);\n"
            "    o += v * a; n += a;\n"
            "  }\n"
            "  o /= n;\n"
            "  if (d <= 0.0 || pc.m.w >= 1.0) return;\n"
            "  vec3 c = (ray.x * pc.x.xyz + ray.y * pc.y.xyz + pc.z.xyz) * w + pc.m.xyz;\n"
            "  if (c.z <= 0.0) return;\n"
            "  vec2 h = (c.xy / c.z * vec2(1.0, pc.n.x) * 0.5 + 0.5) * pc.n.yz;\n"
            "  if (any(lessThan(h, vec2(0.0))) || any(greaterThanEqual(h, pc.n.yz))) return;\n"
            "  h = (h - 0.5) * 0.5;\n"
            "  last = (ivec2(pc.n.yz) + 1) / 2 - 1;\n"
            "  vec2 b = floor(h), f = h - b;\n"
            "  vec4 old = vec4(0.0);\n"
            "  n = 0.0;\n"
            "  for (int i = 0; i < 4; i++) {\n"
            "    ivec2 o2 = ivec2(i & 1, i >> 1), at = ivec2(b) + o2;\n"
            "    if (any(lessThan(at, ivec2(0))) || any(greaterThan(at, last))) continue;\n"
            "    float k = (o2.x == 1 ? f.x : 1.0 - f.x) * (o2.y == 1 ? f.y : 1.0 - f.y) * step(abs(view_w(texelFetch(t3, at, 0).r) - c.z), 0.04 * c.z + 0.02);\n"
            "    old += k * texelFetch(t1, at, 0); n += k;\n"
            "  }\n"
            "  if (n <= 0.05) return;\n"
            "  old = clamp(old / n, lo - 0.05, hi + 0.05);\n"
            "  o = mix(old, o, mix(1.0, pc.m.w, min(n * 2.0, 1.0)));\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // gtao_apply.frag so: t0 the AO, t1 the scene depth, t2 the half-size depth; m.x the strength. The four half-size texels
    // around the pixel in one gather, the depths they were made from beside them
    if (!strcmp(name, "gtao_vapply.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
            "  float w = view_w(texelFetch(t1, ip, 0).r), far = length(ray_at(gl_FragCoord.xy)), lim = -far / (0.02 * w * far + 0.02);\n"
            "  vec2 hp = (gl_FragCoord.xy - 0.5) * 0.5, b = clamp(floor(hp), vec2(0.0), pc.sz.zw - 2.0), f = min(hp - b, 1.0);\n"
            "  vec4 td = textureGather(t2, (b + 1.0) / vec2(textureSize(t2, 0)), 0);\n"  // (x: below left, y: below right, z: right, w: this one)
            "  vec4 k = (vec4(1.0 - f.x, f.x, f.x, 1.0 - f.x) * vec4(f.y, f.y, 1.0 - f.y, 1.0 - f.y) + 1e-3) * exp(abs(1.0 / (td * pc.ray.z + pc.ray.w) - w) * lim);\n"
            "  float n = dot(k, vec4(1.0));\n"
            // (none of them at this depth: the pixel's own)
            "  if (n <= 1e-5) k = vec4(0.0, 0.0, 0.0, 1.0), n = 1.0, b = vec2(ip >> 1);\n"
            "  k /= n;\n"
            "  float v = dot(textureGather(t0, (b + 1.0) / vec2(textureSize(t0, 0)), 0), k);\n"
            "  o = vec4(vec3(max(mix(1.0, v, pc.m.x), 0.0)), 1.0);\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // ---- the wide ambient occlusion (exec.c gtao_wide): gtao_v.frag's reach made longer, with ssgi_n.frag's bits. t0 the
    // scene depth, t1 the G-buffer's normals, t2 the half-size depth, t3 its smaller copies. m: the reach (metres), the
    // widest it gets on screen (a share of the width; < 0: no normals in t1), steps + 100 x slices (+ 1000: t3 holds the copies
    // alone, else beside the half-size depth), how steeply the closest things must rise over the surface to count (a sine);
    // z.w: how far from the camera only what is close is left (metres), for the haze's and the sunlit far houses' sake; n: the
    // noise pattern, how thick things are taken to be (metres, and more the farther they are: the steps get wider too), how much far things
    // count, how much close ones do. A slice's half circle is cut into 32 parts that each take in as much of the light a matt
    // surface gets (GTAO's integral, Jimenez 2016). What a step finds shuts those between its front and its back
    // (Therrien, Levesque, Gilet 2023): light still comes in behind a railing or a leaf.
    // out: as gtao_v.frag, the power of 1.6 too
    if (!strcmp(name, "gtao_w.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
            "vec3 full_at(ivec2 p) { p = clamp(p, ivec2(0), ivec2(pc.sz.xy) - 1); return ray_at(vec2(p) + 0.5) * view_w(texelFetch(t0, p, 0).r); }\n"
            "void main() {\n"
            "  o = vec4(1.0);\n"
            "  ivec2 ip = min(ivec2(gl_FragCoord.xy) * 2, ivec2(pc.sz.xy) - 1);\n"
            "  float d = texelFetch(t0, ip, 0).r, w = view_w(d);\n"
            "  if (d <= 0.0 || !(w > 0.05 && w < 400.0)) return;\n"
            "  vec2 at = vec2(ip) + 0.5;\n"
            "  vec3 ray = ray_at(at), P = ray * w, V = -normalize(ray), N = vec3(0.0);\n"
            "  bool have = false;\n"
            "  if (pc.m.y > 0.0) {\n"
            "    vec3 n = normal_of(texelFetch(t1, ip, 0).rgb);\n"
            "    if (dot(n, n) > 1e-6) { n = normalize(n); N = vec3(dot(n, pc.x.xyz), dot(n, pc.y.xyz), dot(n, pc.z.xyz)); have = dot(N, V) > 0.0; }\n"
            "  }\n"
            // (no normal there, or one that faces away: from the depth, as gtao_v.frag)
            "  if (!have) {\n"
            "    vec3 Pl = full_at(ip - ivec2(2, 0)), Pr = full_at(ip + ivec2(2, 0)), Pu = full_at(ip - ivec2(0, 2)), Pd = full_at(ip + ivec2(0, 2));\n"
            "    bvec2 lo = lessThan(ip, ivec2(2)), hi = greaterThanEqual(ip, ivec2(pc.sz.xy) - 2);\n"
            "    vec3 dx = lo.x || !hi.x && length(Pr - P) < length(P - Pl) ? Pr - P : P - Pl;\n"
            "    vec3 dy = lo.y || !hi.y && length(Pd - P) < length(P - Pu) ? Pd - P : P - Pu;\n"
            "    N = normalize(cross(dy, dx));\n"
            "    if (dot(N, V) < 0.0) N = -N;\n"
            "  }\n"
            "  float gone = smoothstep(0.5, 1.0, w / pc.z.w), reach = mix(pc.m.x, min(pc.m.x, 2.0), gone), r2 = reach * reach, eps = 4e-6 * w;\n"
            "  vec2 px = reach / (w * vec2(pc.x.w, pc.y.w) * pc.sz.xy) * pc.sz.zw;\n"  // (the reach in half-size texels)
            "  if (px.x < 1.0) return;\n"
            "  px *= min(1.0, abs(pc.m.y) * pc.sz.z / px.x);\n"
            "  float n0 = ign(gl_FragCoord.xy + pc.n.x * 5.588238), n1 = ign(gl_FragCoord.yx * 1.37 + 17.0 + pc.n.x * 3.1);\n"
            "  int way = int(pc.m.z), STEPS = way % 100, SLICES = way / 100 % 10;\n"
            "  vec2 from = at / pc.sz.xy * pc.sz.zw, end = pc.sz.zw * 2.0 - 1.5;\n"
            "  ivec2 top = ivec2(pc.sz.zw) - 1;\n"
            "  int wide = way >= 1000 ? 0 : int(pc.sz.z), h1 = pyr_size(1).y, h2 = h1 + pyr_size(2).y;\n"
            "  float vis = 0.0, all = 0.0;\n"
            "  vec3 bent = N * 0.02;\n"
            "  for (int s = 0; s < SLICES; s++) {\n"
            "    float phi = (float(s) + n0) * PI / float(SLICES);\n"
            "    vec2 dir = vec2(cos(phi), sin(phi)), go = dir * px;\n"
            "    vec3 D = vec3(dir, 0.0), across = normalize(D - V * dot(D, V)), axis = cross(across, V);\n"
            "    vec3 pn = N - axis * dot(N, axis);\n"
            "    float pl = max(length(pn), 1e-4), cosN = clamp(dot(pn, V) / pl, 0.0, 1.0), n = sign(dot(across, pn)) * facos(cosN), sinN = sin(n);\n"
            // (the light from the slice's one end up to V, and from end to end)
            "    float low = 0.5 * (cosN + (n - HALF_PI) * sinN), whole = cosN + n * sinN, far = length(go), shut = 0.0;\n"
            "    vec2 unit = go / far, lost = vec2(0.0);\n"
            "    uint covered = 0u;\n"
            "    for (int j = 0; j < STEPS; j++) {\n"
            // (close together near the point and wide far out, but a texel apart at least)
            "      float r = fract(n1 + float(j) * 0.618034), t = (float(j) + r) / float(STEPS), len = 1.0 + max(far * t * t * t, float(j) + r);\n"
            "      int k = clamp(int(floor(log2(len) - 2.8)), 0, 3);\n"
            "      float cell = float(2 << k), mid = k == 0 ? 0.5 : float(1 << k) + 0.5;\n"
            "      for (float side = -1.0; side < 2.0; side += 2.0) {\n"
            "        vec2 u = from + side * unit * len;\n"
            "        if (any(lessThan(u, vec2(0.0))) || any(greaterThan(u, pc.sz.zw))) continue;\n"
            "        ivec2 q = min(ivec2(u), top) >> k;\n"
            "        float sd = k == 0 ? texelFetch(t2, q, 0).r : texelFetch(t3, q + ivec2(wide, k == 1 ? 0 : k == 2 ? h1 : h2), 0).r;\n"
            "        if (sd <= 0.0) continue;\n"
            "        vec3 dq = vec3(min(vec2(q) * cell + mid, end) * vec2(pc.x.w, pc.y.w) + pc.ray.xy, 1.0) * view_w(sd) - P;\n"
            "        float l2 = dot(dq, dq), l = sqrt(l2);\n"
            // (the surface itself shuts nothing. A tap lies a little beside its slice: seen at a flat angle, open ground
            // would find itself in its way. Close by it has to rise more: a rounded thing's normals lean away from the flat
            // polygons it is made of, whose edges would show)
            "        if (l2 > r2 || dot(dq, N) < mix(pc.m.w, min(pc.m.w, 0.08), smoothstep(0.0, 0.3, l)) * l + eps) continue;\n"
            "        float v = dot(dq, V), thick = pc.n.y * (1.0 + 1.4 * l), vb = v - thick;\n"
            "        vec2 c = vec2(v, vb) * inversesqrt(vec2(l2, max(l2 - thick * (v + vb), 1e-9))), si = side * sqrt(max(1.0 - c * c, 0.0));\n"
            "        bvec2 under = lessThan(c * cosN + si * sinN, vec2(0.0));\n"
            "        vec2 a = (low + 0.5 * (side * si * (si * cosN - c * sinN) + vec2(facos(c.x), facos(c.y)) * sinN)) / whole;\n"
            "        a = clamp(mix(a, vec2(side * 0.5 + 0.5), under), 0.0, 1.0);\n"
            "        int b0 = int(min(a.x, a.y) * 32.0 + n1), bn = int(max(a.x, a.y) * 32.0 + n1) - b0;\n"
            "        if (bn <= 0) continue;\n"
            "        uint m = (bn >= 32 ? 0xFFFFFFFFu : (1u << bn) - 1u) << b0, fresh = m & ~covered;\n"
            "        covered |= m;\n"
            "        if (fresh == 0u) continue;\n"
            // (what is close - a belly over the ground, a foot - counts most; what is far gently, and less towards the end)
            "        float much = float(bitCount(fresh)) / 32.0 * mix(pc.n.w, pc.n.z * (1.0 - gone), smoothstep(0.4, 2.0, l)) * (1.0 - smoothstep(0.7, 1.0, l / reach));\n"
            "        shut += much;\n"
            "        lost += much * normalize(vec2(c.x, si.x) + (under.y ? side * vec2(-sinN, cosN) : vec2(c.y, si.y)) + 1e-6);\n"
            "      }\n"
            "    }\n"
            "    float share = pl * whole;\n"
            "    all += share;\n"
            "    vis += share * max(1.0 - shut, 0.0);\n"
            // (the mean open direction: the slice's own, 2/3 long with nothing in the way, less what is shut)
            "    lost = vec2(cosN, sinN) * (2.0 / 3.0) - lost / max(shut, 1.0);\n"
            "    bent += share * (V * lost.x + across * lost.y);\n"
            "  }\n"
            "  vis = pow(clamp(vis / all, 0.0, 1.0), 1.6);\n"
            "  bent = normalize(bent);\n"
            "  o = vec4(vis, (pc.x.xyz * bent.x + pc.y.xyz * bent.y + pc.z.xyz * bent.z) * 0.5 + 0.5);\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // gtao_vblur.frag for it: t0 the raw AO, t1 the half-size depth, t2 the G-buffer's normals. What counts is how far a
    // neighbour's point lies from the plane of the pixel's own surface, in half-size texels there: a railing and the
    // wall close behind it, a leg and the ground stay apart, slanted ground stays one. (0.6 % of the distance at least:
    // else each leaf would keep its own noise)
    if (!strcmp(name, "gtao_wblur.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy), last = ivec2(pc.sz.zw) - 1;\n"
            "  vec3 ray = ray_at(vec2(ip) * 2.0 + 0.5), V = -normalize(ray), n_ = normal_of(texelFetch(t2, min(ip * 2, ivec2(pc.sz.xy) - 1), 0).rgb);\n"
            "  n_ /= max(length(n_), 1e-6);\n"
            "  vec3 N = vec3(dot(n_, pc.x.xyz), dot(n_, pc.y.xyz), dot(n_, pc.z.xyz));\n"
            "  if (dot(N, V) < 0.02) N = V;\n"  // (none, or one that faces away)
            "  float w = view_w(texelFetch(t1, ip, 0).r), own = dot(ray, N) * w, lim = -1.0 / (max(2.0 * pc.x.w, 0.006) * w + 0.002);\n"
            "  vec4 sum = texelFetch(t0, ip, 0);\n"
            "  float n = 1.0;\n"
            "  for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++) {\n"
            "    if (x == 0 && y == 0) continue;\n"
            "    ivec2 q = clamp(ip + ivec2(x, y), ivec2(0), last);\n"
            "    float off = dot(ray_at(vec2(q) * 2.0 + 0.5), N) * view_w(texelFetch(t1, q, 0).r) - own;\n"
            "    float a = exp(abs(off) * lim) / (1.0 + float(x * x + y * y) * 0.25);\n"
            "    sum += texelFetch(t0, q, 0) * a;\n"
            "    n += a;\n"
            "  }\n"
            "  o = sum / n;\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // gtao_fin.frag for the wide one: neighbours count as in gtao_wblur.frag. t4 the G-buffer's normals; z.w and n.w, sz.zw: the
    // camera's x and y axes in the world (axis_fold; the half size is worked out from sz.xy here), m.w's sign: the side its
    // z axis is on. The old value's bounds are still those of all around: over leaves few neighbours count, and it is there
    // that the frames have to be averaged
    if (!strcmp(name, "gtao_wfin.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
            "layout(set = 0, binding = 4) uniform sampler2D t4;\n"
            "vec3 unfold(vec2 e) {\n"
            "  vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));\n"
            "  if (n.z < 0.0) n.xy = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);\n"
            "  return normalize(n);\n"
            "}\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy), last = (ivec2(pc.sz.xy) + 1) / 2 - 1;\n"
            "  float d = texelFetch(t2, ip, 0).r, w = view_w(d), share = abs(pc.m.w), n = 0.0;\n"
            "  vec3 ray = ray_at(vec2(ip) * 2.0 + 0.5), V = -normalize(ray), n_ = normal_of(texelFetch(t4, min(ip * 2, ivec2(pc.sz.xy) - 1), 0).rgb);\n"
            "  n_ /= max(length(n_), 1e-6);\n"
            "  vec3 X = unfold(vec2(pc.z.w, pc.n.w)), Y = unfold(pc.sz.zw), N = vec3(dot(n_, X), dot(n_, Y), dot(n_, cross(X, Y)) * sign(pc.m.w));\n"
            "  if (dot(N, V) < 0.02) N = V;\n"
            "  float own = dot(ray, N) * w, lim = -1.0 / (max(2.0 * pc.x.w, 0.006) * w + 0.002);\n"
            "  vec4 lo = vec4(1.0), hi = vec4(0.0);\n"
            "  o = vec4(0.0);\n"
            "  for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++) {\n"
            "    ivec2 q = clamp(ip + ivec2(x, y), ivec2(0), last);\n"
            "    float off = dot(ray_at(vec2(q) * 2.0 + 0.5), N) * view_w(texelFetch(t2, q, 0).r) - own;\n"
            "    float a = exp(abs(off) * lim) / (1.0 + float(x * x + y * y) * 0.25);\n"
            "    vec4 v = texelFetch(t0, q, 0);\n"
            "    lo = min(lo, v); hi = max(hi, v);\n"
            "    o += v * a; n += a;\n"
            "  }\n"
            "  o /= n;\n"
            "  if (d <= 0.0 || share >= 1.0) return;\n"
            "  vec3 c = (ray.x * pc.x.xyz + ray.y * pc.y.xyz + pc.z.xyz) * w + pc.m.xyz;\n"
            "  if (c.z <= 0.0) return;\n"
            "  vec2 h = (c.xy / c.z * vec2(1.0, pc.n.x) * 0.5 + 0.5) * pc.n.yz;\n"
            "  if (any(lessThan(h, vec2(0.0))) || any(greaterThanEqual(h, pc.n.yz))) return;\n"
            "  h = (h - 0.5) * 0.5;\n"
            "  last = (ivec2(pc.n.yz) + 1) / 2 - 1;\n"
            "  vec2 b = floor(h), f = h - b;\n"
            "  vec4 old = vec4(0.0);\n"
            "  n = 0.0;\n"
            "  for (int i = 0; i < 4; i++) {\n"
            "    ivec2 o2 = ivec2(i & 1, i >> 1), at = ivec2(b) + o2;\n"
            "    if (any(lessThan(at, ivec2(0))) || any(greaterThan(at, last))) continue;\n"
            "    float k = (o2.x == 1 ? f.x : 1.0 - f.x) * (o2.y == 1 ? f.y : 1.0 - f.y) * step(abs(view_w(texelFetch(t3, at, 0).r) - c.z), 0.04 * c.z + 0.02);\n"
            "    old += k * texelFetch(t1, at, 0); n += k;\n"
            "  }\n"
            "  if (n <= 0.05) return;\n"
            "  old = clamp(old / n, lo - 0.05, hi + 0.05);\n"
            "  o = mix(old, o, mix(1.0, share, min(n * 2.0, 1.0)));\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // gtao_vapply.frag for it: t3 the G-buffer's albedo. Light that reaches a corner is thrown back and forth there before it
    // leaves, on bright things more of it, each time in their colour (Jimenez 2016's fit of it; the lighting's reflections count
    // on the same: exec.c lit_twin, later_)
    if (!strcmp(name, "gtao_wapply.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
            "  float w = view_w(texelFetch(t1, ip, 0).r), far = length(ray_at(gl_FragCoord.xy)), lim = -far / (0.02 * w * far + 0.02);\n"
            "  vec2 hp = (gl_FragCoord.xy - 0.5) * 0.5, b = clamp(floor(hp), vec2(0.0), pc.sz.zw - 2.0), f = min(hp - b, 1.0);\n"
            "  vec4 td = textureGather(t2, (b + 1.0) / vec2(textureSize(t2, 0)), 0);\n"  // (x: below left, y: below right, z: right, w: this one)
            "  vec4 k = (vec4(1.0 - f.x, f.x, f.x, 1.0 - f.x) * vec4(f.y, f.y, 1.0 - f.y, 1.0 - f.y) + 1e-3) * exp(abs(1.0 / (td * pc.ray.z + pc.ray.w) - w) * lim);\n"
            "  float n = dot(k, vec4(1.0));\n"
            "  if (n <= 1e-5) k = vec4(0.0, 0.0, 0.0, 1.0), n = 1.0, b = vec2(ip >> 1);\n"
            "  k /= n;\n"
            "  float v = dot(textureGather(t0, (b + 1.0) / vec2(textureSize(t0, 0)), 0), k);\n"
            "  vec3 al = texelFetch(t3, ip, 0).rgb, c = max(((v * (2.0404 * al - 0.3324) + (0.6417 - 4.7951 * al)) * v + (2.7552 * al + 0.6903)) * v, vec3(v));\n"
            "  o = vec4(clamp(mix(vec3(1.0), c, pc.m.x), 0.0, 1.0), 1.0);\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    if (!strcmp(name, "gtao_down.frag")) {  // t0 = the scene depth: half size, each 2x2's top-left depth (R32F)
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  o = vec4(texelFetch(t0, clamp(ivec2(gl_FragCoord.xy) * 2, ivec2(0), ivec2(pc.sz.zw) - 1), 0).r);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    if (!strcmp(name, "gtao_pyr.frag")) {  // gtao_down.frag's image with its 1/2, 1/4 and 1/8 copies beside it (gtao_common)
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  ivec2 ip; int k;\n"
                "  if (!pyr_which(ivec2(gl_FragCoord.xy), ip, k)) { o = vec4(0.0); return; }\n"
                "  o = vec4(texelFetch(t0, clamp(pyr_from(ip, k) * 2, ivec2(0), ivec2(pc.sz.zw) - 1), 0).r);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    // the wide AO's own smaller copies (gtao_w.frag's t3): gtao_pyr.frag's without the half-size one. Every other texel, as on a
    // chessboard, keeps the nearest depth of those it covers instead of one picked from them (the largest: it grows
    // towards the camera), so far taps find railings, posts and legs too
    if (!strcmp(name, "gtao_near.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  ivec2 ip; int k;\n"
                "  if (!pyr_which(ivec2(gl_FragCoord.xy) + ivec2(int(pc.sz.x), 0), ip, k)) { o = vec4(0.0); return; }\n"
                "  float d = texelFetch(t0, clamp(pyr_from(ip, k) * 2, ivec2(0), ivec2(pc.sz.zw) - 1), 0).r;\n"
                "  if (((ip.x + ip.y) & 1) == 0) {\n"
                "    int n = k == 1 ? 2 : 4, gap = (2 << k) / n;\n"  // (all of its pixels, but for the 1/8 copy: a quarter of them)
                "    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {\n"
                "      vec2 b = min(vec2((ip << (k + 1)) + ivec2(x, y) * gap), pc.sz.zw - 2.0);\n"
                "      vec4 g = textureGather(t0, (b + 1.0) / vec2(textureSize(t0, 0)), 0);\n"
                "      d = max(d, max(max(g.x, g.y), max(g.z, g.w)));\n"
                "    }\n"
                "  }\n"
                "  o = vec4(d);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    if (!strcmp(name, "gtao_blur.frag")) {  // t0 = raw AO (and its open direction), t1 = the scene depth: a 5x5 depth-aware average
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  vec2 uv = half_uv(gl_FragCoord.xy - 0.5);\n"
                "  vec4 c4 = wpos4(uv, depth_at(t1, uv));\n"
                "  if (abs(c4.w) < 1e-7) { o = vec4(1.0); return; }\n"
                "  float cd = length(c4.xyz / c4.w - pc.cam.xyz);\n"
                "  vec4 sum = vec4(0.0);\n"
                "  float wsum = 0.0;\n"
                "  for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++) {\n"
                "    vec2 u = half_uv(gl_FragCoord.xy - 0.5 + vec2(x, y));\n"
                "    vec4 p4 = wpos4(u, depth_at(t1, u));\n"
                "    float sd = abs(p4.w) < 1e-7 ? 1e9 : length(p4.xyz / p4.w - pc.cam.xyz);\n"
                "    float w = exp(-abs(sd - cd) / (0.03 * cd + 0.01)) * (1.0 / (1.0 + float(x * x + y * y) * 0.25));\n"
                "    sum += texelFetch(t0, clamp(ivec2(gl_FragCoord.xy) + ivec2(x, y), ivec2(0), ivec2(pc.sz.xy) - 1), 0) * w;\n"
                "    wsum += w;\n"
                "  }\n"
                "  o = sum / max(wsum, 1e-6);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    if (!strcmp(name, "gtao_apply.frag")) {  // t0 = the filtered AO (half size, bilinear): drawn with a multiply blend
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy / pc.sz.zw;\n"  // (sz.zw: the lit image's size here)
                // depth-aware upsampling: of the 4 half-size AO texels around, those at this pixel's distance count
                // (a background texel's AO doesn't spill onto a character's arm in front of it)
                "  vec4 c4 = wpos4(uv, depth_at(t1, uv));\n"
                "  float cd = abs(c4.w) < 1e-7 ? 1e9 : length(c4.xyz / c4.w - pc.cam.xyz);\n"
                "  vec2 hp = (gl_FragCoord.xy - 0.5) * 0.5, b = floor(hp), fr = hp - b;\n"
                "  float v = 0.0, ws = 0.0;\n"
                "  for (int k = 0; k < 4; k++) {\n"
                "    vec2 o2 = vec2(k & 1, k >> 1), tc = b + o2;\n"
                "    vec2 tuv = half_uv(tc);\n"
                "    vec4 t4 = wpos4(tuv, depth_at(t1, tuv));\n"
                "    float td = abs(t4.w) < 1e-7 ? 1e9 : length(t4.xyz / t4.w - pc.cam.xyz);\n"
                "    float bw = (o2.x > 0.5 ? fr.x : 1.0 - fr.x) * (o2.y > 0.5 ? fr.y : 1.0 - fr.y) + 1e-3;\n"
                "    float w = bw * exp(-abs(td - cd) / (0.02 * cd + 0.02));\n"
                "    v += w * texelFetch(t0, clamp(ivec2(tc), ivec2(0), ivec2(pc.sz.xy) - 1), 0).r; ws += w;\n"
                "  }\n"
                "  ivec2 near = clamp(ivec2(uv * pc.sz.xy), ivec2(0), ivec2(pc.sz.xy) - 1);\n"
                "  v = ws > 1e-5 ? v / ws : texelFetch(t0, near, 0).r;\n"
                "  if (pc.prj.z >= 2.0) { o = vec4(texelFetch(t0, near, 0).rgb, 1.0); return; }\n"
                "  o = pc.prj.z != 0.0 ? vec4(vec3(v), 1.0) : vec4(vec3(max(mix(1.0, v, pc.prm.y), 0.0)), 1.0);\n"  // (strength above 1: a stronger darkening, never below black)
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    // ---- screen-space indirect light (exec.c ssgi_apply), with GTAO's camera and push constants (gtao_common):
    // prm.x the reach in metres, prm.y the strength, prj.z debug (1: the bounce light alone), prj.w the slices.
    // ssgi.frag (half size; t0 = the scene depth, t1 = the lit image): per slice and side, marching away from the pixel,
    // each surface seen above the horizon so far lights it with its own lit colour over the angle it newly covers
    // (cos-weighted: the band between the old and the new horizon, cos a_old - cos a_new) - one bounce of the game's
    // light from what is on screen. Sky (no depth) and things past the reach give nothing: the game's own ambient
    // light covers them. Out .rgb: the cos-weighted mean incoming light (x the albedo: the light it reflects).
    // ssgi_h.frag: the march's taps from half-size images - t2 gtao_down.frag's depth for each, t3 ssgi_down.frag's lit
    // colour for those that light the point - instead of the full-size depth and lit image (exec.c ssgi_apply,
    // LARECOMP_SSGI_HALF). The point itself and its normal still read the full-size depth.
    // ssgi_p.frag: the same with the smaller copies beside them for the far taps (gtao_pyr.frag's, ssgi_pyr.frag's image)
    if (!strcmp(name, "ssgi.frag") || !strcmp(name, "ssgi_h.frag") || !strcmp(name, "ssgi_p.frag")) {
        *stage = STAGE_FRAGMENT;
        int half = name[5] == 'p' ? 2 : name[5] == 'h';
        static char *srcs[3];
        char *src = srcs[half];
        if (!src) {
            static const char body[] =
                "vec3 pos_at(vec2 uv) { return wpos(uv, depth_at(t0, uv)); }\n"
                "float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n"
                "void main() {\n"
                "  vec2 uv = half_uv(gl_FragCoord.xy - 0.5);\n"
                "  float d = depth_at(t0, uv);\n"
                "  vec4 P4 = wpos4(uv, d);\n"
                "  if (abs(P4.w) < 1e-7) { o = vec4(0.0); return; }\n"
                "  vec3 P = P4.xyz / P4.w;\n"
                "  float dist = length(pc.cam.xyz - P);\n"
                "  if (!(dist > 0.05 && dist < 300.0)) { o = vec4(0.0); return; }\n"
                "  vec3 V = (pc.cam.xyz - P) / dist;\n"
                "  vec2 px = 1.0 / pc.sz.zw;\n"
                "  vec3 Pl = pos_at(uv - vec2(px.x * 2.0, 0.0)), Pr = pos_at(uv + vec2(px.x * 2.0, 0.0));\n"
                "  vec3 Pu = pos_at(uv - vec2(0.0, px.y * 2.0)), Pd = pos_at(uv + vec2(0.0, px.y * 2.0));\n"
                // (at the picture's edge: the neighbour inside it - past the edge there is no depth, only the edge's again)
                "  bvec2 lo = lessThan(uv, px * 2.0), hi = greaterThan(uv, 1.0 - px * 2.0);\n"
                "  vec3 dx = lo.x || !hi.x && length(Pr - P) < length(P - Pl) ? Pr - P : P - Pl;\n"
                "  vec3 dy = lo.y || !hi.y && length(Pd - P) < length(P - Pu) ? Pd - P : P - Pu;\n"
                "  vec3 N = normalize(cross(dy, dx));\n"
                "  if (dot(N, V) < 0.0) N = -N;\n"
                "  float radius = pc.prm.x;\n"
                "  vec2 rUV = 0.5 * radius / (dist * pc.prj.xy);\n"
                "  if (rUV.x * pc.sz.x < 2.0) { o = vec4(0.0); return; }\n"
                "  rUV = min(rUV, vec2(0.25));\n"  // (close up: at most a quarter of the screen)
                "  float n0 = ign(gl_FragCoord.xy + pc.prm.w * 5.588238), n1 = ign(gl_FragCoord.yx * 1.37 + 17.0 + pc.prm.w * 3.1);\n"
                "  int SLICES = int(pc.prj.w), STEPS = int(fract(pc.prj.w) * 100.0 + 0.5);\n"
                "  vec3 sum = vec3(0.0);\n"
                "  for (int s = 0; s < SLICES; s++) {\n"
                "    float phi = (float(s) + n0) * PI / float(SLICES);\n"
                "    vec2 dir = vec2(cos(phi), sin(phi));\n"
                "    float reach = length(dir * rUV * pc.sz.xy);\n"
                "    for (int side = -1; side <= 1; side += 2) {\n"
                "      float hs = 0.0;\n"  // (the horizon so far: the sine of its elevation above the surface)
                "      for (int j = 0; j < STEPS; j++) {\n"
                "        float t = (float(j) + fract(n1 + float(j) * 0.618034)) / float(STEPS);\n"
                "        t = t * t;\n"
                "        vec2 su = uv + float(side) * dir * (rUV * t + 2.0 / pc.sz.xy);\n"
                "        if (any(lessThan(su, vec2(0.0))) || any(greaterThan(su, vec2(1.0)))) break;\n"
                "#if SSGI_HALF == 2\n"
                "        int k = pyr_level(reach * t + 2.0);\n"
                "        ivec2 ip = pyr_texel(su, k);\n"
                "        vec2 qu = half_uv(vec2(pyr_from(ip, k)));\n"
                "        ip += pyr_place(k);\n"
                "        float sd = texelFetch(t2, ip, 0).r;\n"
                "        vec4 Q4 = wpos4(qu, sd);\n"
                "#elif SSGI_HALF == 1\n"
                "        ivec2 ip = clamp(ivec2(su * pc.sz.xy), ivec2(0), ivec2(pc.sz.xy) - 1);\n"
                "        float sd = texelFetch(t2, ip, 0).r;\n"
                "        vec4 Q4 = wpos4(half_uv(vec2(ip)), sd);\n"
                "#else\n"
                "        float sd = depth_at(t0, su);\n"
                "        vec4 Q4 = wpos4(su, sd);\n"
                "#endif\n"
                "        if (abs(Q4.w) < 1e-7) continue;\n"
                "        vec3 dq = Q4.xyz / Q4.w - P;\n"
                "        float l = length(dq);\n"
                "        if (l < 1e-3 || l > radius) continue;\n"
                "        float e = dot(dq / l, N);\n"
                "        if (e <= hs) continue;\n"
                "        float band = sqrt(max(1.0 - hs * hs, 0.0)) - sqrt(max(1.0 - e * e, 0.0));\n"
                "        float fall = 1.0 - l / radius;\n"
                "#if SSGI_HALF > 0\n"
                "        sum += texelFetch(t3, ip, 0).rgb * band * fall;\n"
                "#else\n"
                "        sum += textureLod(t1, min(su * pc.sz.zw, pc.sz.zw - 0.5) / vec2(textureSize(t1, 0)), 0.0).rgb * band * fall;\n"
                "#endif\n"
                "        hs = e;\n"
                "      }\n"
                "    }\n"
                "  }\n"
                "  o = vec4(sum / float(2 * SLICES), 1.0);\n"
                "}\n";
            static const char tex[] = "layout(set = 0, binding = 2) uniform sampler2D t2;\nlayout(set = 0, binding = 3) uniform sampler2D t3;\n";
            size_t n = strlen(gtao_common) + strlen(tex) + strlen(body) + 32;
            src = malloc(n);
            snprintf(src, n, "%s#define SSGI_HALF %d\n%s%s", gtao_common, half, half ? tex : "", body);
            srcs[half] = src;
        }
        return src;
    }
    if (!strcmp(name, "ssgi_down.frag")) {  // t1 = the lit image: half size, its 2x2 mean
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
                "  o = vec4(textureLod(t1, min(vec2(ip) * 2.0 + 1.0, pc.sz.zw - 0.5) / vec2(textureSize(t1, 0)), 0.0).rgb, 1.0);\n"  // (bilinear at the 2x2's corner: their mean)
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    if (!strcmp(name, "ssgi_pyr.frag")) {  // ssgi_down.frag's image with its 1/2, 1/4 and 1/8 copies beside it (gtao_common)
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            // (each texel the mean of the picture under it, from up to 4x4 bilinear reads spread over it)
            static const char body[] =
                "void main() {\n"
                "  ivec2 ip; int k;\n"
                "  if (!pyr_which(ivec2(gl_FragCoord.xy), ip, k)) { o = vec4(0.0); return; }\n"
                "  int n = min(1 << k, 4);\n"
                "  float cell = float(2 << k), step = cell / float(n);\n"
                "  vec3 c = vec3(0.0);\n"
                "  for (int y = 0; y < n; y++) for (int x = 0; x < n; x++)\n"
                "    c += textureLod(t1, min(vec2(ip) * cell + (vec2(x, y) + 0.5) * step, pc.sz.zw - 0.5) / vec2(textureSize(t1, 0)), 0.0).rgb;\n"
                "  o = vec4(c / float(n * n), 1.0);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    if (!strcmp(name, "ssgi_blur.frag")) {  // t0 = the raw bounce light, t1 = the scene depth: a 5x5 depth-aware average
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  vec2 uv = half_uv(gl_FragCoord.xy - 0.5);\n"
                "  vec4 c4 = wpos4(uv, depth_at(t1, uv));\n"
                "  if (abs(c4.w) < 1e-7) { o = vec4(0.0); return; }\n"
                "  float cd = length(c4.xyz / c4.w - pc.cam.xyz);\n"
                "  vec3 sum = vec3(0.0);\n"
                "  float wsum = 0.0;\n"
                "  for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++) {\n"
                "    vec2 u = half_uv(gl_FragCoord.xy - 0.5 + vec2(x, y));\n"
                "    vec4 p4 = wpos4(u, depth_at(t1, u));\n"
                "    float sd = abs(p4.w) < 1e-7 ? 1e9 : length(p4.xyz / p4.w - pc.cam.xyz);\n"
                "    float w = exp(-abs(sd - cd) / (0.03 * cd + 0.01)) * (1.0 / (1.0 + float(x * x + y * y) * 0.25));\n"
                "    sum += texelFetch(t0, clamp(ivec2(gl_FragCoord.xy) + ivec2(x, y), ivec2(0), ivec2(pc.sz.xy) - 1), 0).rgb * w;\n"
                "    wsum += w;\n"
                "  }\n"
                "  o = vec4(sum / max(wsum, 1e-6), 1.0);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    // t0 = the filtered bounce light (half size), t1 = the scene depth, t2 = the G-buffer's albedo: drawn with an
    // additive blend onto the lit image (debug: the bounce light alone, replacing it)
    if (!strcmp(name, "ssgi_apply.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy / pc.sz.zw;\n"
                "  vec4 c4 = wpos4(uv, depth_at(t1, uv));\n"
                "  float cd = abs(c4.w) < 1e-7 ? 1e9 : length(c4.xyz / c4.w - pc.cam.xyz);\n"
                "  vec2 hp = (gl_FragCoord.xy - 0.5) * 0.5, b = floor(hp), fr = hp - b;\n"
                "  vec3 v = vec3(0.0);\n"
                "  float ws = 0.0;\n"
                "  for (int k = 0; k < 4; k++) {\n"
                "    vec2 o2 = vec2(k & 1, k >> 1), tc = b + o2;\n"
                "    vec2 tuv = half_uv(tc);\n"
                "    vec4 t4 = wpos4(tuv, depth_at(t1, tuv));\n"
                "    float td = abs(t4.w) < 1e-7 ? 1e9 : length(t4.xyz / t4.w - pc.cam.xyz);\n"
                "    float bw = (o2.x > 0.5 ? fr.x : 1.0 - fr.x) * (o2.y > 0.5 ? fr.y : 1.0 - fr.y) + 1e-3;\n"
                "    float w = bw * exp(-abs(td - cd) / (0.02 * cd + 0.02));\n"
                "    v += w * texelFetch(t0, clamp(ivec2(tc), ivec2(0), ivec2(pc.sz.xy) - 1), 0).rgb; ws += w;\n"
                "  }\n"
                "  v = ws > 1e-5 ? v / ws : texelFetch(t0, clamp(ivec2(uv * pc.sz.xy), ivec2(0), ivec2(pc.sz.xy) - 1), 0).rgb;\n"
                "  if (pc.prj.z != 0.0) { o = vec4(v, 1.0); return; }\n"
                "  o = vec4(texelFetch(t2, ivec2(gl_FragCoord.xy), 0).rgb * v * pc.prm.y, 1.0);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    // ---- reflections on shiny opaque surfaces (exec.c ssr_*). ssr_cam: the camera from exec.c ssr_push. A pixel's point is
    // w (its distance along the view) x (ndc.x a + ndc.y b + c), from the camera; 1 / w is linear in the depth (a.w, b.w);
    // a metre along world x, y, z adds r0, r1, r2 to a point's clip x, y, w. So the ray is a straight line in clip space
    // and nothing goes through the world's coordinates, which are too large for floats to keep a millimetre apart.
    // The G-buffer as the lighting reads it: normal in 12 + 12 bits, octahedral; its alpha the reflection's mask; the
    // albedo's alpha the roughness; the next one's green how metallic. The stencil's bits 3 to 5 are the kind of material:
    // 1, 2 and 4 (skin, hair, leaves...) use those channels for other things, and are left with the game's own.
    static const char ssr_common[] =
        "#version 450\n"
        "layout(push_constant) uniform P { vec4 a, b, c, r0, r1, r2, sz, prm; } pc;\n"  // sz: the picture, its half; prm: flip y, steps, roughest, pattern
        "layout(location = 0) out vec4 o;\n"
        "float view_w(float d) { return 1.0 / (d * pc.a.w + pc.b.w); }\n"
        "vec2 to_ndc(vec2 px) { return (px / pc.sz.xy * 2.0 - 1.0) * vec2(1.0, pc.prm.x); }\n"
        "vec3 view_ray(vec2 ndc) { return ndc.x * pc.a.xyz + ndc.y * pc.b.xyz + pc.c.xyz; }\n"
        "vec3 normal_of(vec3 rgb) {\n"
        "  uvec3 g = uvec3(rgb * 255.0 + 0.5);\n"
        "  vec2 e = vec2(float(g.r * 16u + (g.g >> 4)), float((g.g & 15u) * 256u + g.b)) / 4095.0 * 2.0 - 1.0;\n"
        "  vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));\n"
        "  if (n.z < 0.0) n.xy = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);\n"
        "  return normalize(n);\n"
        "}\n"
        // the share of the light from the mirror's side a surface gives back, exactly as the game's lighting has it
        // (Karis' fit for mobile, 2014; f0 0.04 x the mask, or the colour of a metal)
        "vec3 env_brdf(vec3 f0, float mask, float rough, float nv) {\n"
        "  vec4 r = rough * vec4(-1.0, -0.0275, -0.572, 0.022) + vec4(1.0, 0.0425, 1.04, -0.04);\n"
        "  float a4 = min(r.x * r.x, exp2(-9.28 * nv)) * r.x + r.y;\n"
        "  return max(f0 * (-1.04 * a4 + r.z) + mask * (1.04 * a4 + r.w), 0.0);\n"
        "}\n"
        "vec3 f0_of(vec3 albedo, float metal, float mask) { return mix(vec3(0.04 * mask), albedo, metal); }\n"
        // (the smaller copies of the half-size images beside them: gtao_common, of which these are the same)
        "ivec2 pyr_size(int k) { return (ivec2(pc.sz.zw) + (1 << k) - 1) >> k; }\n"
        "ivec2 pyr_place(int k) {\n"
        "  return k == 0 ? ivec2(0) : ivec2(int(pc.sz.z), k == 1 ? 0 : k == 2 ? pyr_size(1).y : pyr_size(1).y + pyr_size(2).y);\n"
        "}\n";
    // ---- the indirect light's march (exec.c ssgi_apply), with the reflections' camera (ssr_common). Half size; t0 the depth,
    // t1 the G-buffer's normals, t2 gtao_pyr.frag's depths, t3 ssgi_pyr.frag's lit image; r0: reach (metres), how thick
    // things are taken to be (metres), slices, steps; r1: the noise's pattern, the widest the reach gets on screen.
    // A slice through the pixel along a screen direction holds half a circle of directions over the surface. It is cut
    // into 32 parts that each count as much for the light a matt surface takes in, one bit each (visibility bitmask: Therrien,
    // Levesque, Gilet 2023). What a step finds covers the parts between its near side and its back, `thick` farther from
    // the camera, and lights the pixel through those nothing nearer has covered. Behind a lamp post, a railing or a leg
    // the light goes on; with a horizon, as before, they shut out all that is behind them on screen.
    // out .rgb: the light coming in (x the albedo: what it reflects)
    if (!strcmp(name, "ssgi_v.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
                "const float PI = 3.14159265, HALF_PI = 1.57079633;\n"
                "float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n"
                "float facos(float x) { float r = -0.156583 * abs(x) + HALF_PI; r *= sqrt(max(1.0 - abs(x), 0.0)); return x >= 0.0 ? r : PI - r; }\n"
                "void main() {\n"
                "  o = vec4(0.0);\n"
                "  ivec2 ip = min(ivec2(gl_FragCoord.xy) * 2, ivec2(pc.sz.xy) - 1);\n"
                "  float d = texelFetch(t0, ip, 0).r, w = view_w(d);\n"
                "  if (d <= 0.0 || !(w > 0.05 && w < 300.0)) return;\n"
                "  vec2 uv = (vec2(ip) + 0.5) / pc.sz.xy;\n"
                "  vec3 ray = view_ray(to_ndc(vec2(ip) + 0.5)), P = ray * w, V = -normalize(ray), N = normal_of(texelFetch(t1, ip, 0).rgb);\n"
                "  float reach = pc.r0.x, nv = dot(N, V);\n"
                "  if (nv < 0.05) N = normalize(N + V * (0.05 - nv));\n"  // (turned away from the camera by its detail: along the edge)
                "  vec2 rUV = 0.5 * reach / (w * vec2(length(pc.a.xyz), length(pc.b.xyz)));\n"
                "  if (rUV.x * pc.sz.z < 2.0) return;\n"
                "  rUV *= min(1.0, pc.r1.y / rUV.x);\n"
                "  float n0 = ign(gl_FragCoord.xy + pc.r1.x * 5.588238), n1 = ign(gl_FragCoord.yx * 1.37 + 17.0 + pc.r1.x * 3.1);\n"
                "  int SLICES = int(pc.r0.z), STEPS = int(pc.r0.w);\n"
                "  vec3 sum = vec3(0.0);\n"
                "  float all = 0.0;\n"
                "  for (int s = 0; s < SLICES; s++) {\n"
                "    float phi = (float(s) + n0) * PI / float(SLICES);\n"
                "    vec2 dir = vec2(cos(phi), sin(phi)) * rUV;\n"
                "    vec3 D = dir.x * pc.a.xyz + dir.y * pc.prm.x * pc.b.xyz, across = normalize(D - V * dot(D, V)), axis = cross(across, V);\n"
                "    vec3 pn = N - axis * dot(N, axis);\n"
                "    float pl = max(length(pn), 1e-4), n = facos(clamp(dot(pn, V) / pl, -1.0, 1.0)) * (dot(across, pn) < 0.0 ? -1.0 : 1.0);\n"
                "    float far = length(dir * pc.sz.zw);\n"
                "    uint covered = 0u;\n"
                "    vec3 got = vec3(0.0);\n"
                "    all += pl;\n"
                "    for (int side = -1; side <= 1; side += 2) {\n"
                "      for (int j = 0; j < STEPS; j++) {\n"
                "        float t = (float(j) + fract(n1 + float(j) * 0.618034)) / float(STEPS);\n"
                "        t *= t;\n"
                "        vec2 u = uv + float(side) * (dir * t + normalize(dir) * 2.0 / pc.sz.zw);\n"
                "        if (any(lessThan(u, vec2(0.0))) || any(greaterThan(u, vec2(1.0)))) break;\n"
                "        int k = clamp(int(floor(log2(max(far * t + 2.0, 1.0)) - 2.8)), 0, 3);\n"
                "        ivec2 q = clamp(ivec2(u * pc.sz.zw) >> k, ivec2(0), pyr_size(k) - 1), at = pyr_place(k) + q;\n"
                "        float sd = texelFetch(t2, at, 0).r;\n"
                "        if (sd <= 0.0) continue;\n"  // (sky: the game's own ambient light covers it)
                "        vec2 full = vec2(min((q << k) + ((1 << k) >> 1), ivec2(pc.sz.zw) - 1)) * 2.0 + 0.5;\n"
                "        vec3 dq = view_ray(to_ndc(full)) * view_w(sd) - P;\n"
                "        float l = length(dq);\n"
                "        if (l < 1e-3 || l > reach) continue;\n"
                "        vec2 a = float(side) * vec2(facos(dot(dq / l, V)), facos(dot(normalize(dq - V * pc.r0.y), V))) - n;\n"
                "        a = 0.5 + 0.5 * sin(clamp(a, -HALF_PI, HALF_PI));\n"
                "        if (a.x > a.y) a = a.yx;\n"
                "        int b0 = int(a.x * 32.0), bn = int(a.y * 32.0 + n1) - b0;\n"  // (less than a part: now and then one)
                "        if (bn <= 0 || b0 > 31) continue;\n"
                "        uint m = (bn >= 32 ? 0xFFFFFFFFu : (1u << bn) - 1u) << b0, fresh = m & ~covered;\n"
                "        covered |= m;\n"
                "        if (fresh == 0u) continue;\n"
                "        float e = l / reach;\n"
                "        got += texelFetch(t3, at, 0).rgb * float(bitCount(fresh)) * (1.0 - e * e);\n"
                "      }\n"
                "    }\n"
                "    sum += got * pl;\n"
                "  }\n"
                "  o = vec4(sum / (32.0 * all), 1.0);\n"
                "}\n";
            size_t n = strlen(ssr_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", ssr_common, body);
        }
        return src;
    }
    // ssgi_hist.frag (half size): t0 this frame's filtered light, t1 the last frames' (its alpha: how far each point was),
    // t2 the depth. A point's place in the last picture (clip x, y, w): r0, r1, r2 x its position from the camera now, plus
    // their last numbers. Where it wasn't in view, or something else was there, the frame's own; else prm.w of that mixed in
    // ssgi_v.frag in the camera's own axes (view_common): t0 the scene depth, t1 the G-buffer's normals, t2, t3 the
    // half-size depth and lit image with their copies. m: the reach (metres), the widest it gets on screen, slices, steps;
    // n: the noise pattern, how thick things are taken to be. The angles come as sine and cosine, never as angles; both
    // sides of a slice are taken step by step: near things first
    if (!strcmp(name, "ssgi_n.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
            "void main() {\n"
            "  o = vec4(0.0);\n"
            "  ivec2 ip = min(ivec2(gl_FragCoord.xy) * 2, ivec2(pc.sz.xy) - 1);\n"
            "  float d = texelFetch(t0, ip, 0).r, w = view_w(d);\n"
            "  if (d <= 0.0 || !(w > 0.05 && w < 300.0)) return;\n"
            "  vec2 at = vec2(ip) + 0.5;\n"
            "  vec3 ray = ray_at(at), P = ray * w, V = -normalize(ray), n_ = normalize(normal_of(texelFetch(t1, ip, 0).rgb));\n"
            "  vec3 N = vec3(dot(n_, pc.x.xyz), dot(n_, pc.y.xyz), dot(n_, pc.z.xyz));\n"
            "  float reach = pc.m.x, thick = pc.n.y, nv = dot(N, V);\n"
            "  if (nv < 0.05) N = normalize(N + V * (0.05 - nv));\n"
            "  vec2 px = reach / (w * vec2(pc.x.w, pc.y.w) * pc.sz.xy) * pc.sz.zw;\n"  // (the reach in half-size texels)
            "  if (px.x < 2.0) return;\n"
            "  px *= min(1.0, pc.m.y * pc.sz.z / px.x);\n"
            "  float n0 = ign(gl_FragCoord.xy + pc.n.x * 5.588238), n1 = ign(gl_FragCoord.yx * 1.37 + 17.0 + pc.n.x * 3.1);\n"
            "  int SLICES = int(pc.m.z), STEPS = int(pc.m.w);\n"
            "  vec2 from = at / pc.sz.xy * pc.sz.zw;\n"
            "  ivec2 top = ivec2(pc.sz.zw) - 1;\n"
            "  int wide = int(pc.sz.z), h1 = pyr_size(1).y, h2 = h1 + pyr_size(2).y;\n"
            "  vec2 end = pc.sz.zw * 2.0 - 1.5;\n"
            "  float r2 = reach * reach, all = 0.0;\n"
            "  vec3 sum = vec3(0.0);\n"
            "  for (int s = 0; s < SLICES; s++) {\n"
            "    float phi = (float(s) + n0) * PI / float(SLICES);\n"
            "    vec2 dir = vec2(cos(phi), sin(phi)), go = dir * px, unit = normalize(go) * 2.0;\n"
            "    vec3 D = vec3(dir * px * vec2(pc.x.w, pc.y.w), 0.0), across = normalize(D - V * dot(D, V)), axis = cross(across, V);\n"
            "    vec3 pn = N - axis * dot(N, axis);\n"
            "    float pl = max(length(pn), 1e-4), cn = dot(pn, V) / pl, sn = dot(across, pn) / pl;\n"  // (the normal in the slice, from V)
            "    float far = length(go);\n"
            "    uint covered = 0u;\n"
            "    vec3 got = vec3(0.0);\n"
            "    all += pl;\n"
            "    for (int j = 0; j < STEPS; j++) {\n"
            "      float t = (float(j) + fract(n1 + float(j) * 0.618034)) / float(STEPS);\n"
            "      t *= t;\n"
            "      vec2 off = go * t + unit;\n"
            "      int k = clamp(int(floor(log2(max(far * t + 2.0, 1.0)) - 2.8)), 0, 3);\n"
            // (copy k's texel q stands for the full-size pixel at q * cell + mid: gtao_pyr.frag)
            "      float cell = float(2 << k), mid = k == 0 ? 0.5 : float(1 << k) + 0.5;\n"
            "      ivec2 place = k == 0 ? ivec2(0) : ivec2(wide, k == 1 ? 0 : k == 2 ? h1 : h2);\n"
            "      for (float side = -1.0; side < 2.0; side += 2.0) {\n"
            "        vec2 u = from + side * off;\n"
            "        if (any(lessThan(u, vec2(0.0))) || any(greaterThan(u, pc.sz.zw))) continue;\n"
            "        ivec2 q = min(ivec2(u), top) >> k, pos = q + place;\n"
            "        float sd = texelFetch(t2, pos, 0).r;\n"
            "        if (sd <= 0.0) continue;\n"
            "        vec3 dq = vec3(min(vec2(q) * cell + mid, end) * vec2(pc.x.w, pc.y.w) + pc.ray.xy, 1.0) * view_w(sd) - P;\n"
            "        float l2 = dot(dq, dq);\n"
            "        if (l2 < 1e-6 || l2 > r2) continue;\n"
            "        float v = dot(dq, V), vb = v - thick;\n"
            "        vec2 c = vec2(v, vb) * inversesqrt(vec2(l2, l2 - thick * (v + vb))), si = side * sqrt(max(1.0 - c * c, 0.0));\n"
            "        vec2 a = 0.5 + 0.5 * mix(si * cn - c * sn, vec2(side), lessThan(c * cn + si * sn, vec2(0.0)));\n"
            "        a = clamp(a, 0.0, 1.0);\n"
            "        int b0 = int(min(a.x, a.y) * 32.0), bn = int(max(a.x, a.y) * 32.0 + n1) - b0;\n"
            "        if (bn <= 0 || b0 > 31) continue;\n"
            "        uint m = (bn >= 32 ? 0xFFFFFFFFu : (1u << bn) - 1u) << b0, fresh = m & ~covered;\n"
            "        covered |= m;\n"
            "        if (fresh == 0u) continue;\n"
            "        got += texelFetch(t3, pos, 0).rgb * float(bitCount(fresh)) * (1.0 - l2 / r2);\n"
            "      }\n"
            "    }\n"
            "    sum += got * pl;\n"
            "  }\n"
            "  o = vec4(sum / (32.0 * all), 1.0);\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // ssgi_blur.frag and ssgi_hist.frag in one (view_common): t0 the raw light, t1 the last frames', t2 the half-size depth.
    // x, y, z: the camera's axes in the last picture's clip space (x, y, w), m.xyz: its place there; m.w: how much of this
    // frame's own light goes in; n.x: the flip, n.yz: the last picture's size (another one with Dynamic resolution)
    if (!strcmp(name, "ssgi_fin.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy), last = ivec2(pc.sz.zw) - 1;\n"
            "  float d = texelFetch(t2, ip, 0).r, w = view_w(d);\n"
            "  o = vec4(0.0);\n"
            "  vec3 ray = ray_at(vec2(ip) * 2.0 + 0.5);\n"
            "  float far = length(ray), lim = -far / (0.03 * w * far + 0.01), n = 0.0;\n"
            "  vec3 now = vec3(0.0);\n"
            "  for (int y = -2; y <= 2; y++) for (int x = -2; x <= 2; x++) {\n"
            "    ivec2 q = clamp(ip + ivec2(x, y), ivec2(0), last);\n"
            "    float a = exp(abs(view_w(texelFetch(t2, q, 0).r) - w) * lim) / (1.0 + float(x * x + y * y) * 0.25);\n"
            "    now += texelFetch(t0, q, 0).rgb * a;\n"
            "    n += a;\n"
            "  }\n"
            "  now /= n;\n"
            "  if (!all(lessThan(abs(now), vec3(6e4)))) now = vec3(0.0);\n"
            "  o = vec4(now, d <= 0.0 ? 0.0 : w);\n"
            "  if (d <= 0.0 || pc.m.w >= 1.0) return;\n"
            // (where this point was, and the four texels around it that saw the same spot)
            "  vec3 c = (ray.x * pc.x.xyz + ray.y * pc.y.xyz + pc.z.xyz) * w + pc.m.xyz;\n"
            "  if (c.z <= 0.0) return;\n"
            "  vec2 h = (c.xy / c.z * vec2(1.0, pc.n.x) * 0.5 + 0.5) * pc.n.yz;\n"
            "  if (any(lessThan(h, vec2(0.0))) || any(greaterThanEqual(h, pc.n.yz))) return;\n"
            "  h = (h - 0.5) * 0.5;\n"
            "  last = (ivec2(pc.n.yz) + 1) / 2 - 1;\n"
            "  vec2 b = floor(h), f = h - b;\n"
            "  vec3 old = vec3(0.0);\n"
            "  n = 0.0;\n"
            "  for (int i = 0; i < 4; i++) {\n"
            "    ivec2 o2 = ivec2(i & 1, i >> 1), at = ivec2(b) + o2;\n"
            "    if (any(lessThan(at, ivec2(0))) || any(greaterThan(at, last))) continue;\n"
            "    vec4 v = texelFetch(t1, at, 0);\n"
            "    float k = (o2.x == 1 ? f.x : 1.0 - f.x) * (o2.y == 1 ? f.y : 1.0 - f.y) * step(abs(v.a - c.z), 0.04 * c.z + 0.02);\n"
            "    old += k * v.rgb; n += k;\n"
            "  }\n"
            "  if (n > 0.05) o.rgb = mix(old / n, now, mix(1.0, pc.m.w, min(n * 2.0, 1.0)));\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    // ssgi_apply.frag so: t0 the light, t1 the scene depth, t2 the G-buffer's albedo, t3 the half-size depth; m.x the strength
    if (!strcmp(name, "ssgi_vapply.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        static const char body[] =
            "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
            "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
            "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
            "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
            "void main() {\n"
            "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
            "  float w = view_w(texelFetch(t1, ip, 0).r), far = length(ray_at(gl_FragCoord.xy)), lim = -far / (0.02 * w * far + 0.02);\n"
            "  vec2 hp = (gl_FragCoord.xy - 0.5) * 0.5, b = clamp(floor(hp), vec2(0.0), pc.sz.zw - 2.0), f = min(hp - b, 1.0);\n"
            "  vec4 td = textureGather(t3, (b + 1.0) / vec2(textureSize(t3, 0)), 0);\n"  // (x: below left, y: below right, z: right, w: this one)
            "  vec4 k = (vec4(1.0 - f.x, f.x, f.x, 1.0 - f.x) * vec4(f.y, f.y, 1.0 - f.y, 1.0 - f.y) + 1e-3) * exp(abs(1.0 / (td * pc.ray.z + pc.ray.w) - w) * lim);\n"
            "  float n = dot(k, vec4(1.0));\n"
            "  if (n <= 1e-5) k = vec4(0.0, 0.0, 0.0, 1.0), n = 1.0, b = vec2(ip >> 1);\n"
            "  k /= n;\n"
            "  ivec2 q = ivec2(b), r = min(q + 1, ivec2(pc.sz.zw) - 1);\n"  // (never past the part drawn: nothing was ever written there)
            "  vec3 gi = texelFetch(t0, ivec2(q.x, r.y), 0).rgb * k.x + texelFetch(t0, r, 0).rgb * k.y + texelFetch(t0, ivec2(r.x, q.y), 0).rgb * k.z + texelFetch(t0, q, 0).rgb * k.w;\n"
            "  o = vec4(texelFetch(t2, ip, 0).rgb * gi * pc.m.x, 1.0);\n"
            "}\n";
        return src ? src : (src = view_shader(body));
    }
    if (!strcmp(name, "ssgi_hist.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "void main() {\n"
                "  ivec2 hp = ivec2(gl_FragCoord.xy), ip = min(hp * 2, ivec2(pc.sz.xy) - 1), last = (ivec2(pc.prm.yz) + 1) / 2 - 1;\n"
                "  float d = texelFetch(t2, ip, 0).r, w = view_w(d);\n"
                "  vec3 now = texelFetch(t0, hp, 0).rgb;\n"
                "  if (!all(lessThan(abs(now), vec3(6e4)))) now = vec3(0.0);\n"  // (NaN, infinity: it would stay in the history and spread)
                "  o = vec4(now, d <= 0.0 ? 0.0 : w);\n"
                "  if (d <= 0.0 || pc.prm.w >= 1.0) return;\n"
                "  vec3 P = view_ray(to_ndc(vec2(ip) + 0.5)) * w;\n"
                "  vec3 c = P.x * pc.r0.xyz + P.y * pc.r1.xyz + P.z * pc.r2.xyz + vec3(pc.r0.w, pc.r1.w, pc.r2.w);\n"
                "  if (c.z <= 0.0) return;\n"
                "  vec2 q = (c.xy / c.z * vec2(1.0, pc.prm.x) * 0.5 + 0.5) * pc.prm.yz;\n"  // (full-size pixels there, of the last size)
                "  if (any(lessThan(q, vec2(0.0))) || any(greaterThanEqual(q, pc.prm.yz))) return;\n"
                "  vec2 h = (q - 0.5) * 0.5, b = floor(h), f = h - b;\n"  // (a half-size texel stands at its first pixel's centre)
                "  vec3 old = vec3(0.0);\n"
                "  float n = 0.0;\n"
                "  for (int i = 0; i < 4; i++) {\n"
                "    ivec2 o2 = ivec2(i & 1, i >> 1), at = ivec2(b) + o2;\n"
                "    if (any(lessThan(at, ivec2(0))) || any(greaterThan(at, last))) continue;\n"
                "    vec4 v = texelFetch(t1, at, 0);\n"
                "    float k = (o2.x == 1 ? f.x : 1.0 - f.x) * (o2.y == 1 ? f.y : 1.0 - f.y) * step(abs(v.a - c.z), 0.04 * c.z + 0.02);\n"
                "    if (k > 0.0) old += k * v.rgb, n += k;\n"
                "  }\n"
                "  if (n > 0.05) o.rgb = mix(old / n, now, mix(1.0, pc.prm.w, min(n * 2.0, 1.0)));\n"
                "}\n";
            size_t n = strlen(ssr_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", ssr_common, body);
        }
        return src;
    }
    // ---- the start of the bloom, steady (exec.c bloom_pending), in four passes. Only what is small in it is averaged with
    // the last frames': narrower than 3 pixels, what is left of a pixel above the best lit of the nine 3x3 blocks it is in,
    // each as bright as its darkest pixel. All larger lights stay in the picture as they were drawn, whatever blinks around
    // them. 0: the average of the small, and in its alpha that of all light: now's, from where it would be without the
    // jitter, goes into old's, from where the camera had the same place a frame ago. 1: how sure it is that a small light
    // there blinks with the jitter: up each time the light comes back, down again within 27 frames; the sign says whether
    // it was there last. What is switched on or passes by comes once, a light the jitter hits and misses every few frames.
    // 2: the picture with the average in place of what is small, only where it is sure, and only by as much as all the
    // light there differs from its average, so that a light which stays the same does. 3: that over the game's image.
    if (!strcmp(name, "bloom_steady.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D now;\n"  // (3: what pass 2 made)
               "layout(set = 0, binding = 1) uniform sampler2D old;\n"  // (2: what pass 0 made)
               "layout(set = 0, binding = 2) uniform sampler2D dep;\n"
               "layout(set = 0, binding = 3) uniform sampler2D blinks;\n"  // (2: what pass 1 made)
               "layout(push_constant) uniform P { mat4 to_prev; vec4 n; vec4 k; } p;\n"  // (n: its size, the jitter; k: how much of now, the depth's size, the pass)
               "layout(location = 0) out vec4 o;\n"
               "vec3 at(sampler2D s, vec2 q) { return textureLod(s, clamp(q, vec2(0.5), p.n.xy - 0.5) / vec2(textureSize(s, 0)), 0.0).rgb; }\n"
               "vec4 px(sampler2D s, vec2 q, vec2 n) { return texelFetch(s, ivec2(clamp(q, vec2(0.0), n - 1.0)), 0); }\n"
               "float lum(vec3 c) { float l = dot(c, vec3(0.3, 0.5, 0.2)); return l > 0.0 && l < 65504.0 ? l : 0.0; }\n"
               "float v[25];\n"  // (5x5 pixels' light)
               // (what is small at q)
               "vec3 small(vec2 q) {\n"
               "  for (int i = 0; i < 25; i++) v[i] = lum(at(now, q + vec2(i % 5 - 2, i / 5 - 2)));\n"
               "  float rest = 0.0;\n"
               "  for (int i = 0; i < 9; i++) {\n"
               "    float least = v[12];\n"
               "    for (int j = 0; j < 9; j++) least = min(least, v[(i / 3 + j / 3) * 5 + i % 3 + j % 3]);\n"
               "    rest = max(rest, least);\n"
               "  }\n"
               "  return v[12] > 0.0 ? at(now, q) * (1.0 - rest / v[12]) : vec3(0.0);\n"
               "}\n"
               // (all light there, less towards the edge, without what lies behind it: the darkest pair of pixels opposite each other)
               "const float part[5] = float[5](1.0, 4.0, 6.0, 4.0, 1.0);\n"
               "float share(int i) { return part[i % 5] * part[i / 5] / 256.0; }\n"
               "float all_there() {\n"
               "  float sum = 0.0, low = 65504.0;\n"
               "  for (int i = 0; i < 25; i++) sum += share(i) * v[i];\n"
               "  for (int i = 0; i < 12; i++) if (i < 5 || i % 5 == 0 || i % 5 == 4) low = min(low, 0.5 * (v[i] + v[24 - i]));\n"
               "  return sum - low;\n"
               "}\n"
               "void main() {\n"
               "  vec2 here = gl_FragCoord.xy, uv = here / p.n.xy;\n"
               "  o = vec4(px(now, here, p.n.xy).rgb, 1.0);\n"
               "  if (p.k.w > 2.5) return;\n"
               "  float sure = 0.0, d = 1e-7;\n"
               "  if (p.k.w > 1.5) {\n"
               "    for (int i = 0; i < 49; i++) sure = max(sure, abs(px(blinks, here + vec2(i % 7 - 3, i / 7 - 3), p.n.xy).r));\n"
               "    if (sure < 0.5) return;\n"
               "    vec3 s = small(here);\n"
               "    vec4 h = px(old, here, p.n.xy);\n"
               "    float more = h.a - v[12], most = max(lum(more > 0.0 ? h.rgb : s), 1e-6);\n"
               "    o.rgb += (more > 0.0 ? h.rgb : s) * clamp(more / most, -1.0, 1.0) * smoothstep(0.5, 1.0, sure);\n"
               "    return;\n"
               "  }\n"
               "  vec3 s = small(here + p.n.zw * p.n.xy);\n"
               "  o = p.k.w < 0.5 ? vec4(s, v[12]) : vec4(0.0);\n"
               // (the nearest of four of the 4x4 pixels it is made of)
               "  for (int i = 0; i < 4; i++) d = max(d, px(dep, (uv + p.n.zw) * p.k.yz + vec2(i % 2, i / 2) * 2.0 - 1.0, p.k.yz).r);\n"
               "  vec4 c = p.to_prev * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
               "  vec2 was = vec2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) * p.n.xy;\n"
               "  if (p.k.x >= 1.0 || !(c.w > 0.0) || any(lessThan(was, vec2(0.0))) || any(greaterThan(was, p.n.xy))) return;\n"
               "  if (p.k.w < 0.5) {\n"
               "    vec4 h = textureLod(old, clamp(was, vec2(0.5), p.n.xy - 0.5) / vec2(textureSize(old, 0)), 0.0);\n"
               "    if (all(lessThanEqual(abs(h), vec4(65504.0)))) o = mix(h, o, p.k.x);\n"
               "    return;\n"
               "  }\n"
               // (from one pixel, or it would spread and fade with each frame the camera turns; which one goes with the jitter, so
               // that over the frames it moves as far as the camera did)
               "  float last = px(blinks, was - 0.5 + fract(p.n.zw * p.k.yz + 0.06), p.n.xy).r;\n"
               "  if (!(abs(last) <= 1.0)) last = 0.0;\n"
               "  float side = last < 0.0 ? -1.0 : 1.0;\n"
               // (there or gone: all the light around it beside the average's. Not the one pixel, a light moves from one to the next
               // while the camera turns, and not only what is small: a light that is always there may count as that in one frame and
               // not in the next. The difference has to show beside the small lights and beside all of it)
               "  float a = lum(s), more = all_there(), sum = 0.0, most = 0.0, whole = 0.0;\n"
               "  for (int i = 0; i < 25; i++) {\n"
               "    vec4 h = px(old, was + vec2(i % 5 - 2, i / 5 - 2), p.n.xy);\n"
               "    float l = lum(h.rgb);\n"
               "    most = max(most, max(v[i], h.a)), sum += share(i) * l, whole += share(i) * h.a, v[i] = h.a;\n"
               "    if (i == 12) a = max(a, l);\n"
               "  }\n"
               "  more -= all_there();\n"
               "  if (a > 0.2 * most + 0.002 && abs(more) > 0.05 * sum + 0.02 * whole) side = more > 0.0 ? 1.0 : -1.0;\n"
               "  sure = side > 0.0 && last < 0.0 ? min(abs(last) + 0.4, 1.0) : max(abs(last) - 0.015, 0.001);\n"
               "  o = vec4(side * sure);\n"
               "}\n";
    }
    // ---- soft shadows (exec.c sun_blur_pending): t0 the sun shadow mask, t1 the depth, as large or twice as large; sz the
    // part drawn, gap 1 then 2. The mean of 3x3 pixels as far away as this one (the depth is about 1 / the distance)
    if (!strcmp(name, "sun_blur.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec2 sz; float gap; } pc;\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy), last = ivec2(pc.sz) - 1, k = max(textureSize(t1, 0) / textureSize(t0, 0), ivec2(1));\n"
               "  float v = texelFetch(t0, ip, 0).r, d = texelFetch(t1, ip * k, 0).r, sum = v, n = 1.0;\n"
               "  for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++) {\n"
               "    if (x == 0 && y == 0) continue;\n"
               "    ivec2 q = clamp(ip + ivec2(x, y) * int(pc.gap), ivec2(0), last);\n"
               "    float a = exp(-abs(texelFetch(t1, q * k, 0).r - d) / (0.03 * d + 1e-7)) * (x == 0 || y == 0 ? 0.8 : 0.6);\n"
               "    sum += a * texelFetch(t0, q, 0).r; n += a;\n"
               "  }\n"
               "  o = vec4(sum / n);\n"
               "}\n";
    }
    // ---- contact shadows (exec.c contact_before_lighting: the push constants). t0 the scene depth, t1 the G-buffer's
    // normals, t2 the game's half-size sun shadow mask; out .r = how much of the sun gets past what is near (1: all).
    // The ray is straight in clip space, so nothing goes through the world: a pixel's clip position is its ndc x its w
    // (1 / w is linear in the depth, whichever way that runs), and each metre towards the sun adds the same vector to it.
    if (!strcmp(name, "contact.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 r0, r1, r2, dir, sun, sz, prm; float noise, own; } pc;\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
               "layout(set = 0, binding = 5) uniform usampler2D t5;\n"  // (the scene depth's stencil: a nearest sampler)
               "layout(location = 0) out vec4 o;\n"
               "float view_w(ivec2 p) { return 1.0 / (texelFetch(t0, p, 0).r * pc.r0.w + pc.r1.w); }\n"
               "float march(ivec2 ip, float w) {\n"
               "  if (!(w > 0.0 && w < 150.0)) return 0.0;\n"  // (sky, far: a ray shorter than a few pixels)
               // the normal, as gtao.frag decodes it. Turned from the sun: none of its light there to take
               "  uvec3 g = uvec3(texelFetch(t1, ip, 0).rgb * 255.0 + 0.5);\n"
               "  vec2 e = vec2(float(g.r * 16u + (g.g >> 4)), float((g.g & 15u) * 256u + g.b)) / 4095.0 * 2.0 - 1.0;\n"
               "  vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));\n"
               "  if (n.z < 0.0) n.xy = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);\n"
               "  n = normalize(n);\n"
               "  float nl = dot(n, pc.sun.xyz);\n"
               "  if (nl <= 0.0) return 0.0;\n"
               // in the game's own shadow already: the lower of the two counts, no ray needed
               "  vec4 s = textureGather(t2, (gl_FragCoord.xy / pc.sz.xy) * pc.sz.zw / vec2(textureSize(t2, 0)), 0);\n"
               "  if (max(max(s.x, s.y), max(s.z, s.w)) < 0.02) return 0.0;\n"
               "  vec2 ndc = (gl_FragCoord.xy / pc.sz.xy * 2.0 - 1.0) * vec2(1.0, pc.sun.w);\n"
               "  vec2 half_px = 0.5 * pc.sz.xy * vec2(1.0, pc.sun.w);\n"  // (ndc -> pixels)
               // the start, off the surface by a pixel or so along its normal: past what the depth's texels can't tell apart
               "  float px = w / pc.prm.w;\n"  // (a pixel's size there, metres)
               "  vec3 c = vec3(ndc * w, w) + (n.x * pc.r0.xyz + n.y * pc.r1.xyz + n.z * pc.r2.xyz) * px * 1.5;\n"
               "  float len = pc.dir.w;\n"
               // people and Pokemon (stencil 0x30-0x3F): only what is this near. The ray knows no more of a head than its
               // front: what a jaw or a lock of hair hides from it came out as streaks and patches on necks and faces
               "  if ((texelFetch(t5, ip, 0).r & 0xF0u) == 0x30u) len = min(len, pc.own);\n"
               "  if (len <= 0.0) return 0.0;\n"
               "  if (pc.dir.z < 0.0) len = min(len, -0.5 * c.z / pc.dir.z);\n"  // (never past the camera)
               "  vec3 c1 = c + pc.dir.xyz * len;\n"
               "  float reach = length((c1.xy / c1.z - ndc) * half_px);\n"  // (the ray in pixels)
               // close up it would cross half the screen in a few steps: no more than prm.x pixels of it
               "  len *= min(1.0, pc.prm.x / max(reach, 1e-3));\n"
               "  reach = min(reach, pc.prm.x);\n"
               "  float fade = smoothstep(1.5, 4.0, reach) * smoothstep(0.0, 0.2, nl);\n"
               "  if (fade <= 0.0) return 0.0;\n"
               "  int steps = clamp(int(reach + 0.5), 3, int(pc.prm.y));\n"
               // a step is up to a few pixels: each pixel starts at its own part of one (interleaved gradient noise, Jimenez
               // 2014: any 3x3 pixels have its values evenly spread, contact_blur.frag's mean). Under DLSS / FSR another
               // pattern each frame. (Four starts by the pixel's place in a 2x2 block, and the block's mean, went with the
               // pixels, not with the scene: at 4K from 1080p the shadows' edges were combs, never averaged out.)
               "  float j = fract(52.9829189 * fract(dot(gl_FragCoord.xy + pc.noise * 5.588238, vec2(0.06711056, 0.00583715))));\n"
               "  float bias = px * 0.5 + w * 0.0005, per = 1.0 / bias, thin = 2.5 / pc.r2.w;\n"
               // the ray in pixels times w: a step's pixel is one division away
               "  vec2 to = vec2(0.5, 0.5 * pc.sun.w) * pc.sz.xy;\n"
               "  vec3 a = vec3(c.xy * to + 0.5 * pc.sz.xy * c.z, c.z), d = pc.dir.xyz * len;\n"
               "  d = vec3(d.xy * to + 0.5 * pc.sz.xy * d.z, d.z);\n"
               // How much of the ray is behind something, prm.z metres of it for a full shadow: a blade of grass takes a part of
               // the light, a shoe all of it. (The first thing hit as a full shadow made lawns black and speckled.) Behind it,
               // but by no more than what is likely the thickness of what drew it - a person far in front of a wall doesn't
               // shade it -, soft at both limits, and the far end counting less: k, three smoothsteps in one
               "  float shade = 0.0, each = len / (float(steps) * pc.prm.z), dt = 1.0 / float(steps);\n"
               "  for (int i = 0; i < steps && shade < 1.0; i++) {\n"
               "    float t = (float(i) + j) * dt;\n"
               "    vec3 p = a + d * t;\n"
               "    vec2 q = p.xy / p.z;\n"
               "    if (any(lessThan(q, vec2(0.0))) || any(greaterThanEqual(q, pc.sz.xy))) continue;\n"
               "    float behind = p.z - view_w(ivec2(q)), x = behind * per - 1.0;\n"
               "    if (x <= 0.0) continue;\n"
               "    vec3 k = clamp(vec3(x, behind * thin - 1.5, (t - 0.4) / 0.6), 0.0, 1.0);\n"
               "    k = k * k * (3.0 - 2.0 * k);\n"
               "    shade += each * k.x * (1.0 - k.y) * (1.0 - k.z);\n"
               "  }\n"
               "  return fade * min(shade, 1.0);\n"
               "}\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  o = vec4(1.0 - march(ip, view_w(ip)));\n"
               "}\n";
    }
    // ---- the contact shadows' noise taken out (exec.c contact_before_lighting; the same push constants): t0 contact.frag's
    // picture, t1 the scene depth. The mean of the 3x3 pixels around, the nearer ones counting more (each is in one to four
    // of the four gathers), of those about as far away. Most of a picture has none: one look and out
    if (!strcmp(name, "contact_blur.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 r0, r1, r2, dir, sun, sz, prm; float noise; } pc;\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec2 at(float x, float y) { return clamp(gl_FragCoord.xy + vec2(x, y), vec2(1.0), pc.sz.xy - 1.0) / vec2(textureSize(t0, 0)); }\n"
               "void main() {\n"
               "  vec2 p[4] = vec2[](at(-0.5, -0.5), at(0.5, -0.5), at(-0.5, 0.5), at(0.5, 0.5));\n"
               "  vec4 v[4], lo = vec4(1.0);\n"
               "  for (int i = 0; i < 4; i++) { v[i] = textureGather(t0, p[i], 0); lo = min(lo, v[i]); }\n"
               "  o = vec4(1.0);\n"
               "  if (min(min(lo.x, lo.y), min(lo.z, lo.w)) > 0.998) return;\n"
               "  float w = 1.0 / (texelFetch(t1, ivec2(gl_FragCoord.xy), 0).r * pc.r0.w + pc.r1.w), sum = 0.0, n = 0.0;\n"
               "  for (int i = 0; i < 4; i++) {\n"
               "    vec4 same = step(abs(1.0 / (textureGather(t1, p[i], 0) * pc.r0.w + pc.r1.w) - w), vec4(0.01 * w + 0.01));\n"
               "    sum += dot(same, v[i]); n += dot(same, vec4(1.0));\n"
               "  }\n"
               "  o = vec4(n > 0.0 ? sum / n : texelFetch(t0, ivec2(gl_FragCoord.xy), 0).r);\n"
               "}\n";
    }
    // ---- water reflections (exec.c water_apply), with GTAO's camera (gtao_common; sz.zw = the picture's size, sz.xy the fraction of t4 / t5 it takes):
    // t0 = the depth now (the water's surface in it), t1 = the depth before the water, t2 = the lit image before it,
    // t3 = where the ray leaves the picture: the game's own water sky (prm.y bit 32), else the lighting's reflection cube.
    // Where the water drew (its depth in front of the one before), the mirror ray from its surface is marched in the
    // world and projected into the picture (the camera's view-projection: the inverse of the depth -> world matrix)
    // until it passes behind the scene without the water: that colour is what the water reflects, blended over it with
    // Schlick's Fresnel (a little straight down, most at grazing angles) times prm.x, the strength. Rays that leave the
    // picture fade out at its edges; past the scene, the sky where it is on screen. prj.z 1: the reflection alone.
    // water_ssr2.frag (exec.c blend kind 6, dual-source: colour = o + dst x o1) also does what prm.y's bits ask: 1 the
    // depth (the light through the water fades per channel with the path to the floor - the depth before the water -,
    // red first, times prj.x; the water's own colour, lit by the cube's sky, fills in), 4 the vivid look.
    // The game's own ripples are light off the surface: they stay as bright as it drew them (t6 = the lit image with its
    // water, t7 = the water around each point: water_body.frag). Dimmed with the light from below, and under the
    // reflection, they all but vanished, most of all at night.
    if (!strcmp(name, "water_ssr.frag") || !strcmp(name, "water_ssr2.frag")) {
        *stage = STAGE_FRAGMENT;
        bool dual = name[9] == '2';
        static char *srcs[2];
        char **src = &srcs[dual];
        if (!*src) {
            static const char body[] =
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(set = 0, binding = 3) uniform samplerCube t3;\n"
                "layout(set = 0, binding = 4) uniform sampler2D t4;\n"
                "layout(set = 0, binding = 5) uniform sampler2D t5;\n"
                "layout(set = 0, binding = 6) uniform sampler2D t6;\n"
                "layout(set = 0, binding = 7) uniform sampler2D t7;\n"
                // (the mirror's depth and SSPR's distance, nearest: filtered, a silhouette mixes a real value with the cleared 0)
                "vec4 fetch_at(sampler2D t, vec2 uv) {\n"
                "  vec2 s = vec2(textureSize(t, 0)) * pc.sz.xy;\n"
                "  return texelFetch(t, clamp(ivec2(uv * s), ivec2(0), ivec2(s + 0.5) - 1), 0);\n"
                "}\n"
                // (a filtered read at a uv of the picture, from the part of the image that holds it - n texels -, its
                // edge texels the last)
                "vec2 in_part(sampler2D t, vec2 uv, vec2 n) { return clamp(uv * n, vec2(0.5), n - 0.5) / vec2(textureSize(t, 0)); }\n"
                "vec2 lit_uv(vec2 uv) { return in_part(t2, uv, pc.sz.zw); }\n"
                "vec2 mir_uv(vec2 uv) { return in_part(t4, uv, vec2(textureSize(t4, 0)) * pc.sz.xy); }\n"
                "vec2 to_uv(mat4 vp, vec3 w, out float dz) {\n"
                "  vec4 c = vp * vec4(w, 1.0);\n"
                "  dz = c.z / c.w;\n"
                "  return vec2(c.x / c.w * 0.5 + 0.5, c.y / c.w * pc.prm.z * 0.5 + 0.5);\n"
                "}\n"
                // the ripples' slope (d height / dx, dz): two layers of three waves each, drifting in opposite
                // directions at different speeds and sizes, so the pattern doesn't visibly repeat
                "vec2 ripple_slope(vec2 p, float t) {\n"
                "  vec2 s = vec2(0.0);\n"
                "  const vec2 d[6] = vec2[](vec2(0.96, 0.28), vec2(0.73, 0.68), vec2(0.99, -0.13),\n"
                "                           vec2(-0.35, -0.94), vec2(-0.80, -0.60), vec2(0.10, -0.99));\n"
                "  const float f[6] = float[](5.3, 7.9, 11.4, 6.7, 9.6, 13.8), v[6] = float[](2.1, 2.6, 3.3, -1.7, -2.2, -2.9);\n"
                "  for (int i = 0; i < 6; i++) s += d[i] * cos(dot(p, d[i]) * f[i] + t * v[i]) * pow(f[i], -0.2);\n"
                "  return s;\n"
                "}\n"
                // (the game's own sky, prm.y bit 32: its turn in prj.y's lower half, its light in cam.w. exec.c water_sky_find)
                "vec3 game_sky(vec3 d) {\n"
                "  float w = (unpackUnorm2x16(floatBitsToUint(pc.prj.y)).x - 0.5) * 6.2831853, c = cos(w), s = sin(w);\n"
                "  uint u = floatBitsToUint(pc.cam.w);\n"
                "  vec3 t = vec3(u & 1023u, u >> 10 & 1023u, u >> 20 & 1023u) / 1023.0;\n"
                "  return textureLod(t3, vec3(c * d.x + s * d.z, d.y, s * d.x - c * d.z), 0.0).rgb * t * t * 8.0;\n"
                "}\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy / pc.sz.zw;\n"
                "  float dn = depth_at(t0, uv), db = depth_at(t1, uv);\n"
                "  if (!(dn > db + 1e-7)) discard;\n"  // (no water here: reversed depth, the nearer the larger)
                "  mat4 vp = inverse(mat4(pc.m0, pc.m1, pc.m2, pc.m3));\n"
                "  vec3 P = wpos(uv, dn);\n"
                // (window panes are drawn just like water, and being upright they'd be all mirror to the straight-up normal
                // below: only what is level gets a reflection - within about 11 degrees, as Z-A's water is: a car's
                // windshield, laid back 25-40 degrees, passed the old 45 and mirrored the street, #333. Each axis takes its
                // nearer neighbour, so an edge doesn't tilt it)
                "  vec2 px = 1.0 / pc.sz.zw, ex = vec2(px.x, 0.0), ey = vec2(0.0, px.y);\n"
                "  vec3 Xa = P - wpos(uv - ex, depth_at(t0, uv - ex)), Xb = wpos(uv + ex, depth_at(t0, uv + ex)) - P;\n"
                "  vec3 Ya = P - wpos(uv - ey, depth_at(t0, uv - ey)), Yb = wpos(uv + ey, depth_at(t0, uv + ey)) - P;\n"
                // (at the picture's edge the one inside it: its last row had no reflections)
                "  bvec2 lo = lessThan(uv, px), hi = greaterThan(uv, 1.0 - px);\n"
                "  vec3 Ng = cross(hi.x || !lo.x && length(Xa) < length(Xb) ? Xa : Xb, hi.y || !lo.y && length(Ya) < length(Yb) ? Ya : Yb);\n"
                "  if (abs(Ng.y) < 0.98 * length(Ng)) discard;\n"
                "  vec3 V = normalize(pc.cam.xyz - P);\n"
                // (Z-A's water is level: straight up - the depth's own slope left thin lines at its triangles' seams -
                // tilted by gentle moving ripples, prm.w the time)
                "  float tm = pc.prm.w;\n"
                "  vec2 rs = ripple_slope(P.xz, tm);\n"
                "  vec3 N = normalize(vec3(-rs.x * 0.006, 1.0, -rs.y * 0.006));\n"
                "  vec3 R = reflect(-V, N);\n"
                "  float F = 0.05 + 0.95 * pow(1.0 - clamp(dot(N, V), 0.0, 1.0), 5.0);\n"
                "  float t = 0.1, found = 0.0, dz;\n"
                "  vec2 hit = uv, occ_q = uv;\n"
                "  float n_after = 0.0, n_hidden = 0.0, run = 0.0;\n"  // (steps since it first went behind something; of them, hidden)
                // the mirror image (prm.y bit 8; prj.w its plane - water at another level goes on below): a point of the
                // plane shows at its own uv there. The ripples: the ray's point at the distance the mirror shows, mirrored
                // and projected with the normal camera. Nothing drawn there: the screen's search, as without the mirror
                "  bool mir = false;\n"
                "  float mfade = 1.0;\n"
                "  vec3 mcol = vec3(0.0);\n"
                "  int fl0 = int(pc.prm.y + 0.5);\n"
                "  if ((fl0 & 24) != 0 && abs(P.y - pc.prj.w) < 0.15) {\n"
                "    float dist = -1.0;\n"  // (8: t5 the mirror's depth; 16, SSPR: t4's alpha the distance from the camera)
                "    if ((fl0 & 8) != 0) { float dm = fetch_at(t5, uv).r; if (dm > 0.0) dist = length(wpos(uv, dm) - P); }\n"
                "    else { float L = fetch_at(t4, uv).a; if (L > 0.0) dist = max(L - length(P - pc.cam.xyz), 0.0); }\n"
                "    if (dist >= 0.0) {\n"
                "      vec3 T = P + R * min(dist, 200.0);\n"
                "      T.y = 2.0 * pc.prj.w - T.y;\n"
                "      vec2 q = clamp(to_uv(vp, T, dz), vec2(0.0), vec2(1.0));\n"
                // (SSPR's holes: all four texels filled, or the search - a filtered read would darken towards them)
                "      if ((fl0 & 8) != 0 ? fetch_at(t5, q).r > 0.0 : all(greaterThan(textureGather(t4, mir_uv(q), 3), vec4(0.0)))) {\n"
                "        mir = true;\n"
                "        mcol = textureLod(t4, mir_uv(q), 0.0).rgb;\n"
                // (SSPR mirrors what the picture shows: at its top and bottom it fades out, over a 30th of it. Not at its sides: a level mirror keeps the column)
                "        if ((fl0 & 16) != 0) { float h = to_uv(vp, P + R * min(dist, 200.0), dz).y; mfade = clamp(min(h, 1.0 - h) * 30.0, 0.0, 1.0); }\n"
                "      }\n"
                "    }\n"
                "  }\n"
                "  for (int i = 0; i < 48 && !mir; i++) {\n"
                "    vec3 Q = P + R * t;\n"
                "    vec2 q = to_uv(vp, Q, dz);\n"
                "    if (any(lessThan(q, vec2(0.0))) || any(greaterThan(q, vec2(1.0))) || dz <= 0.0) break;\n"
                "    float ds = depth_at(t1, q);\n"
                "    if (n_after > 0.0 || ds > dz) n_after += 1.0;\n"
                "    if (ds > dz) {\n"  // (the scene is in front of the ray here: it passed behind something)
                "      vec3 S = wpos(q, ds);\n"
                "      if (length(S - Q) < t * 0.2 + 0.25) { found = 1.0; hit = q; break; }\n"
                "      float ls = length(S - pc.cam.xyz), lq = length(Q - pc.cam.xyz);\n"
                // (close behind it, the ray went into a wall: that ends it)
                "      if (ls > 0.8 * lq) { if (n_hidden == 0.0) occ_q = q; n_hidden += 1.0; break; }\n"
                // (something thin - the player, a lamp post - only hides the ray on screen: a metre to either side the
                // ray isn't behind anything, so on past it, and it doesn't count as hidden. Otherwise a broad surface; only
                // a little in front of the ray, step after step, it is a thick one - the face of a bridge over the ray
                // inside its arch - and blocks it: coming out above it, the ray would pick up the lit buildings behind
                // the bridge on screen)
                "      vec3 side = normalize(cross(S - pc.cam.xyz, vec3(0.0, 1.0, 0.0)));\n"
                "      float dzs;\n"
                "      vec2 qa = to_uv(vp, S + side, dzs), qb = to_uv(vp, S - side, dzs);\n"
                "      if (depth_at(t1, qa) <= dz || depth_at(t1, qb) <= dz) run = 0.0;\n"
                "      else {\n"
                "        if (n_hidden == 0.0) occ_q = q;\n"
                "        n_hidden += 1.0;\n"
                "        run = ls > 0.5 * lq ? run + 1.0 : 0.0;\n"
                "        if (run >= 2.0) { n_hidden = n_after; break; }\n"
                "      }\n"
                "    } else run = 0.0;\n"
                "    t *= 1.13;\n"
                "  }\n"
                // (a ray that stayed hidden to its end went under something the camera can't see - a bridge's arch,
                // an awning: what it mirrors is that, in shade, not the cube, which was captured out in the open and
                // at night shows the city's lights there. Mostly hidden: the occluder's colour, darkened)
                "  float hidden = found == 0.0 && n_after > 0.0 ? smoothstep(0.5, 0.9, n_hidden / n_after) : 0.0;\n"
                "  if (found == 0.0 && hidden < 0.5 && !mir) {\n"  // (nothing hit: the sky, where the far end of the ray is on screen and is sky)
                "    vec2 q = to_uv(vp, P + R * 5000.0, dz);\n"
                "    if (all(greaterThanEqual(q, vec2(0.0))) && all(lessThanEqual(q, vec2(1.0))) && depth_at(t1, q) <= 0.0) { found = 1.0; hit = q; }\n"
                "  }\n"
                "  vec2 e = min(hit, 1.0 - hit);\n"
                "  float edge = found * clamp(min(e.x, e.y) * 12.0, 0.0, 1.0);\n"
                // (off the picture: the game's reflection cube. Its probe sits elsewhere: sharp, the water mirrored buildings
                // that aren't there, so only its 4 x 4 faces - light from about there. At night the lamps around it are
                // bright spots that would show up where there is no lamp: capped at 3x its face's mean)
                "  vec3 env = textureLod(t3, R, max(float(textureQueryLevels(t3)) - 3.0, 0.0)).rgb, avg = textureLod(t3, R, 16.0).rgb;\n"
                "  float k = 1.0;\n"
                "  if ((fl0 & 32) != 0) {\n"  // (weak ones fade out, as the game's do: its shader's 0.8 - looking down, the floor stays clear)
                "    env = game_sky(R);\n"
                "    float g = unpackUnorm2x16(floatBitsToUint(pc.prj.y)).y * (65535.0 / 4000.0);\n"  // (its light's root)
                "    k = clamp(dot(env, vec3(0.299, 0.587, 0.114)) / max(g * g, 1e-6) * F / 0.8, 0.0, 1.0);\n"
                "  }\n"
                "  else env *= min(1.0, 3.0 * max(avg.r, max(avg.g, avg.b)) / max(max(env.r, max(env.g, env.b)), 1e-4));\n"
                "  env = mix(env, textureLod(t2, lit_uv(occ_q), 0.0).rgb * 0.35, hidden);\n"
                "  k = mix(k, 1.0, hidden);\n"
                "  float wm = mir ? mfade : edge, al = mix(k, 1.0, wm);\n"  // (al: a sky that fades lets the water below through)
                "  vec3 col = mix(env * k, mir ? mcol : textureLod(t2, lit_uv(hit), 0.0).rgb, wm) / max(al, 1e-4);\n"
                "  if (pc.prj.z != 0.0) { o = vec4(pc.prj.z > 1.5 ? env : col, 1.0); return; }\n"  // (2: the cube alone)
                "  float a = clamp(F * pc.prm.x, 0.0, 1.0) * al;\n"
                "  vec3 B = wpos(uv, db);\n"
                "  float path = db > 0.0 ? length(B - P) : 30.0;\n"  // (through the water to its floor, metres)
                // (the surface's own light: what is brighter than the water around it. Where the floor shows through, that would
                // be its pebbles too: from 5 m on, all of it from 14 m)
                "  vec3 own = vec3(0.0);\n"
                "  float deep = smoothstep(5.0, 14.0, path);\n"
                "  if (deep > 0.0) {\n"
                "    vec4 b = textureLod(t7, uv, 0.0);\n"
                "    own = max(min(texelFetch(t6, ivec2(gl_FragCoord.xy), 0).rgb, vec3(100.0)) - exp2(b.rgb / max(b.a, 1e-4)), vec3(0.0)) * deep;\n"
                "  }\n"
                "#ifdef WATER_DUAL\n"
                "  int fl = int(pc.prm.y + 0.5);\n"
                "  vec3 Tr = vec3(1.0), add = vec3(0.0);\n"
                "  vec3 sky = textureLod(t3, vec3(0.0, 1.0, 0.0), 16.0).rgb;\n"  // (the light from above: the cube's mean)
                "  if ((fl & 32) != 0) sky = 0.25 * (game_sky(vec3(0.6, 0.8, 0.0)) + game_sky(vec3(-0.6, 0.8, 0.0)) + game_sky(vec3(0.0, 0.8, 0.6)) + game_sky(vec3(0.0, 0.8, -0.6)));\n"
                "  if ((fl & 1) != 0) {\n"  // (deep water keeps part of the game's own colour: the fade's floor)
                "    Tr = mix(vec3(0.40, 0.50, 0.60), vec3(1.0), exp(-vec3(0.45, 0.12, 0.07) * pc.prj.x * path));\n"
                "    add += (1.0 - Tr) * sky * vec3(0.02, 0.06, 0.10);\n"
                "  }\n"
                "  if ((fl & 4) != 0) {\n"  // (vivid: less red through it - turquoise - and a faint glow of its own)
                "    Tr *= vec3(0.88, 0.98, 1.0);\n"
                "    add += sky * vec3(0.0, 0.035, 0.045) + vec3(0.0, 0.007, 0.009);\n"
                "  }\n"
                "  o1 = vec4((1.0 - a) * Tr, 1.0);\n"
                "  o = vec4(col * a + (1.0 - a) * add + own * (1.0 - o1.rgb), 1.0);\n"
                "#else\n"
                "  o = vec4(col + own, a);\n"
                "#endif\n"
                "}\n";
            const char *dual_decl = dual ? "layout(location = 0, index = 1) out vec4 o1;\n#define WATER_DUAL 1\n" : "";
            size_t n = strlen(gtao_common) + strlen(dual_decl) + strlen(body) + 1;
            *src = malloc(n);
            snprintf(*src, n, "%s%s%s", gtao_common, dual_decl, body);
        }
        return *src;
    }
    // ---- the planar reflection's depth for its lighting (exec.c planar_light): t0 the depth drawn with the clipping
    // mirrored camera; each pixel back to the world (inv: that camera's inverse; ndc y up) and into the unclipped one
    // (vpm) - the depth the game's own projection decodes. Nothing drawn (0) stays 0.
    if (!strcmp(name, "planar_depth.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(push_constant) uniform P { mat4 inv; mat4 vpm; } pc;\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec2 sz = vec2(textureSize(t0, 0));\n"
               "  float d = texelFetch(t0, p, 0).r;\n"
               "  if (d <= 0.0) { o = vec4(0.0); return; }\n"
               "  vec2 uv = (vec2(p) + 0.5) / sz;\n"
               "  vec4 w = pc.inv * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
               "  vec4 c = pc.vpm * vec4(w.xyz / w.w, 1.0);\n"
               "  o = vec4(c.z / c.w, 0.0, 0.0, 1.0);\n"
               "}\n";
    }
    // ---- SSPR (exec.c sspr_run): every pixel of the scene over the water's plane (t, the depth before the water), mirrored
    // (M: its ndc and depth -> the mirror's clip space), writes where it came from at the half-size pixel it lands on. Of
    // those that land together the largest value wins: row << 16 | column, the row counted from the picture's top, so
    // the one lowest on the screen (o.z < 0: the image's rows as they are; else the row is o.z - row, it is upside down)
    if (!strcmp(name, "sspr_project.comp")) {
        *stage = STAGE_COMPUTE;
        return "#version 450\n"
               "layout(local_size_x = 8, local_size_y = 8) in;\n"
               "layout(push_constant) uniform P { mat4 M; vec4 ry, rw, o, sz; } pc;\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(set = 0, binding = 1, r32ui) uniform coherent uimage2D h;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_GlobalInvocationID.xy), s = ivec2(pc.sz.xy), hs = s / 2;\n"
               "  if (p.x >= s.x || p.y >= s.y) return;\n"
               "  float d = texelFetch(t, p, 0).r;\n"
               "  if (d <= 0.0) return;\n"  // (the sky: reversed depth)
               "  vec2 uv = (vec2(p) + 0.5) / vec2(s);\n"
               "  vec4 n = vec4(uv.x * 2.0 - 1.0, (uv.y * 2.0 - 1.0) * pc.o.x, d, 1.0);\n"
               "  if (dot(pc.ry, n) / dot(pc.rw, n) <= pc.o.y + 0.02) return;\n"  // (under the plane: nothing it mirrors)
               "  vec4 c = pc.M * n;\n"
               "  if (c.w <= 0.0) return;\n"
               "  vec2 q = vec2(c.x / c.w * 0.5 + 0.5, c.y / c.w * pc.o.x * 0.5 + 0.5);\n"
               "  if (any(lessThan(q, vec2(0.0))) || any(greaterThanEqual(q, vec2(1.0)))) return;\n"
               "  uint row = pc.o.z < 0.0 ? uint(p.y) : uint(pc.o.z) - uint(p.y);\n"
               "  imageAtomicMax(h, ivec2(q * vec2(hs)), row << 16 | uint(p.x));\n"
               "}\n";
    }
    // t0 the hash, t1 the lit image, t2 the depth before the water; alpha: how far the mirrored point is from the camera,
    // 0 for none. prj.x: as o.z above, prj.w the plane
    if (!strcmp(name, "sspr_resolve.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 m0, m1, m2, m3, cam, prm, sz, prj; } pc;\n"
               "layout(set = 0, binding = 0) uniform usampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), s = ivec2(pc.sz.zw) / 2;\n"
               "  uint v = texelFetch(t0, p, 0).r;\n"
               "  if (v == 0u) {\n"  // (a crack: from the neighbours)
               "    const ivec2 a[4] = ivec2[](ivec2(0, 1), ivec2(0, -1), ivec2(1, 0), ivec2(-1, 0));\n"
               "    for (int i = 0; i < 4; i++) v = max(v, texelFetch(t0, clamp(p + a[i], ivec2(0), s - 1), 0).r);\n"
               "  }\n"
               "  if (v == 0u) { o = vec4(0.0); return; }\n"
               "  ivec2 q = ivec2(int(v & 0xFFFFu), pc.prj.x < 0.0 ? int(v >> 16) : int(pc.prj.x) - int(v >> 16));\n"
               "  vec2 uv = (vec2(q) + 0.5) / pc.sz.zw;\n"
               "  vec4 w = (uv.x * 2.0 - 1.0) * pc.m0 + (uv.y * 2.0 - 1.0) * pc.prm.z * pc.m1 + texelFetch(t2, q, 0).r * pc.m2 + pc.m3;\n"
               "  vec3 W = w.xyz / w.w;\n"
               "  W.y = 2.0 * pc.prj.w - W.y;\n"
               "  o = vec4(texelFetch(t1, q, 0).rgb, length(W - pc.cam.xyz));\n"
               "}\n";
    }
    // ---- caustics (exec.c caustics_before), multiplying the copy of the lit image that the game's water shows its floor
    // from (a quarter of the picture's lines, or more: exec.c floor_before): t0 the depth before the water, t1 the G-buffer's normals, t2 the game's sun
    // shadow mask (half size), t3 the depth of the water itself, of the copy's size (exec.c water_surface). prm.x the time,
    // prm.y the strength and the sun's light, prm.w and sz.x the direction to the sun (x, z), sz.y the copy's height and
    // width (these pairs: 16 bits each). Light is moved, not added: the mean over the floor stays 1.
    if (!strcmp(name, "caustics.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(set = 0, binding = 3) uniform sampler2D t3;\n"
                // The surface: nine waves (wave vector per metre, speed, slope), all of them repeating after 100 pi s. Light that
                // goes in at x comes out at x + d slope(x) on a floor d below. Which x lights the floor's point p: found by
                // going back from p twice. How much the surface gathers the light there (1 / the area's change: the
                // determinant) is the brightness: soft where d is small, sharp lines further down. A[i]: what is left of a
                // wave in a pixel of the copy, and lo the least determinant, which is how bright a line gets
                "const vec4 w[9] = vec4[](vec4(4.97, -0.55, 1.68, 0.0399), vec4(-4.87, 3.28, 1.84, 0.0377), vec4(-0.21, -6.88, 1.96, 0.0356),\n"
                "                         vec4(3.78, 7.14, 2.16, 0.0337), vec4(-9.35, -1.61, 2.32, 0.0318), vec4(9.65, -5.55, 2.52, 0.0301),\n"
                "                         vec4(-4.71, 12.19, 2.72, 0.0285), vec4(-6.97, -13.66, 2.96, 0.0269), vec4(17.35, 4.78, 3.20, 0.0255));\n"
                "float A[9];\n"
                "float focus(vec2 p, float d, float t, float lo) {\n"
                "  vec2 x = p;\n"
                "  for (int k = 0; k < 2; k++) {\n"
                "    vec2 g = vec2(0.0);\n"
                "    for (int i = 0; i < 9; i++) g += normalize(w[i].xy) * A[i] * cos(dot(x, w[i].xy) + t * w[i].z + float(i) * 1.7);\n"
                "    x = p - d * g;\n"
                "  }\n"
                "  vec3 h = vec3(0.0);\n"
                "  for (int i = 0; i < 9; i++) {\n"
                "    vec2 n = normalize(w[i].xy);\n"
                "    h -= vec3(n.x * w[i].x, n.y * w[i].y, n.x * w[i].y) * A[i] * sin(dot(x, w[i].xy) + t * w[i].z + float(i) * 1.7);\n"
                "  }\n"
                "  return 1.0 / max(abs((1.0 + d * h.x) * (1.0 + d * h.y) - d * d * h.z * h.z), lo);\n"
                "}\n"
                // The web at p on a floor under depth metres of water, the mean over a pixel (its sides ax, ay): lines thinner
                // than that fell apart into spots, so waves shorter than it are lowered, and the lines' peak: it gets softer
                // and fades. fine 2: waves half as long (and half as fast again)
                "float web(vec2 p, vec2 ax, vec2 ay, float depth, float fine) {\n"
                "  float t = pc.prm.x * (0.5 + 0.5 * fine), d = 0.9 - 0.9 * exp(-10.0 * fine * depth);\n"
                "  p *= fine, ax *= fine, ay *= fine;\n"
                "  for (int i = 0; i < 9; i++) {\n"
                "    vec2 k = vec2(dot(w[i].xy, ax), dot(w[i].xy, ay));\n"
                "    A[i] = w[i].w * exp(-0.5 * dot(k, k));\n"
                "  }\n"
                "  float lo = min(0.2 + sqrt(abs(ax.x * ay.y - ax.y * ay.x)), 0.8);\n"
                "  float f = 0.25 * (focus(p + 0.15 * ax + 0.45 * ay, d, t, lo) + focus(p - 0.45 * ax + 0.15 * ay, d, t, lo) +\n"
                "                    focus(p - 0.15 * ax - 0.45 * ay, d, t, lo) + focus(p + 0.45 * ax - 0.15 * ay, d, t, lo));\n"
                // (where the lines are sharp their mean is a little over 1)
                "  return f / (1.0 + 0.06 * smoothstep(0.5, 0.9, d) * clamp((0.3 - lo) / 0.1, 0.0, 1.0));\n"
                "}\n"
                "void main() {\n"
                "  uint cs = floatBitsToUint(pc.sz.y);\n"
                "  vec2 px = 1.0 / vec2(cs >> 16, cs & 0xFFFFu), uv = gl_FragCoord.xy * px;\n"
                "  float db = depth_at(t0, uv), ds = texelFetch(t3, ivec2(gl_FragCoord.xy), 0).r;\n"
                "  if (!(db > 0.0) || !(ds > db)) discard;\n"  // (no floor, no water, or water behind something)
                "  vec3 B = wpos(uv, db), S = wpos(uv, ds), L = vec3(pc.prm.w, 0.0, pc.sz.x);\n"
                "  L.y = sqrt(max(1.0 - dot(L, L), 0.0));\n"
                "  float d = S.y - B.y;\n"  // (the floor's depth, metres; the view comes from above)
                "  if (d <= 0.0 || d > 8.0 || pc.cam.y < S.y) discard;\n"
                "  float sun = textureLod(t2, min(uv * pc.sz.zw, pc.sz.zw - 1.0) * 0.5 / vec2(textureSize(t2, 0)), 0.0).r;\n"
                "  if (sun < 0.01) discard;\n"
                // the floor's normal, as gtao.frag decodes it
                "  uvec3 g = uvec3(texelFetch(t1, ivec2(uv * pc.sz.zw), 0).rgb * 255.0 + 0.5);\n"
                "  vec2 e = vec2(float(g.r * 16u + (g.g >> 4)), float((g.g & 15u) * 256u + g.b)) / 4095.0 * 2.0 - 1.0;\n"
                "  vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));\n"
                "  if (n.z < 0.0) n.xy = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);\n"
                "  n = normalize(n);\n"
                // the sun's part of the floor's light, next to the sky's (measured in Vert Plaza's pond at noon: four times the
                // shade's red there, twice its blue): only that is gathered. A weak sun: less
                "  vec2 kl = unpackUnorm2x16(floatBitsToUint(pc.prm.y)) * (65535.0 / 4096.0);\n"
                "  vec3 s = vec3(sun * max(dot(n, L), 0.0) * kl.y);\n"
                "  s = s / (s + vec3(0.76, 1.04, 1.9));\n"
                // (steep: the pattern would be stripes down a wall)
                "  s *= smoothstep(0.2, 0.6, n.y);\n"
                // the way of the light through the water, bent on entering it
                "  vec2 b = L.xz / 1.33;\n"
                "  float c = sqrt(1.0 - dot(b, b)), path = d / c;\n"
                // what a pixel of the copy covers on a level floor there: its sides, metres
                "  vec3 X = wpos(uv + vec2(px.x, 0.0), db) - pc.cam.xyz, Y = wpos(uv + vec2(0.0, px.y), db) - pc.cam.xyz;\n"
                "  float up = B.y - pc.cam.y;\n"
                "  vec2 q = B.xz - pc.cam.xz, ax = X.xz * (up / min(X.y, -1e-3)) - q, ay = Y.xz * (up / min(Y.y, -1e-3)) - q;\n"
                // far down the lines blur into each other
                "  s *= exp(-0.25 * max(path - 1.0, 0.0));\n"
                // (shallow water, like a fountain's basin: ripples and web half the size)
                "  vec2 p = B.xz + b * path;\n"
                "  float deep = smoothstep(0.25, 0.6, path), f = 1.0;\n"
                "  if (deep < 1.0) f = web(p, ax, ay, path, 2.0);\n"
                "  if (deep > 0.0) f = mix(f, web(p, ax, ay, path, 1.0), deep);\n"
                "  o = vec4(max(1.0 + kl.x * s * (f - 1.0), 0.0), 1.0);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    // ---- the water's height for the planar reflections (exec.c planar_level_probe), into a 1 x 1 image: t0 the depth
    // now, t1 the depth before the water; over a 48 x 27 grid of the picture, where the water drew, the mean world
    // height of the commonest level (a fountain and a river below it are two: their mean would be neither), by metre
    // (.x), and how many (.y)
    if (!strcmp(name, "water_level.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "void main() {\n"
                "  float sum[32], cnt[32];\n"
                "  for (int k = 0; k < 32; k++) sum[k] = cnt[k] = 0.0;\n"
                "  for (int j = 0; j < 27; j++)\n"
                "    for (int i = 0; i < 48; i++) {\n"
                "      vec2 uv = (vec2(i, j) + 0.5) / vec2(48.0, 27.0);\n"
                "      uv = (floor(uv * pc.sz.zw) + 0.5) / pc.sz.zw;\n"  // (the centre of the texel read: at its corner, far water came out too high)
                "      float dn = depth_at(t0, uv), db = depth_at(t1, uv);\n"
                "      if (dn > db + 1e-7) { float y = wpos(uv, dn).y; int k = int(mod(floor(y), 32.0)); sum[k] += y; cnt[k] += 1.0; }\n"
                "    }\n"
                "  int b = 0;\n"
                "  for (int k = 1; k < 32; k++) if (cnt[k] > cnt[b]) b = k;\n"
                "  o = vec4(cnt[b] > 0.0 ? sum[b] / cnt[b] : 0.0, cnt[b], 0.0, 1.0);\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    // the water around each point, for its ripples (water_ssr.frag): a small image over the whole picture, each texel the
    // mean of up to 6 x 6 water pixels from twice its width and height (its neighbours share them: smooth between texels), a
    // its share of water. t0 / t1 = the depth with and without the water, t2 = the lit image with it. The mean is of their
    // logarithms: a glint counts for little, and it lies nearer the dark water between the ripples
    if (!strcmp(name, "water_body.frag")) {
        *stage = STAGE_FRAGMENT;
        static char *src;
        if (!src) {
            static const char body[] =
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "void main() {\n"
                "  o = vec4(0.0);\n"
                "  for (int k = 0; k < 36; k++) {\n"
                "    ivec2 p = ivec2(clamp((gl_FragCoord.xy + (vec2(k % 6, k / 6) - 2.5) / 3.0) / pc.prj.xy, 0.0, 0.9999) * pc.sz.zw);\n"
                "    if (texelFetch(t0, p, 0).r > texelFetch(t1, p, 0).r + 1e-7) o += vec4(log2(clamp(texelFetch(t2, p, 0).rgb, 1e-4, 100.0)), 1.0) / 36.0;\n"
                "  }\n"
                "}\n";
            size_t n = strlen(gtao_common) + strlen(body) + 1;
            src = malloc(n);
            snprintf(src, n, "%s%s", gtao_common, body);
        }
        return src;
    }
    if (!strcmp(name, "clear.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, pc.d.x, 1.0);\n"
               "}\n";
    }
    // clear.frag.<f|i|u><index>: writes the push-constant colour to colour target <index>
    if (!strncmp(name, "clear.frag.", 11)) {
        *stage = STAGE_FRAGMENT;
        static __thread char buf[512];
        char k = name[11];
        int idx = atoi(name + 12);
        const char *ty = k == 'i' ? "ivec4" : k == 'u' ? "uvec4" : "vec4";
        const char *cv = k == 'i' ? "floatBitsToInt(pc.c)" : k == 'u' ? "floatBitsToUint(pc.c)" : "pc.c";
        snprintf(buf, sizeof buf,
                 "#version 450\n"
                 "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
                 "layout(location = %d) out %s o;\n"
                 "void main() { o = %s; }\n", idx, ty, cv);
        return buf;
    }
    if (!strcmp(name, "clear.frag.none")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\nvoid main() {}\n";
    }
    // (exec.c gfast_finish) a storing dispatch's device-local copy back to the guest heap: only the words the dispatch
    // changed (copy f vs its untouched twin o), so the CPU's writes to the rest of the buffer meanwhile survive - and
    // not a word the CPU rewrote meanwhile either (h no longer the twin's): the CPU's write is the later one (#70 #81
    // #82 #86: a counter the dispatch counts up and the CPU resets for the next frame got the old count back, and the
    // list it indexes ran on into the indirect draws' parameters). pc.cpu_wins 0: the dispatch's word regardless.
    if (!strcmp(name, "gfast_merge.comp")) {
        *stage = STAGE_COMPUTE;
        return "#version 450\n"
               "layout(local_size_x = 256) in;\n"
               "layout(std430, set = 0, binding = 0) buffer H { uint h[]; };\n"
               "layout(std430, set = 0, binding = 1) readonly buffer F { uint f[]; };\n"
               "layout(std430, set = 0, binding = 2) readonly buffer O { uint o[]; };\n"
               "layout(push_constant) uniform P { uint src; uint dst; uint n; uint cpu_wins; } pc;\n"
               "void main() {\n"
               "  uint i = gl_GlobalInvocationID.x;\n"
               "  if (i >= pc.n) return;\n"
               "  uint v = f[pc.src + i], w = o[pc.src + i];\n"
               "  if (v != w && (pc.cpu_wins == 0u || h[pc.dst + i] == w)) h[pc.dst + i] = v;\n"
               "}\n";
    }
    // (exec.c snap_merge_back) a storing dispatch's writes into a storage snapshot, back to the original - all three in
    // the guest heap: the words the dispatch changed (copy vs its pristine image) that the CPU didn't rewrite meanwhile
    // (the original still the image's), and the image follows them, so the next dispatch's changes are told the same way.
    // d: the buffer the original is in (h again, or an import of memory below a window that is only the heap's top)
    if (!strcmp(name, "snap_merge.comp")) {
        *stage = STAGE_COMPUTE;
        return "#version 450\n"
               "layout(local_size_x = 256) in;\n"
               "layout(std430, set = 0, binding = 0) buffer H { uint h[]; };\n"
               "layout(std430, set = 0, binding = 1) buffer D { uint d[]; };\n"
               "layout(push_constant) uniform P { uint copy; uint pristine; uint dst; uint n; } pc;\n"
               "void main() {\n"
               "  uint i = gl_GlobalInvocationID.x;\n"
               "  if (i >= pc.n) return;\n"
               "  uint v = h[pc.copy + i], w = h[pc.pristine + i];\n"
               "  if (v != w && d[pc.dst + i] == w) { d[pc.dst + i] = v; h[pc.pristine + i] = v; }\n"
               "}\n";
    }
    // (exec.c ia_refresh) GPU-filled indirect draw parameters copied out of the guest heap (g) into private records, the
    // draw size bounded. s holds pc.cap slots: pc.cap records of 5 words, then pc.cap source word offsets into the heap,
    // then pc.cap caps {count, instances} the draws' translation writes; the first pc.n slots are in use. pc.work bounds
    // count x instances - a block the game had already rewritten (GPU overlap) asked for a billion instances and the
    // Steam Deck's ring timed out (5 s) with no page fault.
    if (!strcmp(name, "ind_private.comp")) {  // (exec.c ia_refresh) sn: the submit-time snapshot of the first snap_n slots
        *stage = STAGE_COMPUTE;
        return "#version 450\n"
               "layout(local_size_x = 64) in;\n"
               "layout(std430, set = 0, binding = 0) readonly buffer G { uint g[]; };\n"
               "layout(std430, set = 0, binding = 1) buffer S { uint s[]; };\n"
               "layout(std430, set = 0, binding = 2) readonly buffer N { uint sn[]; };\n"
               "layout(push_constant) uniform P { uint n; uint work; uint cap; uint flags; uint snap_n; uint base; } pc;\n"
               "void main() {\n"
               "  uint i = gl_GlobalInvocationID.x;\n"
               "  if (i >= pc.n) return;\n"
               "  uint src = s[pc.cap * 5u + i] - pc.base, d = i * 5u, c = pc.cap * 6u + i * 2u;\n"
               "  uint v[5] = uint[5](g[src], g[src + 1u], g[src + 2u], g[src + 3u], g[src + 4u]);\n"
               "  if (i < pc.snap_n) {\n"
               "    uint dg = pc.cap * 8u;\n"  // (diagnostics: words the GPU sees other than the game had at submission)
               "    for (uint w = 0u; w < 5u; w++) if (v[w] != sn[i * 5u + w]) atomicAdd(s[dg + w], 1u);\n"
               "    atomicAdd(s[dg + 5u], 1u);\n"
               "    if ((pc.flags & 1u) != 0u) { v[0] = sn[i * 5u]; v[2] = sn[i * 5u + 2u]; v[3] = sn[i * 5u + 3u]; v[4] = sn[i * 5u + 4u]; }\n"
               "  }\n"
               "  uint count = min(v[0], s[c]), inst = min(v[1], s[c + 1u]);\n"
               "  if (count > 0u && inst > pc.work / count) inst = pc.work / count;\n"
               "  s[d] = count; s[d + 1u] = inst;\n"
               "  s[d + 2u] = v[2]; s[d + 3u] = v[3]; s[d + 4u] = v[4];\n"
               "}\n";
    }
    return NULL;
}

VkShaderModule vk_builtin_shader(const char *name) {
    static struct { char name[32]; VkShaderModule m; } cache[64];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(cache[i].name, name)) return cache[i].m;
    int stage = 0;
    const char *src = builtin_src(name, &stage);
    if (!src) FATAL("no built-in shader %s\n", name);
    VkShaderModule m = vk_compile_glsl(src, stage, name);
    if (!m) FATAL("built-in shader %s failed to compile\n", name);
    if (n < 64) { snprintf(cache[n].name, sizeof cache[n].name, "%s", name); cache[n++].m = m; }
    return m;
}
