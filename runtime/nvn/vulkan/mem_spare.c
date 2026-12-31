// One block of video memory in reserve, for what play asks for between two loads.
//
// VMA takes video memory from the driver in blocks of 256 MB. A new one is not cheap: 30 to 60 ms on a Steam Deck (once
// 127 ms), and the game stands still meanwhile, whichever thread asks (the driver's own submissions and the GPU wait as
// well: asked for on a thread of its own in play, the frame after it still took 122 ms). While loading nobody sees it.
// In play it is a stall of two or three frames, each time the textures in use outgrow the blocks there are, sooner with
// an HD pack.
//
// So one block more than needed is made while the game loads, on a thread, and VMA gets that one when it asks for its
// next; a block VMA gives back in play is kept for the next time instead of freed. A new spare waits for the next
// loading screen and the two seconds after it, told by what it draws (mem_spare_rules.h): up to about 100 draws a frame
// in Z-A, where the city has 1300 and more. A screen of the game's own that draws as little for a second counts as one
// too.
//
// Only for memory the CPU can't map (textures and render targets: VMA maps the other kind, and a block given back
// mapped can't be handed out again), and only while the driver's budget has room for it (SPARE_LEAVE, looked at every
// 32 frames): under that the spare goes back to the driver, and at once when the driver has no memory for something
// else. LARECOMP_VK_MEM_SPARE=0: off. LARECOMP_VK_MEM_SPARE_LOG=1: a line for each whole block asked for and given
// back. LARECOMP_TEST_VRAM_BALLAST_MB=<n> (test): takes that much at the start, so that a route outgrows its blocks in
// play.
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "../../platform.h"
#include "mem_spare.h"
#include "mem_spare_rules.h"
#include "vk.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static _Atomic bool on;
static bool verbose, budget_ext;
static _Atomic uint32_t type = UINT32_MAX;  // the memory type spares are made of: the first one a whole block was asked of
static VkDeviceMemory spare;        // (under lock, as all below)
static bool wanted, making;
static VkDeviceMemory out[SPARE_MOST];  // the blocks VMA holds (a free doesn't say what it frees)
static SpareLoad load;

static VkPhysicalDeviceMemoryProperties props;  // (read once, before the first use)
static bool right_type(uint32_t t) {
    return (props.memoryTypes[t].propertyFlags & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                  VK_MEMORY_PROPERTY_PROTECTED_BIT)) == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
}

static bool whole_block(const VkMemoryAllocateInfo *ai) {
    uint32_t t = type;
    return !ai->pNext && ai->allocationSize == SPARE_BLOCK && (t == UINT32_MAX || t == ai->memoryTypeIndex) &&
           right_type(ai->memoryTypeIndex);
}

// The spare back to the driver; false: there was none
static bool give_up(const char *why) {
    pthread_mutex_lock(&lock);
    VkDeviceMemory m = spare;
    spare = VK_NULL_HANDLE;
    pthread_mutex_unlock(&lock);
    if (!m) return false;
    vkFreeMemory(g_vk.dev, m, NULL);
    if (verbose) LOG("[memspare] frame %llu: the spare given up (%s)\n", (unsigned long long)vk_frame_counter(), why);
    return true;
}

// The driver's memory; short of it, once more without the spare
static VkResult from_driver(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *c, VkDeviceMemory *m) {
    VkResult r = vkAllocateMemory(d, ai, c, m);
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) && give_up("no memory for something else"))
        r = vkAllocateMemory(d, ai, c, m);
    return r;
}

static void *maker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        while (!wanted) pthread_cond_wait(&wake, &lock);
        wanted = false, making = true;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = SPARE_BLOCK, .memoryTypeIndex = type};
        pthread_mutex_unlock(&lock);
        VkDeviceMemory m = VK_NULL_HANDLE;
        uint64_t t0 = plat_now_ns();
        VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &m);
        if (verbose) LOG("[memspare] frame %llu: a spare made in %.1f ms (%d)\n", (unsigned long long)vk_frame_counter(), (plat_now_ns() - t0) / 1e6, r);
        pthread_mutex_lock(&lock);
        making = false;
        if (r != VK_SUCCESS) {  // (no memory for one: not tried again, and one VMA gave back meanwhile goes too)
            on = false;
            pthread_mutex_unlock(&lock);
            give_up("no memory for a new one");
            pthread_mutex_lock(&lock);
            continue;
        }
        if (!spare) spare = m;
        else {  // (VMA gave a block back meanwhile)
            pthread_mutex_unlock(&lock);
            vkFreeMemory(g_vk.dev, m, NULL);
            pthread_mutex_lock(&lock);
        }
    }
    return NULL;
}

static VkResult VKAPI_CALL spare_alloc(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *c, VkDeviceMemory *m) {
    if (!whole_block(ai)) return from_driver(d, ai, c, m);
    uint64_t t0 = plat_now_ns();
    VkDeviceMemory got = VK_NULL_HANDLE;
    pthread_mutex_lock(&lock);
    if (type == UINT32_MAX) type = ai->memoryTypeIndex;
    bool ours = type == ai->memoryTypeIndex;  // (two first ones at the same time, of two types: one of them isn't)
    if (ours) got = spare, spare = VK_NULL_HANDLE;
    pthread_mutex_unlock(&lock);
    bool had = got != VK_NULL_HANDLE;
    VkResult r = had ? VK_SUCCESS : from_driver(d, ai, c, &got);
    if (r == VK_SUCCESS) {
        *m = got;
        pthread_mutex_lock(&lock);
        for (int i = 0; ours && i < SPARE_MOST; i++) if (!out[i]) { out[i] = got; break; }
        pthread_mutex_unlock(&lock);
    }
    if (verbose) LOG("[memspare] frame %llu: a block %s in %.1f ms (%d)\n", (unsigned long long)vk_frame_counter(),
                     had ? "from the spare" : "from the driver", (plat_now_ns() - t0) / 1e6, r);
    return r;
}

static void VKAPI_CALL spare_free(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *c) {
    bool kept = false;
    pthread_mutex_lock(&lock);
    for (int i = 0; m && i < SPARE_MOST; i++) if (out[i] == m) {
        out[i] = VK_NULL_HANDLE;
        if (on && !spare) spare = m, wanted = false, kept = true;
        break;
    }
    pthread_mutex_unlock(&lock);
    if (verbose && kept) LOG("[memspare] frame %llu: a block given back, kept as the spare\n", (unsigned long long)vk_frame_counter());
    if (!kept) vkFreeMemory(d, m, c);
}

void vk_mem_spare_functions(VmaVulkanFunctions *vf, bool budget) {
    budget_ext = budget;
    const char *e = getenv("LARECOMP_VK_MEM_SPARE"), *v = getenv("LARECOMP_VK_MEM_SPARE_LOG");
    verbose = v && atoi(v) != 0;
    on = !e || atoi(e) != 0;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &props);
    pthread_t th;
    if (on && pthread_create(&th, NULL, maker, NULL) != 0) on = false;
    if (on) pthread_detach(th);
    if (on || verbose) vf->vkAllocateMemory = spare_alloc, vf->vkFreeMemory = spare_free;
}

void vk_mem_spare_ballast(void) {
    const char *e = getenv("LARECOMP_TEST_VRAM_BALLAST_MB");
    for (uint32_t i = 0; e && i < props.memoryTypeCount; i++) {
        if (!right_type(i)) continue;
        VkMemoryRequirements mr = {16u << 20, 65536, 1u << i};
        VmaAllocationCreateInfo ai = {0};
        VmaAllocation a;
        for (long n = atol(e) / 16; n > 0 && vmaAllocateMemory(g_vk.vma, &mr, &ai, &a, NULL) == VK_SUCCESS; n--) {}
        return;
    }
}

// Once a present, on the thread that translates (draws: made since the start)
void vk_mem_spare_frame(uint64_t draws) {
    if (!on) return;
    bool loading = spare_loading(&load, draws);
    static uint32_t n;
    pthread_mutex_lock(&lock);
    uint32_t t = type;
    bool have = spare != VK_NULL_HANDLE, busy = wanted || making;
    pthread_mutex_unlock(&lock);
    if (t == UINT32_MAX || busy || (have ? ++n & 31 : !loading)) return;
    // The driver's own numbers: VMA's are up to 30 of its operations old, and wrong by a block after one was kept or
    // handed out here (it doesn't know of the spare).
    uint64_t usage, budget;
    uint32_t heap = props.memoryTypes[t].heapIndex;
    if (budget_ext) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &b};
        vkGetPhysicalDeviceMemoryProperties2(g_vk.phys, &p2);
        usage = b.heapUsage[heap], budget = b.heapBudget[heap];
    } else {
        VmaBudget b[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(g_vk.vma, b);
        usage = b[heap].usage + (have ? SPARE_BLOCK : 0), budget = b[heap].budget;
    }
    if (have) {
        if (!spare_fits(usage, budget, true)) give_up("little memory left");
    } else if (spare_fits(usage, budget, false)) {
        pthread_mutex_lock(&lock);
        if (!spare) wanted = true, pthread_cond_signal(&wake);
        pthread_mutex_unlock(&lock);
    }
}
