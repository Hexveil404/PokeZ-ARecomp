// Out of memory on Windows: the system gives the process no more (here a job object's limit, for a player a page file that
// can't grow), an allocation comes back empty and the program crashes wherever it was - in the graphics driver's shader
// compiler, in our own code. The crash report has to name the memory, not what happened to crash (runtime/crash_explain.c),
// and with memory left it says what it said before. rt_crash_no_mem tells the two apart, with one answer for each crash;
// vulkan/device.c asks it too, so that a pipeline whose build crashed for want of memory isn't listed as one the driver
// can't build (that listing isn't tested here).
// Build (Windows): clang -std=gnu11 -O1 -D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS -DWIN32_LEAN_AND_MEAN -DNOMINMAX
//   tools/test_out_of_memory.c -lwinmm -lole32 -lshell32 -lgdi32 -o build/test-out-of-memory.exe
#undef NDEBUG
#include <assert.h>
#include "../runtime/platform/windows.c"
#include "../runtime/crash_explain.c"

// The rest of the runtime, which the code under test doesn't reach
Settings g_settings;
int g_game_is_la;
char rt_fs_refused[600];
uint64_t g_watch_lo;
int g_watch_write;
void rt_launcher_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); }
void settings_save(void) { abort(); }
const char *codemods_at(uint64_t pc) { (void)pc; return NULL; }
bool rt_fault_watch(uint64_t fault_addr, uint64_t host_pc) { (void)fault_addr; (void)host_pc; abort(); }
bool rt_null_getter_recover(uint64_t pc, uint64_t fa) { (void)pc; (void)fa; return false; }
void rt_fault_report(const char *what, uint64_t fault_addr, uint64_t host_pc, uint64_t host_lr) {
    (void)what; (void)fault_addr; (void)host_pc; (void)host_lr; abort();
}
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) { (void)pc; (void)offset; return NULL; }

static HANDLE job;
// The process may take `more` bytes from now on; 0: no limit
static void limit(uint64_t more) {
    PROCESS_MEMORY_COUNTERS_EX pc = {.cb = sizeof pc};
    assert(K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pc, sizeof pc));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION e = {0};
    if (more) e.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY, e.ProcessMemoryLimit = pc.PrivateUsage + more;
    assert(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &e, sizeof e));
}

static const char *report(void (*stop)(void)) {
    static char text[1600];
    g_line[0] = 0, g_pc = 0, t_no_mem = -1;
    stop();
    rt_crash_explain(text, sizeof text, NULL);
    return text;
}
static void crash(void) { rt_crash_fault("exception c0000005", 0, 0x10); }
// (vulkan/device.c asks first; then other threads give memory back, or take the last of it, before the report asks)
static void crash_then_memory(void) { assert(rt_crash_no_mem()); limit(0); assert(!plat_mem_out() && rt_crash_no_mem()); crash(); }
static void crash_then_none(void) { assert(!rt_crash_no_mem()); limit(16 << 20); assert(plat_mem_out() && !rt_crash_no_mem()); crash(); }
static void fatal(void) { rt_fatal_msg("vkCreateBuffer(...) failed: -1\nVK_ERROR_OUT_OF_HOST_MEMORY\n"); }

int main(void) {
    job = CreateJobObjectA(NULL, NULL);
    assert(job && AssignProcessToJobObject(job, GetCurrentProcess()));
    for (int round = 0; round < 2; round++) {  // (the second: memory is there again)
        limit(0);
        assert(!plat_mem_out());
        assert(strstr(report(crash), "stopped because of an error"));
        assert(strstr(report(fatal), "Graphics driver error"));
        rt_gpu_bad_code = -1;
        assert(strstr(report(crash), "shader compiler crashed"));
        limit(16 << 20);
        assert(plat_mem_out());
        assert(strstr(report(crash), "Out of memory"));  // (whatever was taken for the reason before)
        rt_gpu_bad_code = 0;
        assert(strstr(report(crash), "Out of memory"));
        assert(strstr(report(fatal), "Out of memory"));
        assert(strstr(report(crash_then_memory), "Out of memory"));
        assert(strstr(report(crash_then_none), "stopped because of an error"));
    }
    // It gives back what it asked for
    limit(200u << 20);
    for (int i = 0; i < 1000; i++) assert(!plat_mem_out());
    limit(0);
    printf("out of memory: ok\n");
    return 0;
}
