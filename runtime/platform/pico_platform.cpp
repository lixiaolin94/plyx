/*
 * pico_platform.cpp — Clean-room open-source Linux/Android platform shim for
 * Source 2 (Half-Life: Alyx) on PICO Space Pro (SM8850P / Adreno 840).
 *
 * Clean-room preload platform shim providing Android/glibc compatibility,
 * KGSL ioctl translation, async Vulkan pipeline compilation, and memory budget
 * clamping with zero binary patching of proprietary Valve libraries.
 *
 * Subsystems (each individually disable-able for necessity proofs via env var
 * `=1` or flag file `<files_dir>/<lower_name>` containing `1`):
 *   1. PICO_NO_DLOPEN_NEGCACHE  — dlopen negative cache for libusb/libudev (M2)
 *   2. PICO_NO_PATH_REDIRECT    — /tmp -> $QUEST_TMP_DIR, /proc/self/exe -> $HLVR_EXE_PATH
 *   3. PICO_NO_FLOCK            — disable FUSE ENOSYS/EOPNOTSUPP flock neutralization (ON by default — hardware-proven required for Android FUSE autosave/personal.cfg!)
 *   4. PICO_NO_SYSV_SEM         — futex-backed userspace SysV semaphore table
 *   5. PICO_NO_SDL_HEADLESS     — SDL2 offscreen window + VK_EXT_headless_surface
 *   6. PICO_NO_KGSL_IOCTL       — KGSL legacy GPUMEM->GPUOBJ & fence/context/gate shim
 *   7. PICO_NO_MEM_BUDGET       — VkPhysicalDeviceMemoryProperties heap budget clamp
 *   8. PICO_NO_ASYNC_PIPE       — N1-fixed async graphics pipeline compiler (samples >= 1, default 4 workers + hot-queue priority)
 *   9. PICO_NO_ENGINE_LOG       — LoggingSystem_Log* stderr echo + repeat dedup
 *  10. PICO_NO_SIGSYS_GUARD     — legacy no-op (duplicate SIGSYS guard permanently pruned in Wave 3; libpico_exec.so owns SIGSYS)
 *  11. PICO_ALLOW_CUSTOM_RESOLVE / files/s6_allow_custom_resolve=1 — expose VK_EXT_custom_resolve
 *  12. PICO_ASYNC_WORKERS / files/pico_async_workers — async compiler thread count (default 4 on SM8850P)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/ipc.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <ucontext.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#define PICO_EXPORT extern "C" __attribute__((visibility("default")))

/* ============================================================================
 * Section 0: Feature Flags & Core dlsym Bootstrap
 * ============================================================================ */

namespace {

using dlsym_fn_t = void *(*)(void *, const char *);
using dlopen_fn_t = void *(*)(const char *, int);

std::atomic<dlsym_fn_t> g_real_dlsym{nullptr};
std::atomic<dlopen_fn_t> g_real_dlopen{nullptr};

void *call_real_dlsym(void *handle, const char *symbol) {
    dlsym_fn_t fn = g_real_dlsym.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<dlsym_fn_t>(dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34"));
        if (!fn) {
            fn = reinterpret_cast<dlsym_fn_t>(dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17"));
        }
        if (fn) {
            g_real_dlsym.store(fn, std::memory_order_release);
        }
    }
    return fn ? fn(handle, symbol) : nullptr;
}

void *call_real_dlopen(const char *filename, int flags) {
    dlopen_fn_t fn = g_real_dlopen.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<dlopen_fn_t>(dlvsym(RTLD_NEXT, "dlopen", "GLIBC_2.34"));
        if (!fn) {
            fn = reinterpret_cast<dlopen_fn_t>(dlvsym(RTLD_NEXT, "dlopen", "GLIBC_2.17"));
        }
        if (!fn) {
            fn = reinterpret_cast<dlopen_fn_t>(call_real_dlsym(RTLD_NEXT, "dlopen"));
        }
        if (fn) {
            g_real_dlopen.store(fn, std::memory_order_release);
        }
    }
    return fn ? fn(filename, flags) : nullptr;
}

/* Direct AArch64 svc #0 helper — immune to PLT recursion and async-signal-safe */
static inline long raw_syscall6(long nr, long a0 = 0, long a1 = 0, long a2 = 0,
                                long a3 = 0, long a4 = 0, long a5 = 0) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory", "cc");
    return x0;
}

static inline long raw_syscall_errno(long nr, long a0 = 0, long a1 = 0, long a2 = 0,
                                     long a3 = 0, long a4 = 0, long a5 = 0) {
    long r = raw_syscall6(nr, a0, a1, a2, a3, a4, a5);
    if (r < 0 && r >= -4095) {
        errno = static_cast<int>(-r);
        return -1;
    }
    return r;
}

/* Raw syscall file flag reader so we never recurse into open/fopen/syscall hooks */
bool read_flag_file(const char *filename) {
    const char *base = getenv("PLYX_FILES_DIR");
    if (!base || !base[0]) {
        base = "/data/user/0/org.plyx.runtime/files";
    }
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%s", base, filename);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(path)) return false;

    long fd = raw_syscall6(SYS_openat, AT_FDCWD, reinterpret_cast<long>(path),
                           O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return false;
    char buf[16];
    long nr = raw_syscall6(SYS_read, fd, reinterpret_cast<long>(buf),
                           static_cast<long>(sizeof(buf) - 1));
    (void)raw_syscall6(SYS_close, fd);
    if (nr <= 0) return false;
    buf[nr] = '\0';
    return buf[0] == '1';
}

int read_int_flag_file(const char *filename, int default_val) {
    const char *base = getenv("PLYX_FILES_DIR");
    if (!base || !base[0]) {
        base = "/data/user/0/org.plyx.runtime/files";
    }
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%s", base, filename);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(path)) return default_val;

    long fd = raw_syscall6(SYS_openat, AT_FDCWD, reinterpret_cast<long>(path),
                           O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return default_val;
    char buf[32];
    long nr = raw_syscall6(SYS_read, fd, reinterpret_cast<long>(buf),
                           static_cast<long>(sizeof(buf) - 1));
    (void)raw_syscall6(SYS_close, fd);
    if (nr <= 0) return default_val;
    buf[nr] = '\0';
    char *end = nullptr;
    long v = strtol(buf, &end, 10);
    if (end == buf) return default_val;
    return static_cast<int>(v);
}

bool env_is_one(const char *name) {
    const char *v = getenv(name);
    return v && v[0] == '1' && v[1] == '\0';
}

struct PicoFlags {
    bool no_sysv_sem = false;
    bool no_sdl_headless = false;
    bool no_path_redirect = false;
    bool enable_flock = true;
    bool no_kgsl_ioctl = false;
    bool no_async_pipe = false;
    bool no_dlopen_negcache = false;
    bool no_mem_budget = false;
    bool no_engine_log = false;
    bool no_sigsys_guard = true; /* Permanently pruned in Wave 3; kill-switch retained as no-op */
    bool allow_custom_resolve = false;
    bool filter_fdm_offset = false;
    std::atomic<bool> inited{false};
};

PicoFlags g_flags;

void ensure_flags() {
    if (g_flags.inited.load(std::memory_order_acquire)) return;
    g_flags.no_sysv_sem         = env_is_one("PICO_NO_SYSV_SEM") || read_flag_file("pico_no_sysv_sem");
    g_flags.no_sdl_headless     = env_is_one("PICO_NO_SDL_HEADLESS") || read_flag_file("pico_no_sdl_headless");
    g_flags.no_path_redirect    = env_is_one("PICO_NO_PATH_REDIRECT") || read_flag_file("pico_no_path_redirect");
    bool opt_out_flock          = env_is_one("PICO_NO_FLOCK") || read_flag_file("pico_no_flock");
    g_flags.enable_flock        = !opt_out_flock;
    g_flags.no_kgsl_ioctl       = env_is_one("PICO_NO_KGSL_IOCTL") || read_flag_file("pico_no_kgsl_ioctl");
    g_flags.no_async_pipe       = env_is_one("PICO_NO_ASYNC_PIPE") || read_flag_file("pico_no_async_pipe");
    g_flags.no_dlopen_negcache  = env_is_one("PICO_NO_DLOPEN_NEGCACHE") || read_flag_file("pico_no_dlopen_negcache");
    g_flags.no_mem_budget       = env_is_one("PICO_NO_MEM_BUDGET") || read_flag_file("pico_no_mem_budget");
    g_flags.no_engine_log       = env_is_one("PICO_NO_ENGINE_LOG") || read_flag_file("pico_no_engine_log");
    (void)(env_is_one("PICO_NO_SIGSYS_GUARD") || read_flag_file("pico_no_sigsys_guard"));
    g_flags.no_sigsys_guard     = true;
    g_flags.allow_custom_resolve = env_is_one("PICO_ALLOW_CUSTOM_RESOLVE") || read_flag_file("s6_allow_custom_resolve");
    g_flags.filter_fdm_offset    = env_is_one("PICO_VK_FILTER_FDM_OFFSET") || read_flag_file("pico_vk_filter_fdm_offset");
    g_flags.inited.store(true, std::memory_order_release);
}

inline double monotonic_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) * 1e-6;
}

inline uint64_t read_cntvct() {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, CNTVCT_EL0" : "=r"(v));
    return v;
}

inline uint64_t read_cntfrq() {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(v));
    return v ? v : 19200000ULL;
}

/* Forward declarations for internal Vulkan / async pipeline hooks */
void async_pipeline_notify_frame_submitted();
void async_pipeline_on_device_destroyed(VkDevice device);
PFN_vkVoidFunction vulkan_wrap_instance_proc(VkInstance instance, const char *name, PFN_vkVoidFunction real_fn);
PFN_vkVoidFunction vulkan_wrap_device_proc(VkDevice device, const char *name, PFN_vkVoidFunction real_fn);
PFN_vkVoidFunction vulkan_wrap_dlsym(const char *name, PFN_vkVoidFunction real_fn);

/* ============================================================================
 * Section 1: dlopen Cache & Pinning (S0 M2 / #81 — libusb / libudev storm)
 *   - libusb-1.0.so.0: missing -> negative-cached (NULL/ENOENT after 1st miss;
 *     0 real dlopens in steady state).
 *   - libudev.so.1:    present -> pinned on 1st OK with RTLD_NODELETE so every
 *     subsequent caller dlopen/dlclose pair is a balanced refcount bump with
 *     zero mmap/munmap churn and zero refcount-underflow risk.
 *   Tracks real_ok, real_fail, suppressed, and pinned per soname; emits
 *   periodic summaries every 1000 calls (guaranteed even on warm/force-stop).
 * ============================================================================ */

struct DlopenCacheEntry {
    const char *soname;
    std::atomic<bool> known_missing{false};
    std::atomic<bool> pinned{false};
    std::atomic<uint64_t> real_ok{0};
    std::atomic<uint64_t> real_fail{0};
    std::atomic<uint64_t> suppressed{0};
};

DlopenCacheEntry g_dlcache[] = {
    {"libusb-1.0.so.0"},
    {"libudev.so.1"},
};

std::atomic<uint64_t> g_flock_neutralized{0};
std::atomic<uint64_t> g_flock_enosys_passthrough{0};

void log_dlopen_cache_stats(const char *tag) {
    fprintf(stderr,
            "[pico_platform] dlopen_cache(%s): "
            "libusb(ok=%" PRIu64 ",fail=%" PRIu64 ",suppressed=%" PRIu64 ",pinned=%d) "
            "libudev(ok=%" PRIu64 ",fail=%" PRIu64 ",suppressed=%" PRIu64 ",pinned=%d) "
            "flock_neutralized=%" PRIu64 " flock_enosys_pass=%" PRIu64 " t=%.3f\n",
            tag,
            g_dlcache[0].real_ok.load(std::memory_order_relaxed),
            g_dlcache[0].real_fail.load(std::memory_order_relaxed),
            g_dlcache[0].suppressed.load(std::memory_order_relaxed),
            g_dlcache[0].pinned.load(std::memory_order_relaxed) ? 1 : 0,
            g_dlcache[1].real_ok.load(std::memory_order_relaxed),
            g_dlcache[1].real_fail.load(std::memory_order_relaxed),
            g_dlcache[1].suppressed.load(std::memory_order_relaxed),
            g_dlcache[1].pinned.load(std::memory_order_relaxed) ? 1 : 0,
            g_flock_neutralized.load(std::memory_order_relaxed),
            g_flock_enosys_passthrough.load(std::memory_order_relaxed),
            monotonic_ms() / 1000.0);
}

const char *path_basename(const char *p) {
    const char *slash = strrchr(p, '/');
    return slash ? (slash + 1) : p;
}

bool is_milestone(uint64_t n) {
    return n == 1 || n == 100 || n == 1000 || n == 5000 || n == 10000 || (n > 10000 && (n % 10000) == 0);
}

/* ============================================================================
 * Section 2: File Path Redirection (/tmp & /proc/self/exe)
 * ============================================================================ */

const char *redirect_tmp_path(const char *path, char *buf, size_t bufsz) {
    ensure_flags();
    if (g_flags.no_path_redirect || !path) return path;
    if (strncmp(path, "/tmp", 4) == 0 && (path[4] == '\0' || path[4] == '/')) {
        const char *tmp = getenv("QUEST_TMP_DIR");
        if (!tmp || !tmp[0]) tmp = "/data/local/tmp";
        int n = snprintf(buf, bufsz, "%s%s", tmp, path + 4);
        if (n > 0 && static_cast<size_t>(n) < bufsz) {
            return buf;
        }
    }
    return path;
}

/* ============================================================================
 * Section 3: Userspace SysV Semaphore Table (futex-backed via pthread_cond)
 * ============================================================================ */

constexpr int kSemMaxSets = 256;
constexpr int kSemMaxNsems = 64;
constexpr int kSemIdBase = 0x5100; /* 20736 */

struct SemSet {
    bool active = false;
    key_t key = 0;
    int nsems = 0;
    uint32_t gen = 0;
    int vals[kSemMaxNsems]{};
    struct semid_ds ds{};
};

pthread_mutex_t g_sem_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  g_sem_cond = PTHREAD_COND_INITIALIZER;
SemSet          g_sem_sets[kSemMaxSets];
int             g_sem_log_count = 0;

bool sem_try_apply(SemSet &s, const struct sembuf *sops, size_t nsops) {
    int tmp[kSemMaxNsems];
    memcpy(tmp, s.vals, static_cast<size_t>(s.nsems) * sizeof(int));
    for (size_t i = 0; i < nsops; ++i) {
        unsigned short num = sops[i].sem_num;
        short op = sops[i].sem_op;
        if (op > 0) {
            tmp[num] += op;
        } else if (op == 0) {
            if (tmp[num] != 0) return false;
        } else {
            int need = -static_cast<int>(op);
            if (tmp[num] < need) return false;
            tmp[num] -= need;
        }
    }
    memcpy(s.vals, tmp, static_cast<size_t>(s.nsems) * sizeof(int));
    return true;
}

/* ============================================================================
 * Section 4: KGSL ioctl Compatibility & Submission Observation/Gate
 * ============================================================================ */

/* Verified Qualcomm KGSL uAPI ioctl numbers and layouts (AArch64) */
constexpr unsigned long kKgslMagicMask       = 0xff00UL;
constexpr unsigned long kKgslMagic           = 0x0900UL;
constexpr unsigned long kIoctlGpuObjAlloc    = 0xc0300945UL;
constexpr unsigned long kIoctlGpuObjFree     = 0x40200946UL;
constexpr unsigned long kIoctlGpuObjInfo     = 0xc0300947UL;
constexpr unsigned long kIoctlTimestampEvent = 0xc0200933UL;
constexpr unsigned long kIoctlTimelineCreate = 0xc0100958UL;
constexpr unsigned long kIoctlTimelineQuery  = 0xc010095aUL;
constexpr unsigned long kIoctlTimelineSignal = 0x4010095bUL;
constexpr unsigned long kIoctlTimelineDestr  = 0x4004095dUL;
constexpr unsigned long kIoctlSyncFileInfo   = 0xc0383e04UL;

struct kgsl_gpumem_alloc_id_legacy {
    uint32_t id;
    uint32_t flags;
    uint64_t size;
    uint64_t mmapsize;
    uint64_t gpuaddr;
};
static_assert(sizeof(kgsl_gpumem_alloc_id_legacy) == 32, "kgsl_gpumem_alloc_id size");

struct kgsl_gpumem_free_id_legacy {
    uint32_t id;
    uint32_t __pad;
};

struct kgsl_gpumem_get_info_legacy {
    uint64_t gpuaddr;
    uint32_t id;
    uint32_t flags;
    uint64_t size;
    uint64_t mmapsize;
    uint64_t useraddr;
};
static_assert(sizeof(kgsl_gpumem_get_info_legacy) == 40, "kgsl_gpumem_get_info size");

struct kgsl_gpuobj_alloc_uapi {
    uint64_t size;
    uint64_t flags;
    uint64_t va_len;
    uint64_t mmapsize;
    uint32_t id;
    uint32_t metadata_len;
    uint64_t metadata;
};
static_assert(sizeof(kgsl_gpuobj_alloc_uapi) == 48, "kgsl_gpuobj_alloc size");

struct kgsl_gpuobj_free_uapi {
    uint64_t flags;
    uint64_t __priv;
    uint32_t id;
    uint32_t type;
    uint32_t len;
    uint32_t __pad;
};
static_assert(sizeof(kgsl_gpuobj_free_uapi) == 32, "kgsl_gpuobj_free size");

struct kgsl_gpuobj_info_uapi {
    uint64_t gpuaddr;
    uint64_t flags;
    uint64_t size;
    uint64_t va_len;
    uint64_t va_addr;
    uint32_t id;
    uint32_t __pad;
};
static_assert(sizeof(kgsl_gpuobj_info_uapi) == 48, "kgsl_gpuobj_info size");

struct kgsl_waittimestamp_ctxtid_uapi {
    uint32_t context_id;
    uint32_t timestamp;
    uint32_t timeout;
};

struct kgsl_timestamp_event_uapi {
    int32_t  type;
    uint32_t timestamp;
    uint32_t context_id;
    uint32_t __pad;
    void    *priv;
    size_t   len;
};
static_assert(sizeof(kgsl_timestamp_event_uapi) == 32, "kgsl_timestamp_event size");

struct sync_file_info_uapi {
    char     name[32];
    int32_t  status;
    uint32_t flags;
    uint32_t num_fences;
    uint32_t pad;
    uint64_t sync_fence_info;
};
static_assert(sizeof(sync_file_info_uapi) == 56, "sync_file_info size");

struct kgsl_drawctxt_create_uapi {
    uint32_t flags;
    uint32_t drawctxt_id;
};

struct kgsl_drawctxt_destroy_uapi {
    uint32_t drawctxt_id;
};

struct kgsl_command_syncpoint_uapi {
    uint64_t priv;
    uint64_t size;
    uint32_t type;
    uint32_t __pad;
};
static_assert(sizeof(kgsl_command_syncpoint_uapi) == 24, "kgsl_command_syncpoint size");

struct kgsl_gpu_command_uapi {
    uint64_t flags;
    uint64_t cmdlist;
    uint32_t cmdsize;
    uint32_t numcmds;
    uint64_t objlist;
    uint32_t objsize;
    uint32_t numobjs;
    uint64_t synclist;
    uint32_t syncsize;
    uint32_t numsyncs;
    uint32_t context_id;
    uint32_t timestamp;
};
static_assert(sizeof(kgsl_gpu_command_uapi) == 64, "kgsl_gpu_command size");

struct kgsl_timeline_create_uapi {
    uint64_t seqno;
    uint32_t id;
    uint32_t __pad;
};
static_assert(sizeof(kgsl_timeline_create_uapi) == 16, "kgsl_timeline_create size");

struct kgsl_timeline_val_uapi {
    uint64_t seqno;
    uint32_t timeline;
    uint32_t padding;
};
static_assert(sizeof(kgsl_timeline_val_uapi) == 16, "kgsl_timeline_val size");

struct kgsl_timeline_signal_uapi {
    uint64_t timelines;
    uint32_t count;
    uint32_t timelines_size;
};
static_assert(sizeof(kgsl_timeline_signal_uapi) == 16, "kgsl_timeline_signal size");

struct kgsl_cmd_syncpoint_timeline_uapi {
    uint64_t timelines;
    uint32_t count;
    uint32_t timelines_size;
};
static_assert(sizeof(kgsl_cmd_syncpoint_timeline_uapi) == 16, "kgsl_cmd_syncpoint_timeline size");

using ioctl_fn_t = int (*)(int, unsigned long, ...);
std::atomic<ioctl_fn_t> g_real_ioctl{nullptr};

ioctl_fn_t get_real_ioctl() {
    ioctl_fn_t fn = g_real_ioctl.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<ioctl_fn_t>(call_real_dlsym(RTLD_NEXT, "ioctl"));
        if (fn) g_real_ioctl.store(fn, std::memory_order_release);
    }
    return fn;
}

struct RetiredEntry {
    int fd = -1;
    uint32_t ctx = 0;
    uint32_t ts = 0;
    bool valid = false;
};

constexpr int kRetiredSlots = 8;
pthread_mutex_t g_retired_lock = PTHREAD_MUTEX_INITIALIZER;
RetiredEntry    g_retired_cache[kRetiredSlots];
std::atomic<int> g_fence_events_refused{0};
std::atomic<int> g_kgsl_priority{-1};

/* Modular 32-bit KGSL timestamp comparison: true if a <= b */
inline bool ts_le(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) <= 0;
}

void kgsl_note_retired(int fd, uint32_t ctx, uint32_t ts) {
    pthread_mutex_lock(&g_retired_lock);
    int empty = -1;
    for (int i = 0; i < kRetiredSlots; ++i) {
        if (g_retired_cache[i].valid && g_retired_cache[i].fd == fd && g_retired_cache[i].ctx == ctx) {
            if (ts_le(g_retired_cache[i].ts, ts)) {
                g_retired_cache[i].ts = ts;
            }
            pthread_mutex_unlock(&g_retired_lock);
            return;
        }
        if (!g_retired_cache[i].valid && empty < 0) empty = i;
    }
    int slot = (empty >= 0) ? empty : 0;
    g_retired_cache[slot] = {fd, ctx, ts, true};
    pthread_mutex_unlock(&g_retired_lock);
}

bool kgsl_is_retired(int fd, uint32_t ctx, uint32_t ts) {
    pthread_mutex_lock(&g_retired_lock);
    bool hit = false;
    for (int i = 0; i < kRetiredSlots; ++i) {
        if (g_retired_cache[i].valid && g_retired_cache[i].fd == fd && g_retired_cache[i].ctx == ctx) {
            hit = ts_le(ts, g_retired_cache[i].ts);
            break;
        }
    }
    pthread_mutex_unlock(&g_retired_lock);
    return hit;
}

void kgsl_forget_context(int fd, uint32_t ctx) {
    pthread_mutex_lock(&g_retired_lock);
    for (int i = 0; i < kRetiredSlots; ++i) {
        if (g_retired_cache[i].valid && g_retired_cache[i].fd == fd && g_retired_cache[i].ctx == ctx) {
            g_retired_cache[i].valid = false;
        }
    }
    pthread_mutex_unlock(&g_retired_lock);
}

/* KGSL observe & timeline submission gate (ABI interop with libopenvr_api.so) */
thread_local int g_kgsl_observing = 0;
thread_local int g_kgsl_observed = 0;

std::atomic<int>      g_gate_fd{-1};
std::atomic<int>      g_gate_state{0}; /* 0=uninit, 1=ready, -1=unavailable */
std::atomic<uint64_t> g_gate_pending{0};
pthread_mutex_t       g_gate_lock = PTHREAD_MUTEX_INITIALIZER;
uint32_t              g_gate_timeline = 0;
uint64_t              g_gate_next_seq = 2;
uint64_t              g_gate_signaled = 1;

/* ============================================================================
 * Section 5: Engine Logging Echo & Crash / SIGSYS Signal Handlers
 * ============================================================================ */

constexpr int kLogBuckets = 16;
struct LogRepeatSlot {
    uint64_t hash = 0;
    int count = 0;
    int suppressed = 0;
    int64_t last_ns = 0;
};

pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
LogRepeatSlot   g_log_slots[kLogBuckets];
std::atomic<int> g_engine_log_min{-1};

void echo_engine_log(int channel, int severity, const char *msg) {
    ensure_flags();
    if (g_flags.no_engine_log || !msg || !msg[0]) return;

    int min_sev = g_engine_log_min.load(std::memory_order_relaxed);
    if (min_sev < 0) {
        const char *env = getenv("QUEST_ENGINE_LOG_MIN");
        min_sev = (env && env[0]) ? static_cast<int>(strtol(env, nullptr, 10)) : 1;
        g_engine_log_min.store(min_sev, std::memory_order_relaxed);
    }
    if (severity < min_sev) return;

    /* FNV-1a 64-bit hash */
    uint64_t h = (static_cast<uint64_t>(channel) * 31ULL + static_cast<uint64_t>(severity)) ^ 0xcbf29ce484222325ULL;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(msg); *p; ++p) {
        h ^= *p;
        h *= 0x100000001b3ULL;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now_ns = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;

    int suppressed = 0;
    bool emit = true;
    pthread_mutex_lock(&g_log_lock);
    LogRepeatSlot &slot = g_log_slots[h & (kLogBuckets - 1)];
    if (slot.hash != h) {
        slot.hash = h;
        slot.count = 1;
        slot.suppressed = 0;
        slot.last_ns = now_ns;
    } else {
        slot.count++;
        if (slot.count > 2) {
            slot.suppressed++;
            if (now_ns - slot.last_ns >= 10000000000LL) {
                suppressed = slot.suppressed;
                slot.suppressed = 0;
                slot.last_ns = now_ns;
            } else {
                emit = false;
            }
        }
    }
    pthread_mutex_unlock(&g_log_lock);

    if (!emit) return;
    size_t len = strlen(msg);
    bool has_nl = (len > 0 && msg[len - 1] == '\n');
    if (suppressed > 0) {
        fprintf(stderr, has_nl ? "[engine %d/%d] (%d more in 10 s) %s" : "[engine %d/%d] (%d more in 10 s) %s\n",
                channel, severity, suppressed, msg);
    } else {
        fprintf(stderr, has_nl ? "[engine %d/%d] %s" : "[engine %d/%d] %s\n",
                channel, severity, msg);
    }
}

uint8_t g_altstack_buf[65536] __attribute__((aligned(16)));

void on_fatal_signal(int sig, siginfo_t *info, void *uctx) {
    auto *uc = static_cast<ucontext_t *>(uctx);
    void *fault_addr = info ? info->si_addr : nullptr;
    uint64_t pc = uc ? static_cast<uint64_t>(uc->uc_mcontext.pc) : 0;
    fprintf(stderr, "[pico_platform] fatal signal %d (%s), fault address %p, pc=0x%" PRIx64 "\n",
            sig, strsignal(sig), fault_addr, pc);
    if (sig == SIGILL && pc != 0) {
        uint32_t insn = 0;
        memcpy(&insn, reinterpret_cast<const void *>(pc), sizeof(insn));
        fprintf(stderr, "[pico_platform] SIGILL opcode=0x%08x at pc=0x%" PRIx64 "\n", insn, pc);
    }
    void *frames[24];
    int n = backtrace(frames, 24);
    for (int i = 0; i < n; ++i) {
        Dl_info dli;
        if (dladdr(frames[i], &dli) && dli.dli_fname) {
            uintptr_t off = reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(dli.dli_fbase);
            fprintf(stderr, "  #%d %s+0x%" PRIxPTR " (%s)\n",
                    i, path_basename(dli.dli_fname), off, dli.dli_sname ? dli.dli_sname : "?");
        } else {
            fprintf(stderr, "  #%d %p\n", i, frames[i]);
        }
    }
    fflush(stderr);

    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    (void)::sigaction(sig, &dfl, nullptr);
    raise(sig);
}

/* ============================================================================
 * Section 6: Vulkan State Tracking, Memory Budget, Pipeline Cache & Async Pipe
 * ============================================================================ */

/* Clean-room SPIR-V 1.0 vertex shader compiled from:
 *   #version 450
 *   void main() { gl_Position = vec4(0.0, 0.0, 0.0, 0.0); }
 * Validated with Khronos spirv-val --target-env vulkan1.0.
 */
alignas(4) const uint32_t kStandinVertSpirv[] = {
    0x07230203u, 0x00010000u, 0x000d000au, 0x00000014u, 0x00000000u, 0x00020011u,
    0x00000001u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu,
    0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u, 0x0006000fu, 0x00000000u,
    0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000du, 0x00050048u, 0x0000000bu,
    0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u, 0x0000000bu, 0x00000001u,
    0x0000000bu, 0x00000001u, 0x00050048u, 0x0000000bu, 0x00000002u, 0x0000000bu,
    0x00000003u, 0x00050048u, 0x0000000bu, 0x00000003u, 0x0000000bu, 0x00000004u,
    0x00030047u, 0x0000000bu, 0x00000002u, 0x00020013u, 0x00000002u, 0x00030021u,
    0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u,
    0x00000007u, 0x00000006u, 0x00000004u, 0x00040015u, 0x00000008u, 0x00000020u,
    0x00000000u, 0x0004002bu, 0x00000008u, 0x00000009u, 0x00000001u, 0x0004001cu,
    0x0000000au, 0x00000006u, 0x00000009u, 0x0006001eu, 0x0000000bu, 0x00000007u,
    0x00000006u, 0x0000000au, 0x0000000au, 0x00040020u, 0x0000000cu, 0x00000003u,
    0x0000000bu, 0x0004003bu, 0x0000000cu, 0x0000000du, 0x00000003u, 0x00040015u,
    0x0000000eu, 0x00000020u, 0x00000001u, 0x0004002bu, 0x0000000eu, 0x0000000fu,
    0x00000000u, 0x0004002bu, 0x00000006u, 0x00000010u, 0x00000000u, 0x0007002cu,
    0x00000007u, 0x00000011u, 0x00000010u, 0x00000010u, 0x00000010u, 0x00000010u,
    0x00040020u, 0x00000012u, 0x00000003u, 0x00000007u, 0x00050036u, 0x00000002u,
    0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x00050041u,
    0x00000012u, 0x00000013u, 0x0000000du, 0x0000000fu, 0x0003003eu, 0x00000013u,
    0x00000011u, 0x000100fdu, 0x00010038u,
};

/* Core Vulkan function pointers */
std::atomic<PFN_vkGetInstanceProcAddr>                   g_real_gipa{nullptr};
std::atomic<PFN_vkGetDeviceProcAddr>                     g_real_gdpa{nullptr};
std::atomic<PFN_vkCreateInstance>                        g_real_create_instance{nullptr};
std::atomic<PFN_vkEnumerateDeviceExtensionProperties>    g_real_enum_dev_ext{nullptr};
std::atomic<PFN_vkGetPhysicalDeviceProperties>           g_real_get_pd_props{nullptr};
std::atomic<PFN_vkGetPhysicalDeviceMemoryProperties>     g_real_get_pd_mem{nullptr};
std::atomic<PFN_vkGetPhysicalDeviceMemoryProperties2>    g_real_get_pd_mem2{nullptr};
std::atomic<PFN_vkGetPhysicalDeviceMemoryProperties2KHR> g_real_get_pd_mem2_khr{nullptr};
std::atomic<PFN_vkCreateDevice>                          g_real_create_device{nullptr};
std::atomic<VkInstance>                                  g_vk_instance{VK_NULL_HANDLE};

/* Fallback device-level function pointers */
std::atomic<PFN_vkDestroyDevice>          g_real_destroy_device{nullptr};
std::atomic<PFN_vkAllocateMemory>         g_real_alloc_mem{nullptr};
std::atomic<PFN_vkFreeMemory>             g_real_free_mem{nullptr};
std::atomic<PFN_vkCreatePipelineCache>    g_real_create_pcache{nullptr};
std::atomic<PFN_vkDestroyPipelineCache>   g_real_destroy_pcache{nullptr};
std::atomic<PFN_vkGetPipelineCacheData>   g_real_get_pcache_data{nullptr};
std::atomic<PFN_vkMergePipelineCaches>    g_real_merge_pcaches{nullptr};
std::atomic<PFN_vkCreateShaderModule>     g_real_create_module{nullptr};
std::atomic<PFN_vkDestroyShaderModule>    g_real_destroy_module{nullptr};
std::atomic<PFN_vkDestroyPipelineLayout>  g_real_destroy_layout{nullptr};
std::atomic<PFN_vkDestroyRenderPass>      g_real_destroy_rpass{nullptr};
std::atomic<PFN_vkCreateGraphicsPipelines> g_real_create_gfx_pipes{nullptr};
std::atomic<PFN_vkDestroyPipeline>        g_real_destroy_pipe{nullptr};
std::atomic<PFN_vkCmdBindPipeline>        g_real_cmd_bind_pipe{nullptr};
std::atomic<PFN_vkQueueSubmit>            g_real_queue_submit{nullptr};
std::atomic<PFN_vkQueueSubmit2>           g_real_queue_submit2{nullptr};
std::atomic<PFN_vkQueueSubmit2KHR>        g_real_queue_submit2_khr{nullptr};

/* Per-device tracked state */
struct MemAllocNode {
    VkDeviceMemory mem;
    uint64_t size;
    uint32_t heap_idx;
    MemAllocNode *next;
};

constexpr int kAllocBuckets = 4096;
constexpr int kMaxDevices = 16;

struct TrackedDevice {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties mem_props{};
    uint64_t heap_usage[VK_MAX_MEMORY_HEAPS]{};
    MemAllocNode *alloc_buckets[kAllocBuckets]{};

    /* Per-device resolved procs */
    PFN_vkDestroyDevice          fn_destroy_device = nullptr;
    PFN_vkAllocateMemory         fn_alloc_mem = nullptr;
    PFN_vkFreeMemory             fn_free_mem = nullptr;
    PFN_vkCreatePipelineCache    fn_create_pcache = nullptr;
    PFN_vkDestroyPipelineCache   fn_destroy_pcache = nullptr;
    PFN_vkGetPipelineCacheData   fn_get_pcache_data = nullptr;
    PFN_vkMergePipelineCaches    fn_merge_pcaches = nullptr;
    PFN_vkCreateShaderModule     fn_create_module = nullptr;

    /* Shared persistent pipeline cache seed */
    VkPipelineCache seed_cache = VK_NULL_HANDLE;
    bool seed_inited = false;
    bool seed_disabled = false;
    char seed_path[512]{};
};

pthread_mutex_t g_dev_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t g_pcache_lock = PTHREAD_MUTEX_INITIALIZER;
TrackedDevice  *g_devices[kMaxDevices]{};

TrackedDevice *find_device_locked(VkDevice dev) {
    for (int i = 0; i < kMaxDevices; ++i) {
        if (g_devices[i] && g_devices[i]->device == dev) return g_devices[i];
    }
    return nullptr;
}

uint64_t get_phys_heap_usage(VkPhysicalDevice phys, uint32_t heap_idx) {
    uint64_t total = 0;
    pthread_mutex_lock(&g_dev_lock);
    for (int i = 0; i < kMaxDevices; ++i) {
        if (g_devices[i] && g_devices[i]->phys == phys && heap_idx < VK_MAX_MEMORY_HEAPS) {
            total += g_devices[i]->heap_usage[heap_idx];
        }
    }
    pthread_mutex_unlock(&g_dev_lock);
    return total;
}

/* Async pipeline cache disk writer */
struct CacheSnapshot {
    char path[512];
    uint8_t *data;
    size_t size;
};

pthread_mutex_t g_snap_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  g_snap_cond = PTHREAD_COND_INITIALIZER;
CacheSnapshot  *g_snap_pending = nullptr;
bool            g_snap_busy = false;
bool            g_snap_stopping = false;
bool            g_snap_started = false;
pthread_t       g_snap_thread{};

void write_cache_snapshot(const CacheSnapshot *snap) {
    char tmp_path[540];
    snprintf(tmp_path, sizeof(tmp_path), "%s.XXXXXX", snap->path);
    int fd = mkstemp(tmp_path);
    if (fd < 0) return;
    size_t off = 0;
    bool ok = true;
    while (off < snap->size) {
        ssize_t w = write(fd, snap->data + off, snap->size - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(w);
    }
    if (ok) {
        (void)fsync(fd);
    }
    close(fd);
    if (ok) {
        if (rename(tmp_path, snap->path) != 0) {
            unlink(tmp_path);
        }
    } else {
        unlink(tmp_path);
    }
}

void *snapshot_worker_main(void *) {
    pthread_setname_np(pthread_self(), "PicoPipeCache");
    pthread_mutex_lock(&g_snap_lock);
    for (;;) {
        while (!g_snap_pending && !g_snap_stopping) {
            pthread_cond_wait(&g_snap_cond, &g_snap_lock);
        }
        if (!g_snap_pending && g_snap_stopping) break;
        CacheSnapshot *snap = g_snap_pending;
        g_snap_pending = nullptr;
        g_snap_busy = true;
        pthread_mutex_unlock(&g_snap_lock);

        write_cache_snapshot(snap);
        free(snap->data);
        free(snap);

        pthread_mutex_lock(&g_snap_lock);
        g_snap_busy = false;
        pthread_cond_broadcast(&g_snap_cond);
    }
    pthread_mutex_unlock(&g_snap_lock);
    return nullptr;
}

void snapshot_drain_all() {
    pthread_mutex_lock(&g_snap_lock);
    while (g_snap_pending || g_snap_busy) {
        pthread_cond_wait(&g_snap_cond, &g_snap_lock);
    }
    pthread_mutex_unlock(&g_snap_lock);
}

bool pcache_header_compatible(const TrackedDevice *td, const uint8_t *data, size_t size) {
    if (size < 32) return false;
    uint32_t hdr_size = 0, hdr_ver = 0, vendor = 0, device = 0;
    memcpy(&hdr_size, data + 0, 4);
    memcpy(&hdr_ver,  data + 4, 4);
    memcpy(&vendor,   data + 8, 4);
    memcpy(&device,   data + 12, 4);
    if (hdr_size < 32 || hdr_ver != VK_PIPELINE_CACHE_HEADER_VERSION_ONE) return false;
    if (vendor != td->props.vendorID || device != td->props.deviceID) return false;
    return memcmp(data + 16, td->props.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

void pcache_seed_init_locked(TrackedDevice *td) {
    if (td->seed_inited) return;
    td->seed_inited = true;

    const char *dir = getenv("QUEST_PIPELINE_CACHE_DIR");
    if (!dir || !dir[0] || !td->fn_create_pcache || !td->fn_merge_pcaches || !td->fn_get_pcache_data) return;

    (void)mkdir(dir, 0755);
    snprintf(td->seed_path, sizeof(td->seed_path), "%s/pipeline-cache.bin", dir);

    uint8_t *seed_bytes = nullptr;
    size_t seed_size = 0;
    FILE *f = fopen(td->seed_path, "rb");
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) {
            long sz = ftell(f);
            if (sz >= 32 && sz <= (64L << 20)) {
                rewind(f);
                seed_bytes = static_cast<uint8_t *>(malloc(static_cast<size_t>(sz)));
                if (seed_bytes && fread(seed_bytes, 1, static_cast<size_t>(sz), f) == static_cast<size_t>(sz)) {
                    if (pcache_header_compatible(td, seed_bytes, static_cast<size_t>(sz))) {
                        seed_size = static_cast<size_t>(sz);
                    } else {
                        free(seed_bytes);
                        seed_bytes = nullptr;
                    }
                } else {
                    free(seed_bytes);
                    seed_bytes = nullptr;
                }
            }
        }
        fclose(f);
    }

    VkPipelineCacheCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    ci.initialDataSize = seed_size;
    ci.pInitialData = seed_bytes;
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkResult res = td->fn_create_pcache(td->device, &ci, nullptr, &cache);
    free(seed_bytes);
    if (res == VK_SUCCESS) {
        td->seed_cache = cache;
        fprintf(stderr, "[pipeline-cache] shared seed loaded=%zu result=%d\n", seed_size, static_cast<int>(res));
    }
}

void pcache_seed_save_locked(TrackedDevice *td) {
    if (!td->seed_cache || !td->seed_path[0] || !td->fn_get_pcache_data) return;
    size_t sz = 0;
    if (td->fn_get_pcache_data(td->device, td->seed_cache, &sz, nullptr) != VK_SUCCESS) return;
    if (sz < 32 || sz > (64UL << 20)) return;

    auto *buf = static_cast<uint8_t *>(malloc(sz));
    if (!buf) return;
    size_t out_sz = sz;
    if (td->fn_get_pcache_data(td->device, td->seed_cache, &out_sz, buf) != VK_SUCCESS ||
        out_sz > sz || !pcache_header_compatible(td, buf, out_sz)) {
        free(buf);
        return;
    }

    auto *snap = static_cast<CacheSnapshot *>(malloc(sizeof(CacheSnapshot)));
    if (!snap) {
        free(buf);
        return;
    }
    memcpy(snap->path, td->seed_path, sizeof(snap->path));
    snap->data = buf;
    snap->size = out_sz;

    const char *async_env = getenv("QUEST_PIPELINE_CACHE_ASYNC");
    bool sync_mode = (async_env && async_env[0] == '0' && async_env[1] == '\0');
    if (sync_mode) {
        snapshot_drain_all();
        write_cache_snapshot(snap);
        free(snap->data);
        free(snap);
        return;
    }

    pthread_mutex_lock(&g_snap_lock);
    if (!g_snap_started && !g_snap_stopping) {
        if (pthread_create(&g_snap_thread, nullptr, snapshot_worker_main, nullptr) == 0) {
            g_snap_started = true;
        }
    }
    if (g_snap_started && !g_snap_stopping) {
        CacheSnapshot *old = g_snap_pending;
        g_snap_pending = snap;
        pthread_cond_signal(&g_snap_cond);
        pthread_mutex_unlock(&g_snap_lock);
        if (old) {
            free(old->data);
            free(old);
        }
    } else {
        pthread_mutex_unlock(&g_snap_lock);
        write_cache_snapshot(snap);
        free(snap->data);
        free(snap);
    }
}

void pcache_capture_locked(TrackedDevice *td, VkPipelineCache src) {
    pcache_seed_init_locked(td);
    if (!td->seed_cache || !src || src == td->seed_cache || td->seed_disabled) return;
    if (td->fn_merge_pcaches(td->device, td->seed_cache, 1, &src) != VK_SUCCESS) return;
    size_t sz = 0;
    if (td->fn_get_pcache_data(td->device, td->seed_cache, &sz, nullptr) != VK_SUCCESS || sz > (64UL << 20)) {
        td->fn_destroy_pcache(td->device, td->seed_cache, nullptr);
        td->seed_cache = VK_NULL_HANDLE;
        td->seed_disabled = true;
        fprintf(stderr, "[pipeline-cache] shared seed disabled after exceeding export limit\n");
        return;
    }
    pcache_seed_save_locked(td);
}

/* ============================================================================
 * Section 6B: Memory Budget Adjustment (QUEST_GPU_HEAP_MB / MemAvailable)
 * ============================================================================ */

uint64_t read_proc_kb(const char *path, const char *prefix) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[160];
    uint64_t kb = 0;
    size_t plen = strlen(prefix);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, prefix, plen) == 0) {
            kb = strtoull(line + plen, nullptr, 10);
            break;
        }
    }
    fclose(f);
    return kb;
}

pthread_mutex_t g_budget_log_lock = PTHREAD_MUTEX_INITIALIZER;
int             g_budget_log_count = 0;
uint64_t        g_budget_last_logged = 0;

void adjust_memory_properties(VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties2 *props2) {
    ensure_flags();
    if (g_flags.no_mem_budget || !props2) return;

    uint64_t heap_cap = 1024ULL << 20;
    const char *heap_env = getenv("QUEST_GPU_HEAP_MB");
    if (heap_env && heap_env[0]) {
        heap_cap = strtoull(heap_env, nullptr, 10) << 20;
    }

    uint64_t reserve = 1536ULL << 20;
    const char *res_env = getenv("QUEST_MEM_RESERVE_MB");
    if (res_env && res_env[0]) {
        reserve = strtoull(res_env, nullptr, 10) << 20;
    }

    VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget = nullptr;
    for (auto *node = static_cast<VkBaseOutStructure *>(props2->pNext); node; node = node->pNext) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
            budget = reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT *>(node);
            break;
        }
    }

    uint64_t mem_avail = read_proc_kb("/proc/meminfo", "MemAvailable:") << 10;
    uint64_t swap_debt = 0;
    if (env_is_one("QUEST_SWAP_AWARE_BUDGET")) {
        swap_debt = read_proc_kb("/proc/self/status", "VmSwap:") << 10;
    }

    VkPhysicalDeviceMemoryProperties &mp = props2->memoryProperties;
    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
        if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) continue;
        uint64_t orig_size = mp.memoryHeaps[i].size;
        if (mp.memoryHeaps[i].size > heap_cap) {
            mp.memoryHeaps[i].size = heap_cap;
        }
        if (!budget) continue;

        uint64_t orig_budget = budget->heapBudget[i];
        uint64_t tracked = get_phys_heap_usage(phys, i);
        uint64_t usage = (budget->heapUsage[i] > tracked) ? budget->heapUsage[i] : tracked;
        budget->heapUsage[i] = usage;

        uint64_t sys_budget = usage;
        if (mem_avail > reserve) {
            uint64_t headroom = mem_avail - reserve;
            if (headroom > swap_debt) {
                uint64_t net = headroom - swap_debt;
                sys_budget = (UINT64_MAX - usage < net) ? UINT64_MAX : (usage + net);
            }
        }
        uint64_t new_budget = (mp.memoryHeaps[i].size < orig_budget) ? mp.memoryHeaps[i].size : orig_budget;
        if (sys_budget < new_budget) new_budget = sys_budget;
        budget->heapBudget[i] = new_budget;

        pthread_mutex_lock(&g_budget_log_lock);
        uint64_t diff = (new_budget > g_budget_last_logged)
                            ? (new_budget - g_budget_last_logged)
                            : (g_budget_last_logged - new_budget);
        if (g_budget_log_count < 3 || diff > (256ULL << 20)) {
            g_budget_log_count++;
            g_budget_last_logged = new_budget;
            fprintf(stderr,
                    "[pico_platform] GPU heap %u: size %" PRIu64 " -> %" PRIu64 " MB, budget %" PRIu64
                    " -> %" PRIu64 " MB (in use %" PRIu64 " MB, system available %" PRIu64 " MB, swap debt %" PRIu64 " MB)\n",
                    i, orig_size >> 20, mp.memoryHeaps[i].size >> 20,
                    orig_budget >> 20, new_budget >> 20,
                    usage >> 20, mem_avail >> 20, swap_debt >> 20);
        }
        pthread_mutex_unlock(&g_budget_log_lock);
    }
}

/* ============================================================================
 * Section 6C: N1-Fixed Clean-Room Async Graphics Pipeline Compiler (samples >= 1)
 * ============================================================================ */

enum class PipeState : int {
    Empty = 0,
    Queued = 1,
    Compiling = 2,
    Ready = 3,
};

enum class RefKind : int {
    ShaderModule = 0,
    PipelineLayout = 1,
    RenderPass = 2,
    PipelineCache = 3,
};

struct DeferredDestroy {
    VkDevice device;
    uint64_t handle;
    RefKind  kind;
};

struct RefEntry {
    uint64_t handle;
    RefKind  kind;
    int      refcount;
    bool     destroy_requested;
    VkDevice device;
    RefEntry *next;
};

struct ArenaBlock {
    ArenaBlock *next;
    size_t used;
    size_t cap;
};

struct Arena {
    ArenaBlock *head = nullptr;
    bool oom = false;

    void *alloc(size_t sz) {
        size_t aligned = (sz == 0) ? 16 : ((sz + 15) & ~size_t(15));
        if (!head || (head->cap - head->used) < aligned) {
            size_t bcap = (aligned > 4096) ? aligned : 4096;
            auto *blk = static_cast<ArenaBlock *>(malloc(sizeof(ArenaBlock) + bcap));
            if (!blk) {
                oom = true;
                return nullptr;
            }
            blk->next = head;
            blk->used = 0;
            blk->cap = bcap;
            head = blk;
        }
        uint8_t *base = reinterpret_cast<uint8_t *>(head) + sizeof(ArenaBlock);
        void *ptr = base + head->used;
        head->used += aligned;
        memset(ptr, 0, aligned);
        return ptr;
    }

    void *dup(const void *src, size_t sz) {
        if (!src || sz == 0) return nullptr;
        void *p = alloc(sz);
        if (p) memcpy(p, src, sz);
        return p;
    }

    void release() {
        while (head) {
            ArenaBlock *n = head->next;
            free(head);
            head = n;
        }
        oom = false;
    }
};

struct AsyncPipeJob {
    VkPipeline standin = VK_NULL_HANDLE;
    std::atomic<VkPipeline> real_pipe{VK_NULL_HANDLE};
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;

    PipeState state = PipeState::Empty;
    bool cancelled = false;
    bool in_hot_queue = false;
    std::atomic<int> hot{0};
    std::atomic<uint32_t> standin_binds{0};

    uint32_t seq_id = 0;
    double create_ms = 0.0;
    double first_bind_ms = 0.0;
    char desc[192]{};

    AsyncPipeJob *q_prev = nullptr;
    AsyncPipeJob *q_next = nullptr;
    AsyncPipeJob *free_next = nullptr;

    Arena arena;
    VkGraphicsPipelineCreateInfo ci{};

    uint64_t ref_handles[8]{};
    RefKind  ref_kinds[8]{};
    int      ref_count = 0;
};

constexpr size_t kPipeTableSize = 65536; /* Power of 2, open addressing */
constexpr uint64_t kTombstoneKey = ~0ULL;

struct PipeTableSlot {
    std::atomic<uint64_t> key{0};
    std::atomic<AsyncPipeJob *> val{nullptr};
};

struct StandinModuleEntry {
    VkDevice device = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE;
};

constexpr int kRefBuckets = 1024;
constexpr int kMaxAsyncWorkers = 8;

struct AsyncPipeState {
    bool configured = false;
    int mode = 1;       /* 0=disabled/census, 1=scene-async (samples>=1 with ztest=1 or samples>1), 2=all-async */
    int num_threads = 4;
    int nice_val = 4;
    int gate_ms = 2000;
    uint64_t gate_ticks = 0;

    std::atomic<uint64_t> last_frame_tick{0};
    std::atomic<uint32_t> create_seq{0};
    std::atomic<uint32_t> live_count{0};
    std::atomic<int>      active_refs{0};
    std::atomic<uint64_t> total_standin_binds{0};

    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t  work_cond = PTHREAD_COND_INITIALIZER;
    pthread_cond_t  done_cond = PTHREAD_COND_INITIALIZER;

    AsyncPipeJob *hot_head = nullptr;
    AsyncPipeJob *hot_tail = nullptr;
    AsyncPipeJob *cold_head = nullptr;
    AsyncPipeJob *cold_tail = nullptr;
    AsyncPipeJob *free_list = nullptr;

    int workers_started = 0;
    int workers_active = 0;
    bool shutting_down = false;
    bool disabled_stale = false;
    uint32_t table_used = 0;

    /* Stats */
    uint32_t st_async = 0;
    uint32_t st_ready = 0;
    uint32_t st_failed = 0;
    uint32_t st_cancelled = 0;
    uint32_t st_queued = 0;
    uint32_t st_max_queue = 0;
    uint32_t st_promoted = 0;
    uint32_t st_deferred = 0;
    uint32_t st_sync = 0;
    double   st_sync_ms = 0.0;
    double   st_compile_ms = 0.0;
    double   st_max_compile_ms = 0.0;
    double   st_max_latency_ms = 0.0;
    double   st_max_missing_ms = 0.0;
    uint32_t st_missing_count = 0;
    uint32_t st_last_summary_done = 0;

    StandinModuleEntry standins[kMaxDevices]{};
    RefEntry *ref_buckets[kRefBuckets]{};
};

AsyncPipeState g_async;
PipeTableSlot g_async_table[kPipeTableSize];
constexpr uint32_t kMaxMissingSamples = 4096;
float g_async_missing_samples[kMaxMissingSamples];

inline size_t pipe_hash(uint64_t k) {
    return static_cast<size_t>((k * 0x9e3779b97f4a7c15ULL) >> 48);
}

AsyncPipeJob *pipe_table_find(VkPipeline key) {
    uint64_t k = reinterpret_cast<uint64_t>(key);
    if (k == 0 || k == kTombstoneKey) return nullptr;
    size_t idx = pipe_hash(k);
    for (size_t step = 0; step < kPipeTableSize; ++step) {
        size_t pos = (idx + step) & (kPipeTableSize - 1);
        uint64_t cur = g_async_table[pos].key.load(std::memory_order_acquire);
        if (cur == k) return g_async_table[pos].val.load(std::memory_order_acquire);
        if (cur == 0) return nullptr;
    }
    return nullptr;
}

bool pipe_table_insert_locked(VkPipeline key, AsyncPipeJob *job) {
    uint64_t k = reinterpret_cast<uint64_t>(key);
    if (k == 0 || k == kTombstoneKey) return false;
    size_t idx = pipe_hash(k);
    size_t first_tomb = kPipeTableSize;
    for (size_t step = 0; step < kPipeTableSize; ++step) {
        size_t pos = (idx + step) & (kPipeTableSize - 1);
        uint64_t cur = g_async_table[pos].key.load(std::memory_order_relaxed);
        if (cur == k) {
            return false; /* Stale handle collision */
        }
        if (cur == kTombstoneKey) {
            if (first_tomb == kPipeTableSize) first_tomb = pos;
            continue;
        }
        if (cur == 0) {
            size_t dst = (first_tomb != kPipeTableSize) ? first_tomb : pos;
            if (dst == pos) {
                if (g_async.table_used >= (kPipeTableSize / 2)) return false;
                g_async.table_used++;
            }
            g_async_table[dst].val.store(job, std::memory_order_release);
            g_async_table[dst].key.store(k, std::memory_order_release);
            g_async.live_count.fetch_add(1, std::memory_order_release);
            return true;
        }
    }
    return false;
}

AsyncPipeJob *pipe_table_remove_locked(VkPipeline key) {
    uint64_t k = reinterpret_cast<uint64_t>(key);
    if (k == 0 || k == kTombstoneKey) return nullptr;
    size_t idx = pipe_hash(k);
    for (size_t step = 0; step < kPipeTableSize; ++step) {
        size_t pos = (idx + step) & (kPipeTableSize - 1);
        uint64_t cur = g_async_table[pos].key.load(std::memory_order_relaxed);
        if (cur == k) {
            AsyncPipeJob *job = g_async_table[pos].val.load(std::memory_order_relaxed);
            g_async_table[pos].val.store(nullptr, std::memory_order_release);
            g_async_table[pos].key.store(kTombstoneKey, std::memory_order_release);
            g_async.live_count.fetch_sub(1, std::memory_order_release);
            return job;
        }
        if (cur == 0) return nullptr;
    }
    return nullptr;
}

void queue_push_back_locked(AsyncPipeJob *&head, AsyncPipeJob *&tail, AsyncPipeJob *job) {
    job->q_prev = tail;
    job->q_next = nullptr;
    if (tail) tail->q_next = job;
    else head = job;
    tail = job;
}

void queue_unlink_locked(AsyncPipeJob *job) {
    AsyncPipeJob *&head = job->in_hot_queue ? g_async.hot_head : g_async.cold_head;
    AsyncPipeJob *&tail = job->in_hot_queue ? g_async.hot_tail : g_async.cold_tail;
    if (job->q_prev) job->q_prev->q_next = job->q_next;
    else if (head == job) head = job->q_next;
    if (job->q_next) job->q_next->q_prev = job->q_prev;
    else if (tail == job) tail = job->q_prev;
    job->q_prev = nullptr;
    job->q_next = nullptr;
}

bool ref_add_locked(AsyncPipeJob *job, uint64_t handle, RefKind kind) {
    if (handle == 0) return true;
    if (job->ref_count >= 8) return false;
    size_t b = (handle >> 4) & (kRefBuckets - 1);
    RefEntry *e = g_async.ref_buckets[b];
    while (e) {
        if (e->handle == handle && e->kind == kind) break;
        e = e->next;
    }
    if (!e) {
        e = static_cast<RefEntry *>(calloc(1, sizeof(RefEntry)));
        if (!e) return false;
        e->handle = handle;
        e->kind = kind;
        e->device = job->device;
        e->next = g_async.ref_buckets[b];
        g_async.ref_buckets[b] = e;
        g_async.active_refs.fetch_add(1, std::memory_order_release);
    }
    e->refcount++;
    job->ref_handles[job->ref_count] = handle;
    job->ref_kinds[job->ref_count] = kind;
    job->ref_count++;
    return true;
}

int ref_release_locked(AsyncPipeJob *job, DeferredDestroy *out, int max_out) {
    int count = 0;
    for (int i = 0; i < job->ref_count; ++i) {
        uint64_t h = job->ref_handles[i];
        RefKind k = job->ref_kinds[i];
        size_t b = (h >> 4) & (kRefBuckets - 1);
        RefEntry **pp = &g_async.ref_buckets[b];
        while (*pp) {
            RefEntry *e = *pp;
            if (e->handle == h && e->kind == k) {
                e->refcount--;
                if (e->refcount <= 0) {
                    if (e->destroy_requested && count < max_out) {
                        out[count++] = {e->device, e->handle, e->kind};
                    }
                    *pp = e->next;
                    free(e);
                    g_async.active_refs.fetch_sub(1, std::memory_order_release);
                }
                break;
            }
            pp = &e->next;
        }
    }
    job->ref_count = 0;
    return count;
}

void run_deferred_destroys(const DeferredDestroy *list, int n) {
    for (int i = 0; i < n; ++i) {
        const auto &d = list[i];
        if (d.kind == RefKind::ShaderModule) {
            auto fn = g_real_destroy_module.load(std::memory_order_acquire);
            if (fn) fn(d.device, reinterpret_cast<VkShaderModule>(d.handle), nullptr);
        } else if (d.kind == RefKind::PipelineLayout) {
            auto fn = g_real_destroy_layout.load(std::memory_order_acquire);
            if (fn) fn(d.device, reinterpret_cast<VkPipelineLayout>(d.handle), nullptr);
        } else if (d.kind == RefKind::RenderPass) {
            auto fn = g_real_destroy_rpass.load(std::memory_order_acquire);
            if (fn) fn(d.device, reinterpret_cast<VkRenderPass>(d.handle), nullptr);
        } else if (d.kind == RefKind::PipelineCache) {
            auto fn = g_real_destroy_pcache.load(std::memory_order_acquire);
            if (fn) fn(d.device, reinterpret_cast<VkPipelineCache>(d.handle), nullptr);
        }
    }
}

bool defer_if_referenced(uint64_t handle, RefKind kind, const VkAllocationCallbacks *alloc) {
    if (handle == 0) return false;
    if (g_async.active_refs.load(std::memory_order_acquire) == 0) return false;

    pthread_mutex_lock(&g_async.lock);
    size_t b = (handle >> 4) & (kRefBuckets - 1);
    auto find_ref = [&]() -> RefEntry * {
        for (RefEntry *e = g_async.ref_buckets[b]; e; e = e->next) {
            if (e->handle == handle && e->kind == kind) return e;
        }
        return nullptr;
    };

    RefEntry *e = find_ref();
    if (!e) {
        pthread_mutex_unlock(&g_async.lock);
        return false;
    }
    if (alloc == nullptr) {
        e->destroy_requested = true;
        g_async.st_deferred++;
        pthread_mutex_unlock(&g_async.lock);
        return true;
    }
    /* Custom allocator provided: wait for async worker to release handle */
    while (find_ref() != nullptr) {
        pthread_cond_wait(&g_async.done_cond, &g_async.lock);
    }
    pthread_mutex_unlock(&g_async.lock);
    return false;
}

/* Safe pNext chain deep-copy for VkGraphicsPipelineCreateInfo and sub-structs.
 * Sets *unsupported_stype on any unrecognized sType so caller falls back to sync. */
const void *copy_pnext_chain(Arena &arena, const void *pnext, uint32_t *unsupported_stype) {
    if (!pnext) return nullptr;
    const auto *src = static_cast<const VkBaseInStructure *>(pnext);
    switch (src->sType) {
        case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO:
            /* Output-only struct: strip from async worker copy */
            return copy_pnext_chain(arena, src->pNext, unsupported_stype);

        case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
            const auto *s = reinterpret_cast<const VkPipelineRenderingCreateInfo *>(src);
            auto *d = static_cast<VkPipelineRenderingCreateInfo *>(arena.alloc(sizeof(VkPipelineRenderingCreateInfo)));
            if (!d) return nullptr;
            *d = *s;
            if (s->colorAttachmentCount > 0 && s->pColorAttachmentFormats) {
                d->pColorAttachmentFormats = static_cast<const VkFormat *>(
                    arena.dup(s->pColorAttachmentFormats, s->colorAttachmentCount * sizeof(VkFormat)));
            } else {
                d->pColorAttachmentFormats = nullptr;
            }
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR: {
            const auto *s = reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfoKHR *>(src);
            auto *d = static_cast<VkPipelineVertexInputDivisorStateCreateInfoKHR *>(
                arena.alloc(sizeof(VkPipelineVertexInputDivisorStateCreateInfoKHR)));
            if (!d) return nullptr;
            *d = *s;
            if (s->vertexBindingDivisorCount > 0 && s->pVertexBindingDivisors) {
                d->pVertexBindingDivisors = static_cast<const VkVertexInputBindingDivisorDescriptionKHR *>(
                    arena.dup(s->pVertexBindingDivisors,
                              s->vertexBindingDivisorCount * sizeof(VkVertexInputBindingDivisorDescriptionKHR)));
            } else {
                d->pVertexBindingDivisors = nullptr;
            }
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT: {
            const auto *s = reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT *>(src);
            auto *d = static_cast<VkPipelineRasterizationDepthClipStateCreateInfoEXT *>(
                arena.alloc(sizeof(VkPipelineRasterizationDepthClipStateCreateInfoEXT)));
            if (!d) return nullptr;
            *d = *s;
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT: {
            const auto *s = reinterpret_cast<const VkPipelineRasterizationLineStateCreateInfoEXT *>(src);
            auto *d = static_cast<VkPipelineRasterizationLineStateCreateInfoEXT *>(
                arena.alloc(sizeof(VkPipelineRasterizationLineStateCreateInfoEXT)));
            if (!d) return nullptr;
            *d = *s;
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT: {
            const auto *s = reinterpret_cast<const VkPipelineRasterizationConservativeStateCreateInfoEXT *>(src);
            auto *d = static_cast<VkPipelineRasterizationConservativeStateCreateInfoEXT *>(
                arena.alloc(sizeof(VkPipelineRasterizationConservativeStateCreateInfoEXT)));
            if (!d) return nullptr;
            *d = *s;
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT: {
            const auto *s = reinterpret_cast<const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT *>(src);
            auto *d = static_cast<VkPipelineRasterizationProvokingVertexStateCreateInfoEXT *>(
                arena.alloc(sizeof(VkPipelineRasterizationProvokingVertexStateCreateInfoEXT)));
            if (!d) return nullptr;
            *d = *s;
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR: {
            const auto *s = reinterpret_cast<const VkPipelineFragmentShadingRateStateCreateInfoKHR *>(src);
            auto *d = static_cast<VkPipelineFragmentShadingRateStateCreateInfoKHR *>(
                arena.alloc(sizeof(VkPipelineFragmentShadingRateStateCreateInfoKHR)));
            if (!d) return nullptr;
            *d = *s;
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR: {
            const auto *s = reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR *>(src);
            auto *d = static_cast<VkPipelineCreateFlags2CreateInfoKHR *>(
                arena.alloc(sizeof(VkPipelineCreateFlags2CreateInfoKHR)));
            if (!d) return nullptr;
            *d = *s;
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT: {
            const auto *s = reinterpret_cast<const VkPipelineRobustnessCreateInfoEXT *>(src);
            auto *d = static_cast<VkPipelineRobustnessCreateInfoEXT *>(
                arena.alloc(sizeof(VkPipelineRobustnessCreateInfoEXT)));
            if (!d) return nullptr;
            *d = *s;
            d->pNext = copy_pnext_chain(arena, s->pNext, unsupported_stype);
            return d;
        }

        default:
            if (unsupported_stype && *unsupported_stype == 0) {
                *unsupported_stype = static_cast<uint32_t>(src->sType);
            }
            return nullptr;
    }
}

bool has_dynamic_state(const VkPipelineDynamicStateCreateInfo *dyn, VkDynamicState target) {
    if (!dyn || !dyn->pDynamicStates) return false;
    for (uint32_t i = 0; i < dyn->dynamicStateCount; ++i) {
        if (dyn->pDynamicStates[i] == target) return true;
    }
    return false;
}

bool deep_copy_pipeline_ci(Arena &arena, const VkGraphicsPipelineCreateInfo &src,
                           VkGraphicsPipelineCreateInfo &dst, uint32_t *unsupported_stype) {
    dst = src;
    dst.pNext = copy_pnext_chain(arena, src.pNext, unsupported_stype);
    if (*unsupported_stype || arena.oom) return false;

    /* Stages */
    if (src.stageCount > 0 && src.pStages) {
        auto *stages = static_cast<VkPipelineShaderStageCreateInfo *>(
            arena.alloc(src.stageCount * sizeof(VkPipelineShaderStageCreateInfo)));
        if (!stages) return false;
        for (uint32_t i = 0; i < src.stageCount; ++i) {
            stages[i] = src.pStages[i];
            stages[i].pNext = copy_pnext_chain(arena, src.pStages[i].pNext, unsupported_stype);
            if (src.pStages[i].pName) {
                stages[i].pName = static_cast<const char *>(
                    arena.dup(src.pStages[i].pName, strlen(src.pStages[i].pName) + 1));
            }
            if (src.pStages[i].pSpecializationInfo) {
                const auto *si = src.pStages[i].pSpecializationInfo;
                auto *dsi = static_cast<VkSpecializationInfo *>(arena.alloc(sizeof(VkSpecializationInfo)));
                if (dsi) {
                    *dsi = *si;
                    if (si->mapEntryCount > 0 && si->pMapEntries) {
                        dsi->pMapEntries = static_cast<const VkSpecializationMapEntry *>(
                            arena.dup(si->pMapEntries, si->mapEntryCount * sizeof(VkSpecializationMapEntry)));
                    } else {
                        dsi->pMapEntries = nullptr;
                    }
                    if (si->dataSize > 0 && si->pData) {
                        dsi->pData = arena.dup(si->pData, si->dataSize);
                    } else {
                        dsi->pData = nullptr;
                    }
                }
                stages[i].pSpecializationInfo = dsi;
            }
        }
        dst.pStages = stages;
    }

    /* Vertex input */
    if (src.pVertexInputState && !has_dynamic_state(src.pDynamicState, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT)) {
        auto *vi = static_cast<VkPipelineVertexInputStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineVertexInputStateCreateInfo)));
        if (vi) {
            *vi = *src.pVertexInputState;
            vi->pNext = copy_pnext_chain(arena, src.pVertexInputState->pNext, unsupported_stype);
            if (vi->vertexBindingDescriptionCount > 0 && vi->pVertexBindingDescriptions) {
                vi->pVertexBindingDescriptions = static_cast<const VkVertexInputBindingDescription *>(
                    arena.dup(vi->pVertexBindingDescriptions,
                              vi->vertexBindingDescriptionCount * sizeof(VkVertexInputBindingDescription)));
            } else {
                vi->pVertexBindingDescriptions = nullptr;
            }
            if (vi->vertexAttributeDescriptionCount > 0 && vi->pVertexAttributeDescriptions) {
                vi->pVertexAttributeDescriptions = static_cast<const VkVertexInputAttributeDescription *>(
                    arena.dup(vi->pVertexAttributeDescriptions,
                              vi->vertexAttributeDescriptionCount * sizeof(VkVertexInputAttributeDescription)));
            } else {
                vi->pVertexAttributeDescriptions = nullptr;
            }
        }
        dst.pVertexInputState = vi;
    } else {
        dst.pVertexInputState = nullptr;
    }

    /* Input assembly */
    if (src.pInputAssemblyState) {
        auto *ia = static_cast<VkPipelineInputAssemblyStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineInputAssemblyStateCreateInfo)));
        if (ia) {
            *ia = *src.pInputAssemblyState;
            ia->pNext = copy_pnext_chain(arena, src.pInputAssemblyState->pNext, unsupported_stype);
        }
        dst.pInputAssemblyState = ia;
    }

    /* Tessellation */
    if (src.pTessellationState) {
        auto *ts = static_cast<VkPipelineTessellationStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineTessellationStateCreateInfo)));
        if (ts) {
            *ts = *src.pTessellationState;
            ts->pNext = copy_pnext_chain(arena, src.pTessellationState->pNext, unsupported_stype);
        }
        dst.pTessellationState = ts;
    }

    /* Viewport */
    if (src.pViewportState) {
        auto *vp = static_cast<VkPipelineViewportStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineViewportStateCreateInfo)));
        if (vp) {
            *vp = *src.pViewportState;
            vp->pNext = copy_pnext_chain(arena, src.pViewportState->pNext, unsupported_stype);
            if (!has_dynamic_state(src.pDynamicState, VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) &&
                !has_dynamic_state(src.pDynamicState, VK_DYNAMIC_STATE_VIEWPORT) &&
                vp->viewportCount > 0 && vp->pViewports) {
                vp->pViewports = static_cast<const VkViewport *>(
                    arena.dup(vp->pViewports, vp->viewportCount * sizeof(VkViewport)));
            } else {
                vp->pViewports = nullptr;
            }
            if (!has_dynamic_state(src.pDynamicState, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT) &&
                !has_dynamic_state(src.pDynamicState, VK_DYNAMIC_STATE_SCISSOR) &&
                vp->scissorCount > 0 && vp->pScissors) {
                vp->pScissors = static_cast<const VkRect2D *>(
                    arena.dup(vp->pScissors, vp->scissorCount * sizeof(VkRect2D)));
            } else {
                vp->pScissors = nullptr;
            }
        }
        dst.pViewportState = vp;
    }

    /* Rasterization */
    if (src.pRasterizationState) {
        auto *rs = static_cast<VkPipelineRasterizationStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineRasterizationStateCreateInfo)));
        if (rs) {
            *rs = *src.pRasterizationState;
            rs->pNext = copy_pnext_chain(arena, src.pRasterizationState->pNext, unsupported_stype);
        }
        dst.pRasterizationState = rs;
    }

    /* Multisample */
    if (src.pMultisampleState) {
        auto *ms = static_cast<VkPipelineMultisampleStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineMultisampleStateCreateInfo)));
        if (ms) {
            *ms = *src.pMultisampleState;
            ms->pNext = copy_pnext_chain(arena, src.pMultisampleState->pNext, unsupported_stype);
            if (ms->pSampleMask) {
                uint32_t words = (static_cast<uint32_t>(ms->rasterizationSamples) + 31U) / 32U;
                if (words == 0) words = 1;
                ms->pSampleMask = static_cast<const VkSampleMask *>(
                    arena.dup(ms->pSampleMask, words * sizeof(VkSampleMask)));
            }
        }
        dst.pMultisampleState = ms;
    }

    /* Depth/stencil */
    if (src.pDepthStencilState) {
        auto *ds = static_cast<VkPipelineDepthStencilStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineDepthStencilStateCreateInfo)));
        if (ds) {
            *ds = *src.pDepthStencilState;
            ds->pNext = copy_pnext_chain(arena, src.pDepthStencilState->pNext, unsupported_stype);
        }
        dst.pDepthStencilState = ds;
    }

    /* Color blend */
    if (src.pColorBlendState) {
        auto *cb = static_cast<VkPipelineColorBlendStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineColorBlendStateCreateInfo)));
        if (cb) {
            *cb = *src.pColorBlendState;
            cb->pNext = copy_pnext_chain(arena, src.pColorBlendState->pNext, unsupported_stype);
            if (cb->attachmentCount > 0 && cb->pAttachments) {
                cb->pAttachments = static_cast<const VkPipelineColorBlendAttachmentState *>(
                    arena.dup(cb->pAttachments,
                              cb->attachmentCount * sizeof(VkPipelineColorBlendAttachmentState)));
            } else {
                cb->pAttachments = nullptr;
            }
        }
        dst.pColorBlendState = cb;
    }

    /* Dynamic state */
    if (src.pDynamicState) {
        auto *dy = static_cast<VkPipelineDynamicStateCreateInfo *>(
            arena.alloc(sizeof(VkPipelineDynamicStateCreateInfo)));
        if (dy) {
            *dy = *src.pDynamicState;
            dy->pNext = copy_pnext_chain(arena, src.pDynamicState->pNext, unsupported_stype);
            if (dy->dynamicStateCount > 0 && dy->pDynamicStates) {
                dy->pDynamicStates = static_cast<const VkDynamicState *>(
                    arena.dup(dy->pDynamicStates, dy->dynamicStateCount * sizeof(VkDynamicState)));
            } else {
                dy->pDynamicStates = nullptr;
            }
        }
        dst.pDynamicState = dy;
    }

    return (*unsupported_stype == 0 && !arena.oom);
}

double compute_missing_p99_locked() {
    uint32_t n = g_async.st_missing_count;
    if (n == 0) return 0.0;
    if (n > kMaxMissingSamples) n = kMaxMissingSamples;
    float tmp[kMaxMissingSamples];
    memcpy(tmp, g_async_missing_samples, n * sizeof(float));
    /* Insertion/heap partial selection or simple shell sort (n <= 4096, called rarely) */
    for (uint32_t gap = n / 2; gap > 0; gap /= 2) {
        for (uint32_t i = gap; i < n; ++i) {
            float v = tmp[i];
            uint32_t j = i;
            while (j >= gap && tmp[j - gap] > v) {
                tmp[j] = tmp[j - gap];
                j -= gap;
            }
            tmp[j] = v;
        }
    }
    uint32_t idx = (n * 99U) / 100U;
    if (idx >= n) idx = n - 1;
    return static_cast<double>(tmp[idx]);
}

void async_log_summary_locked(const char *tag) {
    double p99_missing_ms = compute_missing_p99_locked();
    fprintf(stderr,
            "[async-pipeline] summary(%s) creates=%u async=%u ready=%u failed=%u cancelled=%u "
            "queued=%u max_queue=%u promoted=%u standin_binds=%" PRIu64
            " compile_ms=%.0f max_compile_ms=%.1f max_latency_ms=%.1f "
            "p99_missing_ms=%.1f max_missing_ms=%.1f missing_samples=%u "
            "deferred=%u sync=%u sync_ms=%.0f flock_neutralized=%" PRIu64 " t=%.3f\n",
            tag, g_async.create_seq.load(std::memory_order_relaxed),
            g_async.st_async, g_async.st_ready, g_async.st_failed, g_async.st_cancelled,
            g_async.st_queued, g_async.st_max_queue, g_async.st_promoted,
            g_async.total_standin_binds.load(std::memory_order_relaxed),
            g_async.st_compile_ms, g_async.st_max_compile_ms,
            g_async.st_max_latency_ms, p99_missing_ms, g_async.st_max_missing_ms,
            g_async.st_missing_count,
            g_async.st_deferred, g_async.st_sync, g_async.st_sync_ms,
            g_flock_neutralized.load(std::memory_order_relaxed),
            monotonic_ms() / 1000.0);
    log_dlopen_cache_stats(tag);
}

void *async_worker_main(void *arg) {
    int id = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    char tname[16];
    snprintf(tname, sizeof(tname), "PicoPipe%d", id);
    pthread_setname_np(pthread_self(), tname);
    int pr = setpriority(PRIO_PROCESS, 0, g_async.nice_val);
    fprintf(stderr, "[async-pipeline] worker=%d tid=%ld setpriority=%d nice=%d\n",
            id, raw_syscall6(SYS_gettid), pr, g_async.nice_val);

    for (;;) {
        pthread_mutex_lock(&g_async.lock);
        while (!g_async.hot_head && !g_async.cold_head && !g_async.shutting_down) {
            pthread_cond_wait(&g_async.work_cond, &g_async.lock);
        }
        if (g_async.shutting_down && !g_async.hot_head && !g_async.cold_head) {
            pthread_mutex_unlock(&g_async.lock);
            break;
        }
        /* Always pop hot=1 (visible/bound) jobs ahead of unvisited cold prefetched
         * pipelines; within hot, earliest first_bind_ms goes first to minimize
         * max_missing_ms and prevent starvation. */
        AsyncPipeJob *job = g_async.hot_head ? g_async.hot_head : g_async.cold_head;
        bool was_hot = job->in_hot_queue || (job->hot.load(std::memory_order_acquire) != 0);
        queue_unlink_locked(job);
        if (g_async.st_queued > 0) g_async.st_queued--;
        job->state = PipeState::Compiling;
        g_async.workers_active++;
        pthread_mutex_unlock(&g_async.lock);

        double t0 = monotonic_ms();
        VkPipeline compiled = VK_NULL_HANDLE;
        auto create_fn = g_real_create_gfx_pipes.load(std::memory_order_acquire);
        VkResult res = create_fn
                           ? create_fn(job->device, job->cache, 1, &job->ci, nullptr, &compiled)
                           : VK_ERROR_INITIALIZATION_FAILED;
        double t1 = monotonic_ms();
        double compile_ms = t1 - t0;

        DeferredDestroy deferred[8];
        int deferred_n = 0;
        VkPipeline destroy_orphan = VK_NULL_HANDLE;
        VkDevice orphan_dev = job->device;
        uint32_t seq_id = job->seq_id;
        uint32_t binds = job->standin_binds.load(std::memory_order_relaxed);
        double latency_ms = t1 - job->create_ms;
        double missing_ms = 0.0;
        bool was_cancelled = false;
        uint32_t rem_q = 0;

        pthread_mutex_lock(&g_async.lock);
        if (job->first_bind_ms > 0.0 && t1 > job->first_bind_ms) {
            missing_ms = t1 - job->first_bind_ms;
        }
        deferred_n = ref_release_locked(job, deferred, 8);
        job->arena.release();
        g_async.workers_active--;

        if (job->cancelled) {
            was_cancelled = true;
            g_async.st_cancelled++;
            destroy_orphan = compiled;
            job->state = PipeState::Empty;
            job->standin = VK_NULL_HANDLE;
            job->real_pipe.store(VK_NULL_HANDLE, std::memory_order_release);
            job->free_next = g_async.free_list;
            g_async.free_list = job;
        } else if (res == VK_SUCCESS && compiled != VK_NULL_HANDLE) {
            job->real_pipe.store(compiled, std::memory_order_release);
            job->state = PipeState::Ready;
            g_async.st_ready++;
            g_async.st_compile_ms += compile_ms;
            if (compile_ms > g_async.st_max_compile_ms) g_async.st_max_compile_ms = compile_ms;
            if (latency_ms > g_async.st_max_latency_ms) g_async.st_max_latency_ms = latency_ms;
            if (missing_ms > g_async.st_max_missing_ms) g_async.st_max_missing_ms = missing_ms;
            if (missing_ms > 0.0) {
                uint32_t idx = g_async.st_missing_count % kMaxMissingSamples;
                g_async_missing_samples[idx] = static_cast<float>(missing_ms);
                g_async.st_missing_count++;
            }
        } else {
            g_async.st_failed++;
            job->state = PipeState::Ready; /* Keep stand-in bound rather than crashing */
        }
        rem_q = g_async.st_queued;
        uint32_t done_total = g_async.st_ready + g_async.st_failed;
        bool log_periodic = (done_total > 0 && (done_total % 50) == 0);
        bool log_drain = (rem_q == 0 && g_async.workers_active == 0 && done_total > g_async.st_last_summary_done);
        if (log_periodic) {
            g_async.st_last_summary_done = done_total;
            async_log_summary_locked("periodic");
        } else if (log_drain) {
            g_async.st_last_summary_done = done_total;
            async_log_summary_locked("drain");
        }
        pthread_cond_broadcast(&g_async.done_cond);
        pthread_mutex_unlock(&g_async.lock);

        if (destroy_orphan != VK_NULL_HANDLE) {
            auto destroy_fn = g_real_destroy_pipe.load(std::memory_order_acquire);
            if (destroy_fn) destroy_fn(orphan_dev, destroy_orphan, nullptr);
        }
        if (deferred_n > 0) run_deferred_destroys(deferred, deferred_n);

        if (seq_id <= 150 || compile_ms >= 20.0 || res != VK_SUCCESS) {
            fprintf(stderr,
                    "[async-pipeline] ready=%u worker=%d result=%d cancelled=%d hot=%d "
                    "compile_ms=%.1f latency_ms=%.1f standin_binds=%u missing_ms=%.1f queue=%u t=%.3f\n",
                    seq_id, id, static_cast<int>(res), was_cancelled ? 1 : 0, was_hot ? 1 : 0,
                    compile_ms, latency_ms, binds, missing_ms, rem_q, t1 / 1000.0);
        }
    }
    return nullptr;
}

void async_configure_locked() {
    if (g_async.configured) return;
    g_async.configured = true;
    ensure_flags();

    if (g_flags.no_async_pipe) {
        g_async.mode = 0;
    } else {
        const char *m = getenv("QUEST_ASYNC_PIPELINES");
        g_async.mode = (m && m[0]) ? static_cast<int>(strtol(m, nullptr, 10)) : 1;
    }
    g_async.num_threads = 4; /* S3.1 default: 4 async compiler workers on SM8850P Oryon */
    int file_workers = read_int_flag_file("pico_async_workers", 0);
    if (file_workers >= 1 && file_workers <= kMaxAsyncWorkers) {
        g_async.num_threads = file_workers;
    }
    const char *pw = getenv("PICO_ASYNC_WORKERS");
    if (pw && pw[0]) {
        int n = static_cast<int>(strtol(pw, nullptr, 10));
        if (n >= 1 && n <= kMaxAsyncWorkers) g_async.num_threads = n;
    } else if (file_workers == 0) {
        const char *th = getenv("QUEST_ASYNC_PIPELINE_THREADS");
        if (th && th[0]) {
            int n = static_cast<int>(strtol(th, nullptr, 10));
            if (n >= 1 && n <= kMaxAsyncWorkers) g_async.num_threads = n;
        }
    }
    const char *ni = getenv("PICO_ASYNC_NICE");
    if (!ni || !ni[0]) ni = getenv("QUEST_ASYNC_PIPELINE_NICE");
    if (ni && ni[0]) g_async.nice_val = static_cast<int>(strtol(ni, nullptr, 10));

    const char *gt = getenv("QUEST_ASYNC_PIPELINE_GATE_MS");
    if (gt && gt[0]) g_async.gate_ms = static_cast<int>(strtol(gt, nullptr, 10));

    uint64_t freq = read_cntfrq();
    g_async.gate_ticks = (g_async.gate_ms > 0) ? (freq * static_cast<uint64_t>(g_async.gate_ms)) / 1000ULL : 0ULL;

    fprintf(stderr, "[async-pipeline] mode=%d threads=%d nice=%d gate_ms=%d (pico S3.1: samples>=1 ztest-gated, hot-priority)\n",
            g_async.mode, g_async.num_threads, g_async.nice_val, g_async.gate_ms);
}

void async_ensure_workers_locked() {
    if (g_async.workers_started > 0 || g_async.shutting_down) return;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 4UL << 20);
    for (int i = 0; i < g_async.num_threads; ++i) {
        pthread_t tid;
        if (pthread_create(&tid, &attr, async_worker_main, reinterpret_cast<void *>(static_cast<intptr_t>(i))) == 0) {
            g_async.workers_started++;
        }
    }
    pthread_attr_destroy(&attr);
}

VkShaderModule async_get_standin_module_locked(VkDevice device) {
    int empty = -1;
    for (int i = 0; i < kMaxDevices; ++i) {
        if (g_async.standins[i].device == device) return g_async.standins[i].module;
        if (g_async.standins[i].device == VK_NULL_HANDLE && empty < 0) empty = i;
    }
    if (empty < 0) return VK_NULL_HANDLE;

    PFN_vkCreateShaderModule create_mod = g_real_create_module.load(std::memory_order_acquire);
    if (!create_mod) {
        auto gdpa = g_real_gdpa.load(std::memory_order_acquire);
        if (gdpa) {
            create_mod = reinterpret_cast<PFN_vkCreateShaderModule>(gdpa(device, "vkCreateShaderModule"));
            if (create_mod) g_real_create_module.store(create_mod, std::memory_order_release);
        }
    }
    if (!create_mod) return VK_NULL_HANDLE;

    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = sizeof(kStandinVertSpirv);
    ci.pCode = kStandinVertSpirv;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (create_mod(device, &ci, nullptr, &mod) != VK_SUCCESS || mod == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    g_async.standins[empty] = {device, mod};
    fprintf(stderr, "[async-pipeline] standin module device=%p module=%p\n",
            static_cast<void *>(device), static_cast<void *>(mod));
    return mod;
}

void async_pipeline_notify_frame_submitted() {
    g_async.last_frame_tick.store(read_cntvct(), std::memory_order_relaxed);
}

void async_pipeline_on_device_destroyed(VkDevice device) {
    pthread_mutex_lock(&g_async.lock);
    DeferredDestroy deferred[64];
    int deferred_n = 0;
    VkPipeline to_destroy[256];
    int pipe_n = 0;

    for (size_t i = 0; i < kPipeTableSize; ++i) {
        uint64_t k = g_async_table[i].key.load(std::memory_order_relaxed);
        if (k == 0 || k == kTombstoneKey) continue;
        AsyncPipeJob *job = g_async_table[i].val.load(std::memory_order_relaxed);
        if (!job || job->device != device) continue;

        g_async_table[i].val.store(nullptr, std::memory_order_release);
        g_async_table[i].key.store(kTombstoneKey, std::memory_order_release);
        g_async.live_count.fetch_sub(1, std::memory_order_release);

        if (job->state == PipeState::Queued) {
            queue_unlink_locked(job);
            if (g_async.st_queued > 0) g_async.st_queued--;
            g_async.st_cancelled++;
            deferred_n += ref_release_locked(job, deferred + deferred_n, 64 - deferred_n);
            job->arena.release();
            job->state = PipeState::Empty;
            job->free_next = g_async.free_list;
            g_async.free_list = job;
        } else if (job->state == PipeState::Compiling) {
            job->cancelled = true;
        } else if (job->state == PipeState::Ready) {
            VkPipeline rp = job->real_pipe.exchange(VK_NULL_HANDLE, std::memory_order_acq_rel);
            if (rp != VK_NULL_HANDLE && pipe_n < 256) to_destroy[pipe_n++] = rp;
            job->state = PipeState::Empty;
            job->free_next = g_async.free_list;
            g_async.free_list = job;
        }
    }

    while (g_async.workers_active > 0) {
        pthread_cond_wait(&g_async.done_cond, &g_async.lock);
    }

    VkShaderModule standin_mod = VK_NULL_HANDLE;
    for (int i = 0; i < kMaxDevices; ++i) {
        if (g_async.standins[i].device == device) {
            standin_mod = g_async.standins[i].module;
            g_async.standins[i] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
            break;
        }
    }
    if (g_async.configured) async_log_summary_locked("device");
    pthread_mutex_unlock(&g_async.lock);

    auto destroy_pipe = g_real_destroy_pipe.load(std::memory_order_acquire);
    for (int i = 0; i < pipe_n; ++i) {
        if (destroy_pipe) destroy_pipe(device, to_destroy[i], nullptr);
    }
    if (deferred_n > 0) run_deferred_destroys(deferred, deferred_n);
    if (standin_mod != VK_NULL_HANDLE) {
        auto destroy_mod = g_real_destroy_module.load(std::memory_order_acquire);
        if (destroy_mod) destroy_mod(device, standin_mod, nullptr);
    }
}

/* ============================================================================
 * Section 6D: Wrapped Vulkan Functions
 * ============================================================================ */

VKAPI_ATTR VkResult VKAPI_CALL pico_vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance) {
    ensure_flags();
    auto real_fn = g_real_create_instance.load(std::memory_order_acquire);
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;

    VkInstanceCreateInfo ci = *pCreateInfo;
    const char *exts[256];
    uint32_t count = ci.enabledExtensionCount;
    if (count > 250) count = 250;
    if (!g_flags.no_sdl_headless) {
        bool has_surface = false;
        bool has_headless = false;
        for (uint32_t i = 0; i < count; ++i) {
            exts[i] = ci.ppEnabledExtensionNames[i];
            if (strcmp(exts[i], "VK_KHR_surface") == 0) has_surface = true;
            if (strcmp(exts[i], "VK_EXT_headless_surface") == 0) has_headless = true;
        }
        if (!has_surface) exts[count++] = "VK_KHR_surface";
        if (!has_headless) exts[count++] = "VK_EXT_headless_surface";
        ci.enabledExtensionCount = count;
        ci.ppEnabledExtensionNames = exts;
    }

    VkResult res = real_fn(&ci, pAllocator, pInstance);
    if (res == VK_SUCCESS && pInstance && *pInstance) {
        g_vk_instance.store(*pInstance, std::memory_order_release);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
    ensure_flags();
    auto real_fn = g_real_enum_dev_ext.load(std::memory_order_acquire);
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = real_fn(physicalDevice, pLayerName, pPropertyCount, pProperties);
    const bool filter_custom_resolve = !g_flags.allow_custom_resolve;
    const bool filter_fdm_offset = g_flags.filter_fdm_offset;
    if ((res != VK_SUCCESS && res != VK_INCOMPLETE) || !pProperties || !pPropertyCount ||
        (!filter_custom_resolve && !filter_fdm_offset)) {
        return res;
    }

    uint32_t in_count = *pPropertyCount;
    uint32_t out_count = 0;
    for (uint32_t i = 0; i < in_count; ++i) {
        const char *ext = pProperties[i].extensionName;
        if (filter_custom_resolve && strcmp(ext, "VK_EXT_custom_resolve") == 0) {
            fprintf(stderr, "[pico_platform] Filtered out VK_EXT_custom_resolve from device extensions\n");
            continue;
        }
        if (filter_fdm_offset &&
            (strcmp(ext, "VK_EXT_fragment_density_map_offset") == 0 ||
             strcmp(ext, "VK_QCOM_fragment_density_map_offset") == 0)) {
            fprintf(stderr, "[pico_platform] Filtered out %s from device extensions\n", ext);
            continue;
        }
        if (out_count != i) {
            pProperties[out_count] = pProperties[i];
        }
        out_count++;
    }
    *pPropertyCount = out_count;
    return res;
}

VKAPI_ATTR void VKAPI_CALL pico_vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties *pMemoryProperties) {
    auto real_fn = g_real_get_pd_mem.load(std::memory_order_acquire);
    if (!real_fn) return;
    real_fn(phys, pMemoryProperties);
    if (!pMemoryProperties) return;
    VkPhysicalDeviceMemoryProperties2 mp2{};
    mp2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    mp2.memoryProperties = *pMemoryProperties;
    adjust_memory_properties(phys, &mp2);
    *pMemoryProperties = mp2.memoryProperties;
}

VKAPI_ATTR void VKAPI_CALL pico_vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties2 *pMemoryProperties) {
    auto real_fn = g_real_get_pd_mem2.load(std::memory_order_acquire);
    if (!real_fn) return;
    real_fn(phys, pMemoryProperties);
    adjust_memory_properties(phys, pMemoryProperties);
}

VKAPI_ATTR void VKAPI_CALL pico_vkGetPhysicalDeviceMemoryProperties2KHR(
    VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties2 *pMemoryProperties) {
    auto real_fn = g_real_get_pd_mem2_khr.load(std::memory_order_acquire);
    if (!real_fn) return;
    real_fn(phys, pMemoryProperties);
    adjust_memory_properties(phys, pMemoryProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice) {
    auto real_fn = g_real_create_device.load(std::memory_order_acquire);
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = real_fn(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res != VK_SUCCESS || !pDevice || *pDevice == VK_NULL_HANDLE) return res;

    VkDevice dev = *pDevice;
    auto gdpa = g_real_gdpa.load(std::memory_order_acquire);
    auto gipa = g_real_gipa.load(std::memory_order_acquire);
    VkInstance inst = g_vk_instance.load(std::memory_order_acquire);

    auto *td = static_cast<TrackedDevice *>(calloc(1, sizeof(TrackedDevice)));
    if (td) {
        td->device = dev;
        td->phys = physicalDevice;

        auto fn_props = g_real_get_pd_props.load(std::memory_order_acquire);
        if (!fn_props && gipa && inst) {
            fn_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
            if (fn_props) g_real_get_pd_props.store(fn_props, std::memory_order_release);
        }
        if (fn_props) fn_props(physicalDevice, &td->props);

        auto fn_mem = g_real_get_pd_mem.load(std::memory_order_acquire);
        if (!fn_mem && gipa && inst) {
            fn_mem = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
                gipa(inst, "vkGetPhysicalDeviceMemoryProperties"));
            if (fn_mem) g_real_get_pd_mem.store(fn_mem, std::memory_order_release);
        }
        if (fn_mem) fn_mem(physicalDevice, &td->mem_props);

        if (gdpa) {
            auto load_dev = [&](const char *n) { return gdpa(dev, n); };
            td->fn_destroy_device = reinterpret_cast<PFN_vkDestroyDevice>(load_dev("vkDestroyDevice"));
            td->fn_alloc_mem      = reinterpret_cast<PFN_vkAllocateMemory>(load_dev("vkAllocateMemory"));
            td->fn_free_mem       = reinterpret_cast<PFN_vkFreeMemory>(load_dev("vkFreeMemory"));
            td->fn_create_pcache  = reinterpret_cast<PFN_vkCreatePipelineCache>(load_dev("vkCreatePipelineCache"));
            td->fn_destroy_pcache = reinterpret_cast<PFN_vkDestroyPipelineCache>(load_dev("vkDestroyPipelineCache"));
            td->fn_get_pcache_data= reinterpret_cast<PFN_vkGetPipelineCacheData>(load_dev("vkGetPipelineCacheData"));
            td->fn_merge_pcaches  = reinterpret_cast<PFN_vkMergePipelineCaches>(load_dev("vkMergePipelineCaches"));
            td->fn_create_module  = reinterpret_cast<PFN_vkCreateShaderModule>(load_dev("vkCreateShaderModule"));

            if (td->fn_destroy_device)  g_real_destroy_device.store(td->fn_destroy_device, std::memory_order_release);
            if (td->fn_alloc_mem)       g_real_alloc_mem.store(td->fn_alloc_mem, std::memory_order_release);
            if (td->fn_free_mem)        g_real_free_mem.store(td->fn_free_mem, std::memory_order_release);
            if (td->fn_create_pcache)   g_real_create_pcache.store(td->fn_create_pcache, std::memory_order_release);
            if (td->fn_destroy_pcache)  g_real_destroy_pcache.store(td->fn_destroy_pcache, std::memory_order_release);
            if (td->fn_get_pcache_data) g_real_get_pcache_data.store(td->fn_get_pcache_data, std::memory_order_release);
            if (td->fn_merge_pcaches)   g_real_merge_pcaches.store(td->fn_merge_pcaches, std::memory_order_release);
            if (td->fn_create_module)   g_real_create_module.store(td->fn_create_module, std::memory_order_release);

            auto fn_dm = reinterpret_cast<PFN_vkDestroyShaderModule>(load_dev("vkDestroyShaderModule"));
            auto fn_dl = reinterpret_cast<PFN_vkDestroyPipelineLayout>(load_dev("vkDestroyPipelineLayout"));
            auto fn_dr = reinterpret_cast<PFN_vkDestroyRenderPass>(load_dev("vkDestroyRenderPass"));
            auto fn_cp = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(load_dev("vkCreateGraphicsPipelines"));
            auto fn_dp = reinterpret_cast<PFN_vkDestroyPipeline>(load_dev("vkDestroyPipeline"));
            auto fn_bp = reinterpret_cast<PFN_vkCmdBindPipeline>(load_dev("vkCmdBindPipeline"));
            if (fn_dm) g_real_destroy_module.store(fn_dm, std::memory_order_release);
            if (fn_dl) g_real_destroy_layout.store(fn_dl, std::memory_order_release);
            if (fn_dr) g_real_destroy_rpass.store(fn_dr, std::memory_order_release);
            if (fn_cp) g_real_create_gfx_pipes.store(fn_cp, std::memory_order_release);
            if (fn_dp) g_real_destroy_pipe.store(fn_dp, std::memory_order_release);
            if (fn_bp) g_real_cmd_bind_pipe.store(fn_bp, std::memory_order_release);
        }

        pthread_mutex_lock(&g_dev_lock);
        bool stored = false;
        for (int i = 0; i < kMaxDevices; ++i) {
            if (!g_devices[i]) {
                g_devices[i] = td;
                stored = true;
                break;
            }
        }
        pthread_mutex_unlock(&g_dev_lock);
        if (!stored) free(td);
    }

    pthread_mutex_lock(&g_async.lock);
    async_configure_locked();
    pthread_mutex_unlock(&g_async.lock);
    return res;
}

VKAPI_ATTR void VKAPI_CALL pico_vkDestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator) {
    async_pipeline_on_device_destroyed(device);

    pthread_mutex_lock(&g_dev_lock);
    TrackedDevice *td = nullptr;
    for (int i = 0; i < kMaxDevices; ++i) {
        if (g_devices[i] && g_devices[i]->device == device) {
            td = g_devices[i];
            g_devices[i] = nullptr;
            break;
        }
    }
    pthread_mutex_unlock(&g_dev_lock);

    PFN_vkDestroyDevice real_destroy = td ? td->fn_destroy_device : g_real_destroy_device.load(std::memory_order_acquire);

    if (td) {
        pthread_mutex_lock(&g_pcache_lock);
        if (td->seed_cache != VK_NULL_HANDLE) {
            pcache_seed_save_locked(td);
            if (td->fn_destroy_pcache) td->fn_destroy_pcache(device, td->seed_cache, nullptr);
            td->seed_cache = VK_NULL_HANDLE;
        }
        pthread_mutex_unlock(&g_pcache_lock);
    }

    snapshot_drain_all();
    if (real_destroy) real_destroy(device, pAllocator);

    if (td) {
        for (int i = 0; i < kAllocBuckets; ++i) {
            MemAllocNode *n = td->alloc_buckets[i];
            while (n) {
                MemAllocNode *next = n->next;
                free(n);
                n = next;
            }
        }
        free(td);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo,
    const VkAllocationCallbacks *pAllocator, VkDeviceMemory *pMemory) {
    pthread_mutex_lock(&g_dev_lock);
    TrackedDevice *td = find_device_locked(device);
    PFN_vkAllocateMemory real_fn = td ? td->fn_alloc_mem : g_real_alloc_mem.load(std::memory_order_acquire);
    pthread_mutex_unlock(&g_dev_lock);

    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = real_fn(device, pAllocateInfo, pAllocator, pMemory);
    ensure_flags();
    if (!g_flags.no_mem_budget && res == VK_SUCCESS && td && pAllocateInfo && pMemory && *pMemory != VK_NULL_HANDLE) {
        uint32_t mtype = pAllocateInfo->memoryTypeIndex;
        if (mtype < td->mem_props.memoryTypeCount) {
            uint32_t heap = td->mem_props.memoryTypes[mtype].heapIndex;
            if (heap < VK_MAX_MEMORY_HEAPS) {
                auto *node = static_cast<MemAllocNode *>(malloc(sizeof(MemAllocNode)));
                if (node) {
                    node->mem = *pMemory;
                    node->size = pAllocateInfo->allocationSize;
                    node->heap_idx = heap;
                    size_t b = (reinterpret_cast<uint64_t>(*pMemory) >> 4) & (kAllocBuckets - 1);
                    pthread_mutex_lock(&g_dev_lock);
                    if (find_device_locked(device) == td) {
                        node->next = td->alloc_buckets[b];
                        td->alloc_buckets[b] = node;
                        td->heap_usage[heap] += node->size;
                    } else {
                        free(node);
                    }
                    pthread_mutex_unlock(&g_dev_lock);
                }
            }
        }
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL pico_vkFreeMemory(
    VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *pAllocator) {
    MemAllocNode *removed = nullptr;
    PFN_vkFreeMemory real_fn = nullptr;
    TrackedDevice *td = nullptr;

    pthread_mutex_lock(&g_dev_lock);
    td = find_device_locked(device);
    real_fn = td ? td->fn_free_mem : g_real_free_mem.load(std::memory_order_acquire);
    if (td && memory != VK_NULL_HANDLE) {
        size_t b = (reinterpret_cast<uint64_t>(memory) >> 4) & (kAllocBuckets - 1);
        MemAllocNode **pp = &td->alloc_buckets[b];
        while (*pp) {
            if ((*pp)->mem == memory) {
                removed = *pp;
                *pp = removed->next;
                if (removed->heap_idx < VK_MAX_MEMORY_HEAPS && td->heap_usage[removed->heap_idx] >= removed->size) {
                    td->heap_usage[removed->heap_idx] -= removed->size;
                }
                break;
            }
            pp = &(*pp)->next;
        }
    }
    pthread_mutex_unlock(&g_dev_lock);

    if (real_fn) real_fn(device, memory, pAllocator);
    if (removed) free(removed);
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkCreatePipelineCache(
    VkDevice device, const VkPipelineCacheCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkPipelineCache *pPipelineCache) {
    pthread_mutex_lock(&g_dev_lock);
    TrackedDevice *td = find_device_locked(device);
    PFN_vkCreatePipelineCache real_fn = td ? td->fn_create_pcache : g_real_create_pcache.load(std::memory_order_acquire);
    pthread_mutex_unlock(&g_dev_lock);

    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = real_fn(device, pCreateInfo, pAllocator, pPipelineCache);
    if (res == VK_SUCCESS && td && pPipelineCache && *pPipelineCache != VK_NULL_HANDLE) {
        pthread_mutex_lock(&g_pcache_lock);
        pcache_seed_init_locked(td);
        if (td->seed_cache != VK_NULL_HANDLE && td->fn_merge_pcaches) {
            (void)td->fn_merge_pcaches(device, *pPipelineCache, 1, &td->seed_cache);
        }
        pthread_mutex_unlock(&g_pcache_lock);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkGetPipelineCacheData(
    VkDevice device, VkPipelineCache pipelineCache, size_t *pDataSize, void *pData) {
    pthread_mutex_lock(&g_dev_lock);
    TrackedDevice *td = find_device_locked(device);
    PFN_vkGetPipelineCacheData real_fn = td ? td->fn_get_pcache_data : g_real_get_pcache_data.load(std::memory_order_acquire);
    pthread_mutex_unlock(&g_dev_lock);

    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = real_fn(device, pipelineCache, pDataSize, pData);
    if (res == VK_SUCCESS && pData && td) {
        pthread_mutex_lock(&g_pcache_lock);
        pcache_capture_locked(td, pipelineCache);
        pthread_mutex_unlock(&g_pcache_lock);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL pico_vkDestroyPipelineCache(
    VkDevice device, VkPipelineCache pipelineCache, const VkAllocationCallbacks *pAllocator) {
    pthread_mutex_lock(&g_dev_lock);
    TrackedDevice *td = find_device_locked(device);
    PFN_vkDestroyPipelineCache real_fn = td ? td->fn_destroy_pcache : g_real_destroy_pcache.load(std::memory_order_acquire);
    pthread_mutex_unlock(&g_dev_lock);

    if (td && pipelineCache != VK_NULL_HANDLE) {
        pthread_mutex_lock(&g_pcache_lock);
        pcache_capture_locked(td, pipelineCache);
        pthread_mutex_unlock(&g_pcache_lock);
    }
    if (defer_if_referenced(reinterpret_cast<uint64_t>(pipelineCache), RefKind::PipelineCache, pAllocator)) {
        return;
    }
    if (real_fn) real_fn(device, pipelineCache, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL pico_vkDestroyShaderModule(
    VkDevice device, VkShaderModule shaderModule, const VkAllocationCallbacks *pAllocator) {
    if (defer_if_referenced(reinterpret_cast<uint64_t>(shaderModule), RefKind::ShaderModule, pAllocator)) {
        return;
    }
    auto real_fn = g_real_destroy_module.load(std::memory_order_acquire);
    if (real_fn) real_fn(device, shaderModule, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL pico_vkDestroyPipelineLayout(
    VkDevice device, VkPipelineLayout pipelineLayout, const VkAllocationCallbacks *pAllocator) {
    if (defer_if_referenced(reinterpret_cast<uint64_t>(pipelineLayout), RefKind::PipelineLayout, pAllocator)) {
        return;
    }
    auto real_fn = g_real_destroy_layout.load(std::memory_order_acquire);
    if (real_fn) real_fn(device, pipelineLayout, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL pico_vkDestroyRenderPass(
    VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks *pAllocator) {
    if (defer_if_referenced(reinterpret_cast<uint64_t>(renderPass), RefKind::RenderPass, pAllocator)) {
        return;
    }
    auto real_fn = g_real_destroy_rpass.load(std::memory_order_acquire);
    if (real_fn) real_fn(device, renderPass, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL pico_vkCmdBindPipeline(
    VkCommandBuffer cmd, VkPipelineBindPoint bindPoint, VkPipeline pipeline) {
    auto real_bind = g_real_cmd_bind_pipe.load(std::memory_order_acquire);
    if (!real_bind) return;

    if (bindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS &&
        g_async.live_count.load(std::memory_order_acquire) > 0) {
        AsyncPipeJob *job = pipe_table_find(pipeline);
        if (job) {
            VkPipeline rp = job->real_pipe.load(std::memory_order_acquire);
            if (rp != VK_NULL_HANDLE) {
                real_bind(cmd, bindPoint, rp);
                return;
            }
            job->standin_binds.fetch_add(1, std::memory_order_relaxed);
            g_async.total_standin_binds.fetch_add(1, std::memory_order_relaxed);
            if (job->hot.exchange(1, std::memory_order_acq_rel) == 0) {
                pthread_mutex_lock(&g_async.lock);
                if (job->standin == pipeline &&
                    (job->state == PipeState::Queued || job->state == PipeState::Compiling)) {
                    if (job->first_bind_ms <= 0.0) job->first_bind_ms = monotonic_ms();
                    if (job->state == PipeState::Queued && !job->in_hot_queue) {
                        queue_unlink_locked(job);
                        job->in_hot_queue = true;
                        queue_push_back_locked(g_async.hot_head, g_async.hot_tail, job);
                        g_async.st_promoted++;
                        pthread_cond_signal(&g_async.work_cond);
                    }
                }
                pthread_mutex_unlock(&g_async.lock);
            }
        }
    }
    real_bind(cmd, bindPoint, pipeline);
}

VKAPI_ATTR void VKAPI_CALL pico_vkDestroyPipeline(
    VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *pAllocator) {
    auto real_destroy = g_real_destroy_pipe.load(std::memory_order_acquire);
    if (!real_destroy) return;

    if (pipeline != VK_NULL_HANDLE && g_async.live_count.load(std::memory_order_acquire) > 0) {
        if (pipe_table_find(pipeline) != nullptr) {
            VkPipeline real_pipe_to_destroy = VK_NULL_HANDLE;
            DeferredDestroy deferred[8];
            int deferred_n = 0;

            pthread_mutex_lock(&g_async.lock);
            AsyncPipeJob *job = pipe_table_remove_locked(pipeline);
            if (job) {
                if (job->state == PipeState::Queued) {
                    queue_unlink_locked(job);
                    if (g_async.st_queued > 0) g_async.st_queued--;
                    g_async.st_cancelled++;
                    deferred_n = ref_release_locked(job, deferred, 8);
                    job->arena.release();
                    job->state = PipeState::Empty;
                    job->standin = VK_NULL_HANDLE;
                    job->real_pipe.store(VK_NULL_HANDLE, std::memory_order_release);
                    job->free_next = g_async.free_list;
                    g_async.free_list = job;
                } else if (job->state == PipeState::Compiling) {
                    job->cancelled = true;
                } else if (job->state == PipeState::Ready) {
                    real_pipe_to_destroy = job->real_pipe.exchange(VK_NULL_HANDLE, std::memory_order_acq_rel);
                    job->state = PipeState::Empty;
                    job->standin = VK_NULL_HANDLE;
                    job->free_next = g_async.free_list;
                    g_async.free_list = job;
                }
            }
            pthread_mutex_unlock(&g_async.lock);

            if (real_pipe_to_destroy != VK_NULL_HANDLE) {
                real_destroy(device, real_pipe_to_destroy, nullptr);
            }
            if (deferred_n > 0) run_deferred_destroys(deferred, deferred_n);
        }
    }
    real_destroy(device, pipeline, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkCreateGraphicsPipelines(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo *pCreateInfos,
    const VkAllocationCallbacks *pAllocator,
    VkPipeline *pPipelines) {
    auto real_create = g_real_create_gfx_pipes.load(std::memory_order_acquire);
    if (!real_create) return VK_ERROR_INITIALIZATION_FAILED;

    if (!g_async.configured) {
        pthread_mutex_lock(&g_async.lock);
        async_configure_locked();
        pthread_mutex_unlock(&g_async.lock);
    }

    uint32_t seq_id = g_async.create_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    long tid = raw_syscall6(SYS_gettid);

    const char *sync_reason = nullptr;
    uint32_t bad_stype = 0;

    int samples = 0;
    int ztest = -1, zwrite = -1, zop = -1;
    int blend0 = -1, mask0 = -1, colors = 0;
    uint32_t stages_cnt = 0, dyn_cnt = 0;
    VkPipelineCreateFlags flags = 0;

    if (!pCreateInfos || createInfoCount != 1) {
        sync_reason = "count";
    } else {
        const auto &ci = pCreateInfos[0];
        stages_cnt = ci.stageCount;
        flags = ci.flags;
        if (ci.pDynamicState) dyn_cnt = ci.pDynamicState->dynamicStateCount;
        if (ci.pMultisampleState) samples = static_cast<int>(ci.pMultisampleState->rasterizationSamples);
        if (ci.pDepthStencilState) {
            ztest = ci.pDepthStencilState->depthTestEnable ? 1 : 0;
            zwrite = ci.pDepthStencilState->depthWriteEnable ? 1 : 0;
            zop = static_cast<int>(ci.pDepthStencilState->depthCompareOp);
        }
        if (ci.pColorBlendState) {
            colors = static_cast<int>(ci.pColorBlendState->attachmentCount);
            if (colors > 0 && ci.pColorBlendState->pAttachments) {
                blend0 = ci.pColorBlendState->pAttachments[0].blendEnable ? 1 : 0;
                mask0 = static_cast<int>(ci.pColorBlendState->pAttachments[0].colorWriteMask);
            }
        }

        if (g_async.mode <= 0) {
            sync_reason = "disabled";
        } else if (g_async.disabled_stale) {
            sync_reason = "stale";
        } else if (pAllocator != nullptr) {
            sync_reason = "allocator";
        } else if (ci.flags & (VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT |
                               VK_PIPELINE_CREATE_DERIVATIVE_BIT |
                               VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT |
                               VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT |
                               VK_PIPELINE_CREATE_LIBRARY_BIT_KHR |
                               VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT)) {
            sync_reason = "flags";
        } else if (ci.layout == VK_NULL_HANDLE) {
            sync_reason = "layout";
        } else if (ci.pRasterizationState && ci.pRasterizationState->rasterizerDiscardEnable &&
                   !has_dynamic_state(ci.pDynamicState, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE)) {
            sync_reason = "discard";
        } else {
            int vs_cnt = 0, fs_cnt = 0, other_cnt = 0;
            bool bad_mod = false;
            for (uint32_t i = 0; i < ci.stageCount; ++i) {
                VkShaderStageFlagBits st = ci.pStages[i].stage;
                if (st == VK_SHADER_STAGE_VERTEX_BIT) vs_cnt++;
                else if (st == VK_SHADER_STAGE_FRAGMENT_BIT) fs_cnt++;
                else other_cnt++;
                if (ci.pStages[i].module == VK_NULL_HANDLE || !ci.pStages[i].pName) bad_mod = true;
            }
            if (vs_cnt != 1 || fs_cnt > 1 || other_cnt > 0) {
                sync_reason = "stages";
            } else if (bad_mod) {
                sync_reason = "module";
            } else if (g_async.mode == 1) {
                /*
                 * N1 FIX: A naive `samples <= 1` check disables async compilation
                 * for ALL 80 3D scene shaders in 1x MSAA!
                 * Empirical logs prove 100% of 3D scene shaders have `ztest == 1`
                 * while 100% of fullscreen post-process/UI passes have `ztest <= 0`.
                 * Accepting `(samples > 1 || ztest == 1)` enables async compilation
                 * cleanly for BOTH 1x MSAA and 2x/4x MSAA without blanking post-process!
                 */
                if (samples <= 1 && ztest != 1) {
                    sync_reason = "samples";
                }
            }
        }

        if (!sync_reason && g_async.gate_ticks > 0) {
            uint64_t last = g_async.last_frame_tick.load(std::memory_order_relaxed);
            uint64_t now = read_cntvct();
            if (last == 0 || (now - last) >= g_async.gate_ticks) {
                sync_reason = "loading";
            }
        }
    }

    char desc[192];
    if (pCreateInfos && createInfoCount == 1) {
        snprintf(desc, sizeof(desc),
                 "samples=%d stages=%u colors=%d blend0=%d mask0=%d ztest=%d zwrite=%d zop=%d dyn=%u flags=0x%x",
                 samples, stages_cnt, colors, blend0, mask0, ztest, zwrite, zop, dyn_cnt, flags);
    } else {
        snprintf(desc, sizeof(desc), "count=%u", createInfoCount);
    }

    /* Try async path */
    if (!sync_reason) {
        const auto &src_ci = pCreateInfos[0];

        pthread_mutex_lock(&g_async.lock);
        AsyncPipeJob *job = g_async.free_list;
        if (job) {
            g_async.free_list = job->free_next;
            job->free_next = nullptr;
        }
        pthread_mutex_unlock(&g_async.lock);

        if (!job) job = static_cast<AsyncPipeJob *>(calloc(1, sizeof(AsyncPipeJob)));
        else {
            job->arena.head = nullptr;
            job->arena.oom = false;
            job->ref_count = 0;
            job->cancelled = false;
            job->in_hot_queue = false;
            job->hot.store(0, std::memory_order_relaxed);
            job->standin_binds.store(0, std::memory_order_relaxed);
            job->real_pipe.store(VK_NULL_HANDLE, std::memory_order_relaxed);
            job->first_bind_ms = 0.0;
        }

        if (!job) {
            sync_reason = "memory";
        } else if (!deep_copy_pipeline_ci(job->arena, src_ci, job->ci, &bad_stype)) {
            sync_reason = bad_stype ? "pnext" : "memory";
            job->arena.release();
            pthread_mutex_lock(&g_async.lock);
            job->free_next = g_async.free_list;
            g_async.free_list = job;
            pthread_mutex_unlock(&g_async.lock);
            job = nullptr;
        } else {
            pthread_mutex_lock(&g_async.lock);
            async_ensure_workers_locked();
            VkShaderModule standin_mod = (g_async.workers_started > 0) ? async_get_standin_module_locked(device) : VK_NULL_HANDLE;
            pthread_mutex_unlock(&g_async.lock);

            if (standin_mod == VK_NULL_HANDLE) {
                sync_reason = (g_async.workers_started == 0) ? "threads" : "standin";
                job->arena.release();
                pthread_mutex_lock(&g_async.lock);
                job->free_next = g_async.free_list;
                g_async.free_list = job;
                pthread_mutex_unlock(&g_async.lock);
                job = nullptr;
            } else {
                /* Build fast 1-stage vertex-only stand-in pipeline */
                VkPipelineShaderStageCreateInfo standin_stage{};
                standin_stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                standin_stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
                standin_stage.module = standin_mod;
                standin_stage.pName = "main";

                VkGraphicsPipelineCreateInfo standin_ci = job->ci;
                standin_ci.stageCount = 1;
                standin_ci.pStages = &standin_stage;

                double t0 = monotonic_ms();
                VkPipeline standin_pipe = VK_NULL_HANDLE;
                VkResult sres = real_create(device, VK_NULL_HANDLE, 1, &standin_ci, nullptr, &standin_pipe);
                double t1 = monotonic_ms();

                if (sres != VK_SUCCESS || standin_pipe == VK_NULL_HANDLE) {
                    sync_reason = "standin";
                    job->arena.release();
                    pthread_mutex_lock(&g_async.lock);
                    job->free_next = g_async.free_list;
                    g_async.free_list = job;
                    pthread_mutex_unlock(&g_async.lock);
                    job = nullptr;
                } else {
                    job->device = device;
                    job->cache = pipelineCache;
                    job->standin = standin_pipe;
                    job->seq_id = seq_id;
                    job->create_ms = t0;
                    snprintf(job->desc, sizeof(job->desc), "%s", desc);

                    pthread_mutex_lock(&g_async.lock);
                    bool refs_ok = true;
                    for (uint32_t i = 0; i < job->ci.stageCount; ++i) {
                        refs_ok = refs_ok && ref_add_locked(job, reinterpret_cast<uint64_t>(job->ci.pStages[i].module), RefKind::ShaderModule);
                    }
                    refs_ok = refs_ok && ref_add_locked(job, reinterpret_cast<uint64_t>(job->ci.layout), RefKind::PipelineLayout);
                    if (job->ci.renderPass != VK_NULL_HANDLE) {
                        refs_ok = refs_ok && ref_add_locked(job, reinterpret_cast<uint64_t>(job->ci.renderPass), RefKind::RenderPass);
                    }
                    if (pipelineCache != VK_NULL_HANDLE) {
                        refs_ok = refs_ok && ref_add_locked(job, reinterpret_cast<uint64_t>(pipelineCache), RefKind::PipelineCache);
                    }

                    bool inserted = refs_ok && pipe_table_insert_locked(standin_pipe, job);
                    if (!inserted) {
                        DeferredDestroy d[8];
                        int dn = ref_release_locked(job, d, 8);
                        job->arena.release();
                        if (refs_ok) {
                            g_async.disabled_stale = true;
                            fprintf(stderr, "[async-pipeline] stale handle %p; async disabled\n",
                                    static_cast<void *>(standin_pipe));
                        }
                        job->free_next = g_async.free_list;
                        g_async.free_list = job;
                        pthread_mutex_unlock(&g_async.lock);
                        auto dp = g_real_destroy_pipe.load(std::memory_order_acquire);
                        if (dp) dp(device, standin_pipe, nullptr);
                        if (dn > 0) run_deferred_destroys(d, dn);
                        sync_reason = refs_ok ? "stale" : "memory";
                    } else {
                        job->state = PipeState::Queued;
                        job->in_hot_queue = false;
                        queue_push_back_locked(g_async.cold_head, g_async.cold_tail, job);
                        g_async.st_async++;
                        g_async.st_queued++;
                        if (g_async.st_queued > g_async.st_max_queue) g_async.st_max_queue = g_async.st_queued;
                        uint32_t qdepth = g_async.st_queued;
                        pthread_cond_signal(&g_async.work_cond);
                        pthread_mutex_unlock(&g_async.lock);

                        /* Zero any VkPipelineCreationFeedbackCreateInfo output structs */
                        for (auto *node = static_cast<const VkBaseInStructure *>(src_ci.pNext); node; node = node->pNext) {
                            if (node->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) {
                                const auto *fb = reinterpret_cast<const VkPipelineCreationFeedbackCreateInfo *>(node);
                                if (fb->pPipelineCreationFeedback) {
                                    memset(fb->pPipelineCreationFeedback, 0, sizeof(VkPipelineCreationFeedback));
                                }
                                if (fb->pPipelineStageCreationFeedbacks && fb->pipelineStageCreationFeedbackCount > 0) {
                                    memset(fb->pPipelineStageCreationFeedbacks, 0,
                                           fb->pipelineStageCreationFeedbackCount * sizeof(VkPipelineCreationFeedback));
                                }
                            }
                        }

                        pPipelines[0] = standin_pipe;
                        if (seq_id <= 150 || (t1 - t0) >= 10.0) {
                            fprintf(stderr,
                                    "[async-pipeline] create=%u path=async %s ms=%.1f thread=%ld queue=%u result=0 t=%.3f\n",
                                    seq_id, desc, t1 - t0, tid, qdepth, t0 / 1000.0);
                        }
                        return VK_SUCCESS;
                    }
                }
            }
        }
    }

    /* Synchronous fallback */
    double t0 = monotonic_ms();
    VkResult res = real_create(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    double t1 = monotonic_ms();
    double dt = t1 - t0;

    pthread_mutex_lock(&g_async.lock);
    g_async.st_sync++;
    g_async.st_sync_ms += dt;
    uint32_t qdepth = g_async.st_queued;
    pthread_mutex_unlock(&g_async.lock);

    if (seq_id <= 150 || dt >= 5.0 || res != VK_SUCCESS) {
        fprintf(stderr,
                "[async-pipeline] create=%u path=sync:%s %s ms=%.1f thread=%ld queue=%u result=%d stype=%u t=%.3f\n",
                seq_id, sync_reason ? sync_reason : "unknown", desc, dt, tid, qdepth,
                static_cast<int>(res), bad_stype, t0 / 1000.0);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence) {
    async_pipeline_notify_frame_submitted();
    auto real_fn = g_real_queue_submit.load(std::memory_order_acquire);
    return real_fn ? real_fn(queue, submitCount, pSubmits, fence) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkQueueSubmit2(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2 *pSubmits, VkFence fence) {
    async_pipeline_notify_frame_submitted();
    auto real_fn = g_real_queue_submit2.load(std::memory_order_acquire);
    return real_fn ? real_fn(queue, submitCount, pSubmits, fence) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL pico_vkQueueSubmit2KHR(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2 *pSubmits, VkFence fence) {
    async_pipeline_notify_frame_submitted();
    auto real_fn = g_real_queue_submit2_khr.load(std::memory_order_acquire);
    return real_fn ? real_fn(queue, submitCount, pSubmits, fence) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL pico_vkGetDeviceProcAddr(VkDevice device, const char *pName) {
    auto real_gdpa = g_real_gdpa.load(std::memory_order_acquire);
    if (!real_gdpa) return nullptr;
    PFN_vkVoidFunction fn = real_gdpa(device, pName);
    return vulkan_wrap_device_proc(device, pName, fn);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL pico_vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    auto real_gipa = g_real_gipa.load(std::memory_order_acquire);
    if (!real_gipa) return nullptr;
    if (instance != VK_NULL_HANDLE) {
        g_vk_instance.store(instance, std::memory_order_release);
    }
    PFN_vkVoidFunction fn = real_gipa(instance, pName);
    return vulkan_wrap_instance_proc(instance, pName, fn);
}

template <typename Fn>
inline void store_real_if_distinct(std::atomic<Fn> &slot, PFN_vkVoidFunction real_fn, Fn wrapper) {
    auto f = reinterpret_cast<Fn>(real_fn);
    if (f && f != wrapper) {
        slot.store(f, std::memory_order_release);
    }
}

PFN_vkVoidFunction vulkan_wrap_device_proc(VkDevice, const char *name, PFN_vkVoidFunction real_fn) {
    if (!real_fn || !name) return real_fn;
    if (strcmp(name, "vkDestroyDevice") == 0) {
        store_real_if_distinct(g_real_destroy_device, real_fn, pico_vkDestroyDevice);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkDestroyDevice);
    }
    if (strcmp(name, "vkAllocateMemory") == 0) {
        store_real_if_distinct(g_real_alloc_mem, real_fn, pico_vkAllocateMemory);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkAllocateMemory);
    }
    if (strcmp(name, "vkFreeMemory") == 0) {
        store_real_if_distinct(g_real_free_mem, real_fn, pico_vkFreeMemory);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkFreeMemory);
    }
    if (strcmp(name, "vkCreatePipelineCache") == 0) {
        store_real_if_distinct(g_real_create_pcache, real_fn, pico_vkCreatePipelineCache);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkCreatePipelineCache);
    }
    if (strcmp(name, "vkGetPipelineCacheData") == 0) {
        store_real_if_distinct(g_real_get_pcache_data, real_fn, pico_vkGetPipelineCacheData);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkGetPipelineCacheData);
    }
    if (strcmp(name, "vkDestroyPipelineCache") == 0) {
        store_real_if_distinct(g_real_destroy_pcache, real_fn, pico_vkDestroyPipelineCache);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkDestroyPipelineCache);
    }
    if (strcmp(name, "vkCreateShaderModule") == 0) {
        g_real_create_module.store(reinterpret_cast<PFN_vkCreateShaderModule>(real_fn), std::memory_order_release);
        return real_fn;
    }
    if (strcmp(name, "vkDestroyShaderModule") == 0) {
        store_real_if_distinct(g_real_destroy_module, real_fn, pico_vkDestroyShaderModule);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkDestroyShaderModule);
    }
    if (strcmp(name, "vkDestroyPipelineLayout") == 0) {
        store_real_if_distinct(g_real_destroy_layout, real_fn, pico_vkDestroyPipelineLayout);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkDestroyPipelineLayout);
    }
    if (strcmp(name, "vkDestroyRenderPass") == 0) {
        store_real_if_distinct(g_real_destroy_rpass, real_fn, pico_vkDestroyRenderPass);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkDestroyRenderPass);
    }
    if (strcmp(name, "vkCreateGraphicsPipelines") == 0) {
        store_real_if_distinct(g_real_create_gfx_pipes, real_fn, pico_vkCreateGraphicsPipelines);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkCreateGraphicsPipelines);
    }
    if (strcmp(name, "vkDestroyPipeline") == 0) {
        store_real_if_distinct(g_real_destroy_pipe, real_fn, pico_vkDestroyPipeline);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkDestroyPipeline);
    }
    if (strcmp(name, "vkCmdBindPipeline") == 0) {
        store_real_if_distinct(g_real_cmd_bind_pipe, real_fn, pico_vkCmdBindPipeline);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkCmdBindPipeline);
    }
    if (strcmp(name, "vkQueueSubmit") == 0) {
        store_real_if_distinct(g_real_queue_submit, real_fn, pico_vkQueueSubmit);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkQueueSubmit);
    }
    if (strcmp(name, "vkQueueSubmit2") == 0) {
        store_real_if_distinct(g_real_queue_submit2, real_fn, pico_vkQueueSubmit2);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkQueueSubmit2);
    }
    if (strcmp(name, "vkQueueSubmit2KHR") == 0) {
        store_real_if_distinct(g_real_queue_submit2_khr, real_fn, pico_vkQueueSubmit2KHR);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkQueueSubmit2KHR);
    }
    return real_fn;
}

PFN_vkVoidFunction vulkan_wrap_instance_proc(VkInstance, const char *name, PFN_vkVoidFunction real_fn) {
    if (!real_fn || !name) return real_fn;
    if (strcmp(name, "vkGetInstanceProcAddr") == 0) {
        store_real_if_distinct(g_real_gipa, real_fn, pico_vkGetInstanceProcAddr);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkGetInstanceProcAddr);
    }
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) {
        store_real_if_distinct(g_real_gdpa, real_fn, pico_vkGetDeviceProcAddr);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkGetDeviceProcAddr);
    }
    if (strcmp(name, "vkCreateInstance") == 0) {
        store_real_if_distinct(g_real_create_instance, real_fn, pico_vkCreateInstance);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkCreateInstance);
    }
    if (strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0) {
        store_real_if_distinct(g_real_enum_dev_ext, real_fn, pico_vkEnumerateDeviceExtensionProperties);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkEnumerateDeviceExtensionProperties);
    }
    if (strcmp(name, "vkGetPhysicalDeviceProperties") == 0) {
        g_real_get_pd_props.store(reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(real_fn), std::memory_order_release);
        return real_fn;
    }
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties") == 0) {
        store_real_if_distinct(g_real_get_pd_mem, real_fn, pico_vkGetPhysicalDeviceMemoryProperties);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkGetPhysicalDeviceMemoryProperties);
    }
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties2") == 0) {
        store_real_if_distinct(g_real_get_pd_mem2, real_fn, pico_vkGetPhysicalDeviceMemoryProperties2);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkGetPhysicalDeviceMemoryProperties2);
    }
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR") == 0) {
        store_real_if_distinct(g_real_get_pd_mem2_khr, real_fn, pico_vkGetPhysicalDeviceMemoryProperties2KHR);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkGetPhysicalDeviceMemoryProperties2KHR);
    }
    if (strcmp(name, "vkCreateDevice") == 0) {
        store_real_if_distinct(g_real_create_device, real_fn, pico_vkCreateDevice);
        return reinterpret_cast<PFN_vkVoidFunction>(pico_vkCreateDevice);
    }
    return vulkan_wrap_device_proc(VK_NULL_HANDLE, name, real_fn);
}

PFN_vkVoidFunction vulkan_wrap_dlsym(const char *name, PFN_vkVoidFunction real_fn) {
    return vulkan_wrap_instance_proc(VK_NULL_HANDLE, name, real_fn);
}

/* Constructor & Destructor */
__attribute__((constructor))
void pico_platform_init() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    ensure_flags();

    stack_t ss{};
    ss.ss_sp = g_altstack_buf;
    ss.ss_size = sizeof(g_altstack_buf);
    (void)sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_sigaction = on_fatal_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    const int fatals[] = {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL};
    for (int sig : fatals) {
        (void)::sigaction(sig, &sa, nullptr);
    }

    fprintf(stderr,
            "[pico_platform] initialized (clean-room S3.1; flags: negcache=%d path=%d flock=%d "
            "sem=%d sdl=%d kgsl=%d budget=%d async=%d sigsys=%d custom_resolve=%d filter_fdm_offset=%d)\n",
            !g_flags.no_dlopen_negcache, !g_flags.no_path_redirect, g_flags.enable_flock ? 1 : 0,
            !g_flags.no_sysv_sem, !g_flags.no_sdl_headless, !g_flags.no_kgsl_ioctl,
            !g_flags.no_mem_budget, !g_flags.no_async_pipe, !g_flags.no_sigsys_guard,
            g_flags.allow_custom_resolve ? 1 : 0, g_flags.filter_fdm_offset ? 1 : 0);
}

__attribute__((destructor))
void pico_platform_fini() {
    log_dlopen_cache_stats("exit");

    pthread_mutex_lock(&g_snap_lock);
    if (g_snap_started) {
        g_snap_stopping = true;
        pthread_cond_broadcast(&g_snap_cond);
        pthread_mutex_unlock(&g_snap_lock);
        pthread_join(g_snap_thread, nullptr);
    } else {
        pthread_mutex_unlock(&g_snap_lock);
    }
}

} // anonymous namespace

/* ============================================================================
 * Exported Hooks (PICO_EXPORT = extern "C" visibility("default"))
 * ============================================================================ */

/* --- 1. dlopen negative cache (libusb) + RTLD_NODELETE pinning (libudev) --- */
PICO_EXPORT void *dlopen(const char *filename, int flags) {
    ensure_flags();
    if (filename) {
        const char *base = path_basename(filename);
        for (auto &entry : g_dlcache) {
            if (strcmp(base, entry.soname) == 0) {
                if (!g_flags.no_dlopen_negcache && entry.known_missing.load(std::memory_order_acquire)) {
                    uint64_t s = entry.suppressed.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (s == 1 || s == 100 || (s % 1000) == 0) {
                        log_dlopen_cache_stats("periodic");
                    }
                    errno = ENOENT;
                    return nullptr;
                }
                int eff_flags = flags;
                if (!g_flags.no_dlopen_negcache && !entry.pinned.load(std::memory_order_acquire)) {
                    eff_flags |= RTLD_NODELETE;
                }
                void *h = call_real_dlopen(filename, eff_flags);
                if (h) {
                    uint64_t ok = entry.real_ok.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (!g_flags.no_dlopen_negcache && !entry.pinned.exchange(true, std::memory_order_acq_rel)) {
                        fprintf(stderr, "[pico_platform] dlopen pin: %s pinned with RTLD_NODELETE (1st ok)\n",
                                entry.soname);
                    }
                    if (ok == 1 || ok == 100 || (ok % 1000) == 0) {
                        log_dlopen_cache_stats("periodic");
                    }
                } else {
                    uint64_t fl = entry.real_fail.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (!g_flags.no_dlopen_negcache && !entry.known_missing.exchange(true, std::memory_order_acq_rel)) {
                        fprintf(stderr, "[pico_platform] dlopen negcache: armed for %s (1st miss)\n",
                                entry.soname);
                    }
                    if (fl == 1 || fl == 100 || (fl % 1000) == 0) {
                        log_dlopen_cache_stats("periodic");
                    }
                }
                return h;
            }
        }
    }
    return call_real_dlopen(filename, flags);
}

/* --- 2. SDL2 Headless Vulkan --- */
namespace {
std::atomic<void *> g_sdl_handle{nullptr};
void *get_sdl_handle() {
    void *h = g_sdl_handle.load(std::memory_order_acquire);
    if (!h) {
        h = call_real_dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_NOLOAD);
        if (!h) h = call_real_dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_GLOBAL);
        if (h) g_sdl_handle.store(h, std::memory_order_release);
    }
    return h;
}
} // namespace

PICO_EXPORT void *SDL_CreateWindow(const char *title, int x, int y, int w, int h, uint32_t flags) {
    ensure_flags();
    using fn_t = void *(*)(const char *, int, int, int, int, uint32_t);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        void *sh = get_sdl_handle();
        if (sh) fn = reinterpret_cast<fn_t>(call_real_dlsym(sh, "SDL_CreateWindow"));
        if (!fn) fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "SDL_CreateWindow"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) {
        fprintf(stderr, "[pico_platform] SDL_CreateWindow(%dx%d) failed: SDL not loaded\n", w, h);
        return nullptr;
    }
    constexpr uint32_t kSdlWindowVulkan = 0x10000000U;
    uint32_t eff_flags = g_flags.no_sdl_headless ? flags : (flags & ~kSdlWindowVulkan);
    void *win = fn(title, x, y, w, h, eff_flags);
    if (!win) {
        using err_t = const char *(*)();
        void *sh = get_sdl_handle();
        err_t err_fn = sh ? reinterpret_cast<err_t>(call_real_dlsym(sh, "SDL_GetError")) : nullptr;
        fprintf(stderr, "[pico_platform] SDL_CreateWindow(%dx%d) failed: %s\n",
                w, h, err_fn ? err_fn() : "unknown");
    }
    return win;
}

PICO_EXPORT int SDL_Vulkan_GetInstanceExtensions(void *window, unsigned int *pCount, const char **pNames) {
    ensure_flags();
    if (g_flags.no_sdl_headless) {
        using fn_t = int (*)(void *, unsigned int *, const char **);
        void *sh = get_sdl_handle();
        auto fn = sh ? reinterpret_cast<fn_t>(call_real_dlsym(sh, "SDL_Vulkan_GetInstanceExtensions")) : nullptr;
        return fn ? fn(window, pCount, pNames) : 0;
    }
    if (!pCount) return 0;
    if (!pNames) {
        *pCount = 2;
        return 1;
    }
    if (*pCount < 2) return 0;
    pNames[0] = "VK_KHR_surface";
    pNames[1] = "VK_EXT_headless_surface";
    *pCount = 2;
    return 1;
}

PICO_EXPORT int SDL_Vulkan_CreateSurface(void *window, VkInstance instance, VkSurfaceKHR *surface) {
    ensure_flags();
    if (g_flags.no_sdl_headless) {
        using fn_t = int (*)(void *, VkInstance, VkSurfaceKHR *);
        void *sh = get_sdl_handle();
        auto fn = sh ? reinterpret_cast<fn_t>(call_real_dlsym(sh, "SDL_Vulkan_CreateSurface")) : nullptr;
        return fn ? fn(window, instance, surface) : 0;
    }
    if (!instance || !surface) return 0;

    void *vk = call_real_dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    if (!vk) vk = call_real_dlopen("libvulkan.so.1", RTLD_NOW);
    if (!vk) {
        fprintf(stderr, "[pico_platform] libvulkan.so.1 unavailable; cannot create headless surface\n");
        return 0;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(call_real_dlsym(vk, "vkGetInstanceProcAddr"));
    if (!gipa) return 0;
    auto create_headless = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
        gipa(instance, "vkCreateHeadlessSurfaceEXT"));
    if (!create_headless) {
        fprintf(stderr, "[pico_platform] vkCreateHeadlessSurfaceEXT unavailable; cannot create surface\n");
        return 0;
    }
    VkHeadlessSurfaceCreateInfoEXT ci{};
    ci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    VkResult res = create_headless(instance, &ci, nullptr, surface);
    if (res != VK_SUCCESS) {
        fprintf(stderr, "[pico_platform] vkCreateHeadlessSurfaceEXT failed: VkResult %d\n", static_cast<int>(res));
        return 0;
    }
    return 1;
}

/* --- 3. flock FUSE compatibility (ON by default — hardware-proven required for Android FUSE saves; opt-out via PICO_NO_FLOCK=1) --- */
PICO_EXPORT int flock(int fd, int op) {
    ensure_flags();
    using fn_t = int (*)(int, int);
    static std::atomic<fn_t> s_real{nullptr};

    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "flock"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    int r = fn ? fn(fd, op) : (errno = ENOSYS, -1);
    if (r != 0 && (errno == ENOSYS || errno == EOPNOTSUPP)) {
        if (g_flags.enable_flock) {
            uint64_t total = g_flock_neutralized.fetch_add(1, std::memory_order_relaxed) + 1;
            if (total <= 10 || is_milestone(total)) {
                fprintf(stderr,
                        "[pico_platform] Neutralized flock(fd=%d, op=0x%x): errno=%d total_neutralized=%" PRIu64
                        " (default ON; FUSE save protection)\n",
                        fd, op, errno, total);
            }
            return 0;
        }
        int saved_errno = errno;
        uint64_t total = g_flock_enosys_passthrough.fetch_add(1, std::memory_order_relaxed) + 1;
        if (total <= 5 || is_milestone(total)) {
            fprintf(stderr,
                    "[pico_platform] flock(fd=%d, op=0x%x) passthrough error errno=%d count=%" PRIu64
                    " (disabled via PICO_NO_FLOCK=1)\n",
                    fd, op, saved_errno, total);
        }
        errno = saved_errno;
    }
    return r;
}

/* --- 4. dlsym dispatcher --- */
PICO_EXPORT void *dlsym(void *handle, const char *symbol) {
    if (reinterpret_cast<uintptr_t>(symbol) == 0 || handle == RTLD_NEXT) {
        return call_real_dlsym(handle, symbol);
    }

    if (symbol[0] == 'v' && symbol[1] == 'k') {
        void *real = call_real_dlsym(handle, symbol);
        return reinterpret_cast<void *>(vulkan_wrap_dlsym(symbol, reinterpret_cast<PFN_vkVoidFunction>(real)));
    }
    if (symbol[0] == 'S' && symbol[1] == 'D' && symbol[2] == 'L') {
        if (strcmp(symbol, "SDL_CreateWindow") == 0) return reinterpret_cast<void *>(SDL_CreateWindow);
        if (strcmp(symbol, "SDL_Vulkan_GetInstanceExtensions") == 0) return reinterpret_cast<void *>(SDL_Vulkan_GetInstanceExtensions);
        if (strcmp(symbol, "SDL_Vulkan_CreateSurface") == 0) return reinterpret_cast<void *>(SDL_Vulkan_CreateSurface);
    }
    if (strcmp(symbol, "flock") == 0) {
        ensure_flags();
        if (g_flags.enable_flock) return reinterpret_cast<void *>(flock);
        return call_real_dlsym(handle, symbol);
    }
    return call_real_dlsym(handle, symbol);
}

/* --- 5. File path hooks (/tmp & /proc/self/exe) --- */
PICO_EXPORT int open(const char *path, int oflag, ...) {
    mode_t mode = 0;
    if (oflag & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, oflag);
        mode = static_cast<mode_t>(va_arg(ap, unsigned int));
        va_end(ap);
    }
    using fn_t = int (*)(const char *, int, ...);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "open"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), oflag, mode);
}

PICO_EXPORT int open64(const char *path, int oflag, ...) {
    mode_t mode = 0;
    if (oflag & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, oflag);
        mode = static_cast<mode_t>(va_arg(ap, unsigned int));
        va_end(ap);
    }
    using fn_t = int (*)(const char *, int, ...);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "open64"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), oflag, mode);
}

PICO_EXPORT int openat(int dirfd, const char *path, int oflag, ...) {
    mode_t mode = 0;
    if (oflag & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, oflag);
        mode = static_cast<mode_t>(va_arg(ap, unsigned int));
        va_end(ap);
    }
    using fn_t = int (*)(int, const char *, int, ...);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "openat"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(dirfd, redirect_tmp_path(path, buf, sizeof(buf)), oflag, mode);
}

PICO_EXPORT ssize_t readlink(const char *path, char *out, size_t bufsiz) {
    ensure_flags();
    if (!g_flags.no_path_redirect && reinterpret_cast<uintptr_t>(path) != 0 && strcmp(path, "/proc/self/exe") == 0) {
        const char *exe = getenv("HLVR_EXE_PATH");
        if (exe && exe[0]) {
            size_t len = strlen(exe);
            if (len > bufsiz) len = bufsiz;
            memcpy(out, exe, len);
            return static_cast<ssize_t>(len);
        }
    }
    using fn_t = ssize_t (*)(const char *, char *, size_t);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "readlink"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), out, bufsiz);
}

PICO_EXPORT FILE *fopen(const char *path, const char *mode) {
    using fn_t = FILE *(*)(const char *, const char *);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "fopen"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return nullptr; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), mode);
}

PICO_EXPORT FILE *fopen64(const char *path, const char *mode) {
    using fn_t = FILE *(*)(const char *, const char *);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "fopen64"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return nullptr; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), mode);
}

PICO_EXPORT int access(const char *path, int type) {
    using fn_t = int (*)(const char *, int);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "access"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), type);
}

PICO_EXPORT int unlink(const char *path) {
    using fn_t = int (*)(const char *);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "unlink"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)));
}

PICO_EXPORT int mkdir(const char *path, mode_t mode) {
    using fn_t = int (*)(const char *, mode_t);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "mkdir"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), mode);
}

PICO_EXPORT int stat(const char *path, struct stat *st) {
    using fn_t = int (*)(const char *, struct stat *);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "stat"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), st);
}

PICO_EXPORT int lstat(const char *path, struct stat *st) {
    using fn_t = int (*)(const char *, struct stat *);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "lstat"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    if (!fn) { errno = ENOSYS; return -1; }
    char buf[4096];
    return fn(redirect_tmp_path(path, buf, sizeof(buf)), st);
}

/* --- 6. SysV Semaphores --- */
PICO_EXPORT int semget(key_t key, int nsems, int semflg) {
    ensure_flags();
    if (g_flags.no_sysv_sem) {
        return static_cast<int>(raw_syscall_errno(SYS_semget, static_cast<long>(key), nsems, semflg));
    }
    if (nsems < 0 || nsems > kSemMaxNsems) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&g_sem_lock);
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < kSemMaxSets; ++i) {
            if (g_sem_sets[i].active && g_sem_sets[i].key == key) {
                if ((semflg & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) {
                    pthread_mutex_unlock(&g_sem_lock);
                    errno = EEXIST;
                    return -1;
                }
                if (nsems > g_sem_sets[i].nsems) {
                    pthread_mutex_unlock(&g_sem_lock);
                    errno = EINVAL;
                    return -1;
                }
                pthread_mutex_unlock(&g_sem_lock);
                return kSemIdBase + i;
            }
        }
        if ((semflg & IPC_CREAT) == 0) {
            pthread_mutex_unlock(&g_sem_lock);
            errno = ENOENT;
            return -1;
        }
    }

    if (nsems == 0) {
        pthread_mutex_unlock(&g_sem_lock);
        errno = EINVAL;
        return -1;
    }

    int slot = -1;
    for (int i = 0; i < kSemMaxSets; ++i) {
        if (!g_sem_sets[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_sem_lock);
        errno = ENOSPC;
        return -1;
    }

    SemSet &s = g_sem_sets[slot];
    uint32_t next_gen = s.gen + 1;
    memset(&s, 0, sizeof(s));
    s.active = true;
    s.key = key;
    s.nsems = nsems;
    s.gen = next_gen;
    s.ds.sem_perm.__key = key;
    s.ds.sem_perm.mode = static_cast<unsigned short>(semflg & 0777);
    s.ds.sem_nsems = static_cast<unsigned long>(nsems);
    s.ds.sem_ctime = time(nullptr);

    if (g_sem_log_count < 16) {
        g_sem_log_count++;
        fprintf(stderr, "[pico_platform] SysV semaphore set %d created (key 0x%x, %d sems), in-process\n",
                kSemIdBase + slot, static_cast<unsigned int>(key), nsems);
    }
    pthread_mutex_unlock(&g_sem_lock);
    return kSemIdBase + slot;
}

PICO_EXPORT int semtimedop(int semid, struct sembuf *sops, size_t nsops, const struct timespec *timeout) {
    ensure_flags();
    if (g_flags.no_sysv_sem) {
        return static_cast<int>(raw_syscall_errno(
            SYS_semtimedop, semid, reinterpret_cast<long>(sops),
            static_cast<long>(nsops), reinterpret_cast<long>(timeout)));
    }
    if (!sops || nsops == 0) {
        errno = EINVAL;
        return -1;
    }

    struct timespec deadline{};
    if (timeout) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout->tv_sec;
        deadline.tv_nsec += timeout->tv_nsec;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    pthread_mutex_lock(&g_sem_lock);
    int idx = semid - kSemIdBase;
    if (idx < 0 || idx >= kSemMaxSets || !g_sem_sets[idx].active) {
        pthread_mutex_unlock(&g_sem_lock);
        errno = EINVAL;
        return -1;
    }
    SemSet &s = g_sem_sets[idx];
    bool nowait = false;
    for (size_t i = 0; i < nsops; ++i) {
        if (sops[i].sem_num >= static_cast<unsigned short>(s.nsems)) {
            pthread_mutex_unlock(&g_sem_lock);
            errno = EFBIG;
            return -1;
        }
        if (sops[i].sem_flg & IPC_NOWAIT) nowait = true;
    }

    uint32_t gen = s.gen;
    while (!sem_try_apply(s, sops, nsops)) {
        if (nowait) {
            pthread_mutex_unlock(&g_sem_lock);
            errno = EAGAIN;
            return -1;
        }
        int wr = timeout ? pthread_cond_timedwait(&g_sem_cond, &g_sem_lock, &deadline)
                         : pthread_cond_wait(&g_sem_cond, &g_sem_lock);
        if (!s.active || s.gen != gen) {
            pthread_mutex_unlock(&g_sem_lock);
            errno = EIDRM;
            return -1;
        }
        if (wr == ETIMEDOUT) {
            pthread_mutex_unlock(&g_sem_lock);
            errno = EAGAIN;
            return -1;
        }
    }

    s.ds.sem_otime = time(nullptr);
    pthread_cond_broadcast(&g_sem_cond);
    pthread_mutex_unlock(&g_sem_lock);
    return 0;
}

PICO_EXPORT int semop(int semid, struct sembuf *sops, size_t nsops) {
    return semtimedop(semid, sops, nsops, nullptr);
}

PICO_EXPORT int semctl(int semid, int semnum, int cmd, ...) {
    ensure_flags();
    union semun_local {
        int val;
        struct semid_ds *buf;
        unsigned short *array;
    } arg{};

    if (cmd == SETVAL || cmd == IPC_STAT || cmd == IPC_SET || cmd == GETALL || cmd == SETALL) {
        va_list ap;
        va_start(ap, cmd);
        arg = va_arg(ap, union semun_local);
        va_end(ap);
    }

    if (g_flags.no_sysv_sem) {
        return static_cast<int>(raw_syscall_errno(
            SYS_semctl, semid, semnum, cmd, reinterpret_cast<long>(arg.buf)));
    }

    pthread_mutex_lock(&g_sem_lock);
    int idx = semid - kSemIdBase;
    if (idx < 0 || idx >= kSemMaxSets || !g_sem_sets[idx].active) {
        pthread_mutex_unlock(&g_sem_lock);
        errno = EINVAL;
        return -1;
    }
    SemSet &s = g_sem_sets[idx];
    int ret = 0;

    switch (cmd) {
        case IPC_RMID:
            s.active = false;
            s.gen++;
            pthread_cond_broadcast(&g_sem_cond);
            break;
        case IPC_STAT:
            if (!arg.buf) { pthread_mutex_unlock(&g_sem_lock); errno = EFAULT; return -1; }
            *arg.buf = s.ds;
            break;
        case IPC_SET:
            if (!arg.buf) { pthread_mutex_unlock(&g_sem_lock); errno = EFAULT; return -1; }
            s.ds.sem_perm.uid = arg.buf->sem_perm.uid;
            s.ds.sem_perm.gid = arg.buf->sem_perm.gid;
            s.ds.sem_perm.mode = static_cast<unsigned short>(arg.buf->sem_perm.mode & 0777);
            s.ds.sem_ctime = time(nullptr);
            break;
        case GETVAL:
            if (semnum < 0 || semnum >= s.nsems) { pthread_mutex_unlock(&g_sem_lock); errno = EINVAL; return -1; }
            ret = s.vals[semnum];
            break;
        case SETVAL:
            if (semnum < 0 || semnum >= s.nsems) { pthread_mutex_unlock(&g_sem_lock); errno = EINVAL; return -1; }
            s.vals[semnum] = arg.val;
            s.ds.sem_ctime = time(nullptr);
            pthread_cond_broadcast(&g_sem_cond);
            break;
        case GETALL:
            if (!arg.array) { pthread_mutex_unlock(&g_sem_lock); errno = EFAULT; return -1; }
            for (int i = 0; i < s.nsems; ++i) arg.array[i] = static_cast<unsigned short>(s.vals[i]);
            break;
        case SETALL:
            if (!arg.array) { pthread_mutex_unlock(&g_sem_lock); errno = EFAULT; return -1; }
            for (int i = 0; i < s.nsems; ++i) s.vals[i] = static_cast<int>(arg.array[i]);
            s.ds.sem_ctime = time(nullptr);
            pthread_cond_broadcast(&g_sem_cond);
            break;
        case GETPID:
        case GETNCNT:
        case GETZCNT:
            if (semnum < 0 || semnum >= s.nsems) { pthread_mutex_unlock(&g_sem_lock); errno = EINVAL; return -1; }
            ret = 0;
            break;
        default:
            pthread_mutex_unlock(&g_sem_lock);
            errno = EINVAL;
            return -1;
    }

    pthread_mutex_unlock(&g_sem_lock);
    return ret;
}

/* --- 7. KGSL ioctl & OpenVR shim interop --- */
PICO_EXPORT void quest_kgsl_observe_begin(void) {
    g_kgsl_observing = 1;
    g_kgsl_observed = 0;
    async_pipeline_notify_frame_submitted();
}

PICO_EXPORT int quest_kgsl_observe_end(void) {
    g_kgsl_observing = 0;
    return g_kgsl_observed;
}

PICO_EXPORT uint64_t quest_kgsl_gate_arm(void) {
    ensure_flags();
    if (g_flags.no_kgsl_ioctl) return 0;
    ioctl_fn_t real_ioctl = get_real_ioctl();
    if (!real_ioctl || g_gate_state.load(std::memory_order_acquire) < 0) return 0;

    pthread_mutex_lock(&g_gate_lock);
    if (g_gate_state.load(std::memory_order_acquire) == 0) {
        int fd = g_gate_fd.load(std::memory_order_acquire);
        if (fd < 0) {
            pthread_mutex_unlock(&g_gate_lock);
            return 0;
        }
        kgsl_timeline_create_uapi tc{};
        if (real_ioctl(fd, kIoctlTimelineCreate, &tc) != 0) {
            fprintf(stderr, "[kgsl_compat] submission gate unavailable: TIMELINE_CREATE (%s)\n", strerror(errno));
            g_gate_state.store(-1, std::memory_order_release);
            pthread_mutex_unlock(&g_gate_lock);
            return 0;
        }
        kgsl_timeline_val_uapi tv{1, tc.id, 0};
        kgsl_timeline_signal_uapi ts{reinterpret_cast<uint64_t>(&tv), 1, sizeof(tv)};
        kgsl_timeline_val_uapi tq{0, tc.id, 0};
        if (real_ioctl(fd, kIoctlTimelineSignal, &ts) != 0 ||
            real_ioctl(fd, kIoctlTimelineQuery, &tq) != 0 || tq.seqno != 1) {
            uint32_t id = tc.id;
            (void)real_ioctl(fd, kIoctlTimelineDestr, &id);
            fprintf(stderr, "[kgsl_compat] submission gate unavailable: TIMELINE_SIGNAL/QUERY (%s)\n", strerror(errno));
            g_gate_state.store(-1, std::memory_order_release);
            pthread_mutex_unlock(&g_gate_lock);
            return 0;
        }
        g_gate_timeline = tc.id;
        g_gate_state.store(1, std::memory_order_release);
        fprintf(stderr, "[kgsl_compat] submission gate ready (KGSL timeline %u)\n", g_gate_timeline);
    }

    uint64_t token = 0;
    if (g_gate_state.load(std::memory_order_acquire) > 0) {
        token = g_gate_next_seq++;
        g_gate_pending.store(token, std::memory_order_release);
    }
    pthread_mutex_unlock(&g_gate_lock);
    return token;
}

PICO_EXPORT void quest_kgsl_gate_release(uint64_t token) {
    if (token == 0) return;
    ioctl_fn_t real_ioctl = get_real_ioctl();
    if (!real_ioctl) return;

    pthread_mutex_lock(&g_gate_lock);
    if (g_gate_state.load(std::memory_order_acquire) > 0 && token > g_gate_signaled) {
        int fd = g_gate_fd.load(std::memory_order_acquire);
        kgsl_timeline_val_uapi tv{token, g_gate_timeline, 0};
        kgsl_timeline_signal_uapi ts{reinterpret_cast<uint64_t>(&tv), 1, sizeof(tv)};
        if (real_ioctl(fd, kIoctlTimelineSignal, &ts) == 0) {
            g_gate_signaled = token;
        } else {
            fprintf(stderr, "[kgsl_compat] submission gate signal %" PRIu64 " failed: %s\n",
                    token, strerror(errno));
        }
    }
    pthread_mutex_unlock(&g_gate_lock);
}

PICO_EXPORT int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    ioctl_fn_t real_ioctl = get_real_ioctl();
    if (!real_ioctl) {
        errno = ENOSYS;
        return -1;
    }

    ensure_flags();
    if (g_flags.no_kgsl_ioctl || (request & kKgslMagicMask) != kKgslMagic || !arg) {
        return real_ioctl(fd, request, arg);
    }

    unsigned long nr = request & 0xffUL;

    /* 0x34: legacy IOCTL_KGSL_GPUMEM_ALLOC_ID -> GPUOBJ_ALLOC (0x45) + GPUOBJ_INFO (0x47) */
    if (nr == 0x34) {
        auto *leg = static_cast<kgsl_gpumem_alloc_id_legacy *>(arg);
        kgsl_gpuobj_alloc_uapi alloc{};
        alloc.size = leg->size;
        alloc.flags = leg->flags;
        int r = real_ioctl(fd, kIoctlGpuObjAlloc, &alloc);
        if (r != 0) {
            int saved = errno;
            fprintf(stderr, "[kgsl_compat] GPUOBJ_ALLOC(size=0x%" PRIx64 ", flags=0x%x) failed: %s\n",
                    leg->size, leg->flags, strerror(saved));
            errno = saved;
            return r;
        }
        kgsl_gpuobj_info_uapi info{};
        info.id = alloc.id;
        int ir = real_ioctl(fd, kIoctlGpuObjInfo, &info);
        leg->id = alloc.id;
        if (ir == 0) {
            leg->flags = static_cast<uint32_t>(info.flags);
            leg->size = info.size;
            leg->mmapsize = alloc.mmapsize;
            leg->gpuaddr = info.gpuaddr;
        } else {
            leg->flags = static_cast<uint32_t>(alloc.flags);
            leg->size = alloc.size;
            leg->mmapsize = alloc.mmapsize;
            leg->gpuaddr = 0;
        }
        return 0;
    }

    /* 0x35: legacy IOCTL_KGSL_GPUMEM_FREE_ID -> GPUOBJ_FREE (0x46) */
    if (nr == 0x35) {
        auto *leg = static_cast<kgsl_gpumem_free_id_legacy *>(arg);
        kgsl_gpuobj_free_uapi fr{};
        fr.id = leg->id;
        return real_ioctl(fd, kIoctlGpuObjFree, &fr);
    }

    /* 0x36: legacy IOCTL_KGSL_GPUMEM_GET_INFO -> GPUOBJ_INFO (0x47) */
    if (nr == 0x36) {
        auto *leg = static_cast<kgsl_gpumem_get_info_legacy *>(arg);
        kgsl_gpuobj_info_uapi info{};
        info.id = leg->id;
        int r = real_ioctl(fd, kIoctlGpuObjInfo, &info);
        if (r == 0) {
            leg->gpuaddr = info.gpuaddr;
            leg->flags = static_cast<uint32_t>(info.flags);
            leg->size = info.size;
            leg->mmapsize = info.size;
            leg->useraddr = 0;
        }
        return r;
    }

    /* 0x07: IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID */
    if (nr == 0x07) {
        auto *wt = static_cast<kgsl_waittimestamp_ctxtid_uapi *>(arg);
        if (wt->timeout != 0) {
            int r = real_ioctl(fd, request, arg);
            if (r == 0) kgsl_note_retired(fd, wt->context_id, wt->timestamp);
            return r;
        }
        if (kgsl_is_retired(fd, wt->context_id, wt->timestamp)) {
            return 0;
        }
        if (g_fence_events_refused.load(std::memory_order_acquire) == 0) {
            int fence_fd = -1;
            kgsl_timestamp_event_uapi ev{};
            ev.type = 2; /* KGSL_TIMESTAMP_EVENT_FENCE */
            ev.timestamp = wt->timestamp;
            ev.context_id = wt->context_id;
            ev.priv = &fence_fd;
            ev.len = sizeof(fence_fd);
            if (real_ioctl(fd, kIoctlTimestampEvent, &ev) == 0 && fence_fd >= 0) {
                struct pollfd pfd{fence_fd, POLLIN, 0};
                int pr = poll(&pfd, 1, 0);
                int pe = errno;
                if (pr > 0 && (pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) == POLLIN) {
                    sync_file_info_uapi sfi{};
                    int sr = real_ioctl(fence_fd, kIoctlSyncFileInfo, &sfi);
                    close(fence_fd);
                    if (sr == 0) {
                        if (sfi.status > 0) {
                            kgsl_note_retired(fd, wt->context_id, wt->timestamp);
                            return 0;
                        }
                        errno = ETIMEDOUT;
                        return -1;
                    }
                    /* SYNC_IOC_FILE_INFO failed: fall back to 1ms wait */
                    kgsl_waittimestamp_ctxtid_uapi wt1 = *wt;
                    wt1.timeout = 1;
                    int r1 = real_ioctl(fd, request, &wt1);
                    if (r1 == 0) kgsl_note_retired(fd, wt->context_id, wt->timestamp);
                    return r1;
                }
                close(fence_fd);
                errno = (pr < 0 && pe == EINTR) ? EINTR : ETIMEDOUT;
                return -1;
            }
            g_fence_events_refused.store(1, std::memory_order_release);
            fprintf(stderr, "[kgsl_compat] timestamp fence events unavailable (%s); fence polls use 1 ms waits\n",
                    strerror(errno));
        }
        kgsl_waittimestamp_ctxtid_uapi wt1 = *wt;
        wt1.timeout = 1;
        int r1 = real_ioctl(fd, request, &wt1);
        if (r1 == 0) kgsl_note_retired(fd, wt->context_id, wt->timestamp);
        return r1;
    }

    /* 0x13: IOCTL_KGSL_DRAWCTXT_CREATE */
    if (nr == 0x13) {
        auto *dc = static_cast<kgsl_drawctxt_create_uapi *>(arg);
        int prio = g_kgsl_priority.load(std::memory_order_relaxed);
        if (prio < 0) {
            const char *env = getenv("QUEST_KGSL_CONTEXT_PRIORITY");
            prio = 0;
            if (env && env[0]) {
                char *end = nullptr;
                long v = strtol(env, &end, 10);
                if (end && *end == '\0' && v >= 1 && v <= 15) prio = static_cast<int>(v);
            }
            g_kgsl_priority.store(prio, std::memory_order_relaxed);
        }
        if (prio > 0 && (dc->flags & 0xf000U) == 0) {
            dc->flags |= static_cast<uint32_t>(prio) << 12;
        }
        int r = real_ioctl(fd, request, arg);
        if (r == 0) {
            kgsl_forget_context(fd, dc->drawctxt_id);
            fprintf(stderr, "[kgsl_compat] GPU context %u created (flags 0x%x)\n", dc->drawctxt_id, dc->flags);
        }
        return r;
    }

    /* 0x14: IOCTL_KGSL_DRAWCTXT_DESTROY */
    if (nr == 0x14) {
        auto *dd = static_cast<kgsl_drawctxt_destroy_uapi *>(arg);
        kgsl_forget_context(fd, dd->drawctxt_id);
        fprintf(stderr, "[kgsl_compat] GPU context %u destroyed\n", dd->drawctxt_id);
        return real_ioctl(fd, request, arg);
    }

    /* 0x4a: IOCTL_KGSL_GPU_COMMAND */
    if (nr == 0x4a) {
        int expected = -1;
        (void)g_gate_fd.compare_exchange_strong(expected, fd, std::memory_order_acq_rel);
        if (g_kgsl_observing) g_kgsl_observed++;

        uint64_t tok = g_gate_pending.load(std::memory_order_acquire);
        if (tok != 0) {
            tok = g_gate_pending.exchange(0, std::memory_order_acq_rel);
            auto *cmd = static_cast<kgsl_gpu_command_uapi *>(arg);
            if (tok != 0 && fd == g_gate_fd.load(std::memory_order_acquire) &&
                cmd->numsyncs <= 15 && (cmd->numsyncs == 0 || cmd->syncsize == sizeof(kgsl_command_syncpoint_uapi))) {
                kgsl_timeline_val_uapi tv{tok, g_gate_timeline, 0};
                kgsl_cmd_syncpoint_timeline_uapi tl{reinterpret_cast<uint64_t>(&tv), 1, sizeof(tv)};
                kgsl_command_syncpoint_uapi syncs[16]{};
                if (cmd->numsyncs > 0 && cmd->synclist) {
                    memcpy(syncs, reinterpret_cast<const void *>(cmd->synclist),
                           cmd->numsyncs * sizeof(kgsl_command_syncpoint_uapi));
                }
                syncs[cmd->numsyncs].priv = reinterpret_cast<uint64_t>(&tl);
                syncs[cmd->numsyncs].size = sizeof(tl);
                syncs[cmd->numsyncs].type = 2; /* KGSL_CMD_SYNCPOINT_TYPE_TIMELINE */

                kgsl_gpu_command_uapi patched = *cmd;
                patched.synclist = reinterpret_cast<uint64_t>(syncs);
                patched.syncsize = sizeof(kgsl_command_syncpoint_uapi);
                patched.numsyncs = cmd->numsyncs + 1;
                int r = real_ioctl(fd, request, &patched);
                if (r == 0) {
                    cmd->timestamp = patched.timestamp;
                    return 0;
                }
                if (errno == EINTR || errno == EAGAIN) {
                    g_gate_pending.store(tok, std::memory_order_release);
                    return r;
                }
                fprintf(stderr, "[kgsl_compat] submission gate unavailable: timeline syncpoint (%s)\n",
                        strerror(errno));
                g_gate_state.store(-1, std::memory_order_release);
            }
        }
        return real_ioctl(fd, request, arg);
    }

    return real_ioctl(fd, request, arg);
}

/* --- 8. SIGSYS guard permanently pruned in Wave 3 (libpico_exec.so owns SIGSYS) --- */

/* --- 9. Source 2 LoggingSystem_Log* Interposition (C + 7 C++ overloads) --- */
PICO_EXPORT int LoggingSystem_LogDirect(int channel, int severity, const char *msg) {
    echo_engine_log(channel, severity, msg);
    using fn_t = int (*)(int, int, const char *);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "LoggingSystem_LogDirect"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    return fn ? fn(channel, severity, msg) : 0;
}

PICO_EXPORT int LoggingSystem_Log(int channel, int severity, const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    va_end(ap);
    echo_engine_log(channel, severity, buf);

    using fn_t = int (*)(int, int, const char *, ...);
    static std::atomic<fn_t> s_real{nullptr};
    fn_t fn = s_real.load(std::memory_order_acquire);
    if (!fn) {
        fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, "LoggingSystem_Log"));
        if (fn) s_real.store(fn, std::memory_order_release);
    }
    return fn ? fn(channel, severity, "%s", buf) : 0;
}

#define DEFINE_LOG_OVERLOAD_1(MANGLED, T1)                                                  \
    PICO_EXPORT int MANGLED(int ch, int sev, T1 a1, const char *fmt, ...) {                 \
        char buf[4096];                                                                     \
        va_list ap;                                                                         \
        va_start(ap, fmt);                                                                  \
        vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);                                    \
        va_end(ap);                                                                         \
        echo_engine_log(ch, sev, buf);                                                      \
        using fn_t = int (*)(int, int, T1, const char *, ...);                              \
        static std::atomic<fn_t> s_real{nullptr};                                           \
        fn_t fn = s_real.load(std::memory_order_acquire);                                   \
        if (!fn) {                                                                          \
            fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, #MANGLED));              \
            if (fn) s_real.store(fn, std::memory_order_release);                            \
        }                                                                                   \
        return fn ? fn(ch, sev, a1, "%s", buf) : 0;                                         \
    }

#define DEFINE_LOG_OVERLOAD_2(MANGLED, T1, T2)                                              \
    PICO_EXPORT int MANGLED(int ch, int sev, T1 a1, T2 a2, const char *fmt, ...) {          \
        char buf[4096];                                                                     \
        va_list ap;                                                                         \
        va_start(ap, fmt);                                                                  \
        vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);                                    \
        va_end(ap);                                                                         \
        echo_engine_log(ch, sev, buf);                                                      \
        using fn_t = int (*)(int, int, T1, T2, const char *, ...);                          \
        static std::atomic<fn_t> s_real{nullptr};                                           \
        fn_t fn = s_real.load(std::memory_order_acquire);                                   \
        if (!fn) {                                                                          \
            fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, #MANGLED));              \
            if (fn) s_real.store(fn, std::memory_order_release);                            \
        }                                                                                   \
        return fn ? fn(ch, sev, a1, a2, "%s", buf) : 0;                                     \
    }

#define DEFINE_LOG_OVERLOAD_3(MANGLED, T1, T2, T3)                                          \
    PICO_EXPORT int MANGLED(int ch, int sev, T1 a1, T2 a2, T3 a3, const char *fmt, ...) {   \
        char buf[4096];                                                                     \
        va_list ap;                                                                         \
        va_start(ap, fmt);                                                                  \
        vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);                                    \
        va_end(ap);                                                                         \
        echo_engine_log(ch, sev, buf);                                                      \
        using fn_t = int (*)(int, int, T1, T2, T3, const char *, ...);                      \
        static std::atomic<fn_t> s_real{nullptr};                                           \
        fn_t fn = s_real.load(std::memory_order_acquire);                                   \
        if (!fn) {                                                                          \
            fn = reinterpret_cast<fn_t>(call_real_dlsym(RTLD_NEXT, #MANGLED));              \
            if (fn) s_real.store(fn, std::memory_order_release);                            \
        }                                                                                   \
        return fn ? fn(ch, sev, a1, a2, a3, "%s", buf) : 0;                                 \
    }

DEFINE_LOG_OVERLOAD_1(_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_tPKcz, const void *)
DEFINE_LOG_OVERLOAD_1(_Z17LoggingSystem_Logi17LoggingSeverity_t5ColorPKcz, uint32_t)
DEFINE_LOG_OVERLOAD_1(_Z17LoggingSystem_Logi17LoggingSeverity_tPK17LoggingMetaData_tPKcz, const void *)
DEFINE_LOG_OVERLOAD_2(_Z17LoggingSystem_Logi17LoggingSeverity_tPK17LoggingMetaData_t5ColorPKcz, const void *, uint32_t)
DEFINE_LOG_OVERLOAD_2(_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_t5ColorPKcz, const void *, uint32_t)
DEFINE_LOG_OVERLOAD_2(_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_tPK17LoggingMetaData_tPKcz, const void *, const void *)
DEFINE_LOG_OVERLOAD_3(_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_tPK17LoggingMetaData_t5ColorPKcz, const void *, const void *, uint32_t)
