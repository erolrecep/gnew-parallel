/**
 * @file nvml.c
 * @brief Runtime Dynamic NVML Loader & Optimistic VRAM-Gated GPU Scheduler
 *
 * Zero build-time CUDA dependency: probes libnvidia-ml.so.1 via dlopen() at
 * runtime, tracks live free VRAM, and maintains an optimistic in-flight VRAM
 * reservation ledger (1.5s hold window) so simultaneous launches do not race
 * delayed CUDA context initialization and trigger OOM crashes.
 *
 * Also supports GNEWP_MOCK_GPUS="<count>:<vram_mb>[,<vram_mb>...]" for
 * deterministic CI/unit testing on CPU-only or Apple Silicon hosts.
 */

#include "gnewp.h"
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

/* Minimal stable NVML ABI types & function signatures */
typedef int nvmlReturn_t;
typedef void* nvmlDevice_t;

typedef struct {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
} nvmlMemory_t;

typedef nvmlReturn_t (*pfn_nvmlInit_v2)(void);
typedef nvmlReturn_t (*pfn_nvmlShutdown)(void);
typedef nvmlReturn_t (*pfn_nvmlDeviceGetCount_v2)(unsigned int* deviceCount);
typedef nvmlReturn_t (*pfn_nvmlDeviceGetHandleByIndex_v2)(unsigned int index, nvmlDevice_t* device);
typedef nvmlReturn_t (*pfn_nvmlDeviceGetMemoryInfo)(nvmlDevice_t device, nvmlMemory_t* memory);

#define NVML_RESERVATION_HOLD_NS (1500ULL * 1000000ULL) /* 1.5 seconds */
#define GNP_MAX_HOLDS_PER_GPU    64

typedef struct {
    int          os_dev_id;
    nvmlDevice_t handle;
    uint64_t     total_bytes;
    uint64_t     mock_free_bytes;
    uint32_t     active_jobs;
    /* Per-launch reservation expiry timestamps (ns). Each unexpired entry holds
     * vram_per_job_bytes until NVML catches up, preventing both early-exit
     * double-booking (B5) and older-job releases clobbering newer launches. */
    uint64_t     hold_until_ns[GNP_MAX_HOLDS_PER_GPU];
} GpuSlotInfo;

struct GNP_GpuManager {
    void*                             dl_handle;
    bool                              is_mock;
    bool                              mock_simulate_lag;
    pfn_nvmlShutdown                  fn_shutdown;
    pfn_nvmlDeviceGetMemoryInfo       fn_mem_info;
    uint64_t                          vram_per_job_bytes;
    uint32_t                          num_gpus;
    uint32_t                          rr_cursor;
    GpuSlotInfo                       gpus[GNP_MAX_GPUS];
};

/* ISO C23 -Wpedantic compliant dlsym object-to-function pointer helper */
#define LOAD_NVML_SYM(lib, dst_fn, sym_name) do { \
    void* _raw_sym = dlsym((lib), (sym_name)); \
    if (!_raw_sym) { *(void**)&(dst_fn) = nullptr; } \
    else { memcpy(&(dst_fn), &_raw_sym, sizeof(dst_fn)); } \
} while (0)

static bool gpu_init_mock(GNP_GpuManager* gm, const char* spec_str, uint32_t max_gpus) {
    /* Format: "4:24576" or "2:16384,8192" */
    RCRE_Slice s = rcre_slice_from_cstr(spec_str);
    RCRE_SlicePair p = rcre_slice_split_once_byte(s, ':');
    if (!p.found) return false;

    uint64_t count = 0;
    if (!rcre_slice_parse_u64(p.head, &count) || count == 0) return false;
    if (count > GNP_MAX_GPUS) count = GNP_MAX_GPUS;
    if (max_gpus > 0 && count > max_gpus) count = max_gpus;

    RCRE_Slice cols[GNP_MAX_GPUS];
    size_t ncol = gnp_colsep_split(p.tail, rcre_slice_from_cstr(","), cols, GNP_MAX_GPUS);
    if (ncol == 0) return false;

    gm->is_mock  = true;
    gm->num_gpus = (uint32_t)count;
    for (uint32_t i = 0; i < (uint32_t)count; ++i) {
        RCRE_Slice mb_slice = (i < ncol) ? cols[i] : cols[ncol - 1];
        uint64_t mb = 8192;
        (void)rcre_slice_parse_u64(mb_slice, &mb);
        uint64_t bytes = mb * 1024ULL * 1024ULL;
        gm->gpus[i].os_dev_id       = (int)i;
        gm->gpus[i].total_bytes     = bytes;
        gm->gpus[i].mock_free_bytes = bytes;
    }
    return true;
}

GNP_GpuManager* gnp_gpu_init(uint32_t max_gpus,
                             uint64_t vram_per_job_mb,
                             RCRE_Arena* arena) {
    if (!arena) return nullptr;
    GNP_GpuManager* gm = (GNP_GpuManager*)rcre_arena_alloc(arena, sizeof(GNP_GpuManager), 64);
    if (!gm) return nullptr;
    memset(gm, 0, sizeof(*gm));
    gm->vram_per_job_bytes = vram_per_job_mb * 1024ULL * 1024ULL;

    const char* mock_env = getenv("GNEWP_MOCK_GPUS");
    if (mock_env && mock_env[0] != '\0') {
        const char* lag_env = getenv("GNEWP_MOCK_NVML_LAG");
        gm->mock_simulate_lag = (lag_env && strcmp(lag_env, "1") == 0);
        if (gpu_init_mock(gm, mock_env, max_gpus)) {
            return gm;
        }
    }

    const char* candidates[] = {
        "libnvidia-ml.so.1",
        "libnvidia-ml.so",
        "libnvidia-ml.dylib"
    };
    void* lib = nullptr;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        lib = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (lib) break;
    }
    if (!lib) {
        return gm; /* num_gpus == 0: graceful fallback on CPU-only / macOS hosts */
    }

    pfn_nvmlInit_v2 fn_init = nullptr;
    pfn_nvmlDeviceGetCount_v2 fn_count = nullptr;
    pfn_nvmlDeviceGetHandleByIndex_v2 fn_handle = nullptr;

    LOAD_NVML_SYM(lib, fn_init, "nvmlInit_v2");
    LOAD_NVML_SYM(lib, gm->fn_shutdown, "nvmlShutdown");
    LOAD_NVML_SYM(lib, fn_count, "nvmlDeviceGetCount_v2");
    LOAD_NVML_SYM(lib, fn_handle, "nvmlDeviceGetHandleByIndex_v2");
    LOAD_NVML_SYM(lib, gm->fn_mem_info, "nvmlDeviceGetMemoryInfo");

    if (!fn_init || !fn_count || !fn_handle || !gm->fn_mem_info || fn_init() != 0) {
        (void)dlclose(lib);
        gm->fn_shutdown = nullptr;
        gm->fn_mem_info = nullptr;
        return gm;
    }

    unsigned int dev_count = 0;
    if (fn_count(&dev_count) != 0 || dev_count == 0) {
        if (gm->fn_shutdown) (void)gm->fn_shutdown();
        (void)dlclose(lib);
        return gm;
    }

    if (dev_count > GNP_MAX_GPUS) dev_count = GNP_MAX_GPUS;
    if (max_gpus > 0 && dev_count > max_gpus) dev_count = max_gpus;

    gm->dl_handle = lib;
    uint32_t valid = 0;
    for (unsigned int i = 0; i < dev_count; ++i) {
        nvmlDevice_t h = nullptr;
        if (fn_handle(i, &h) == 0) {
            nvmlMemory_t mem = {0};
            (void)gm->fn_mem_info(h, &mem);
            gm->gpus[valid].os_dev_id   = (int)i;
            gm->gpus[valid].handle      = h;
            gm->gpus[valid].total_bytes = (uint64_t)mem.total;
            valid++;
        }
    }
    gm->num_gpus = valid;
    return gm;
}

uint32_t gnp_gpu_count(const GNP_GpuManager* gm) {
    return gm ? gm->num_gpus : 0;
}

static uint64_t sweep_active_holds_bytes(GpuSlotInfo* g, uint64_t now_ns, uint64_t per_job_bytes) {
    uint64_t reserved = 0;
    for (size_t k = 0; k < GNP_MAX_HOLDS_PER_GPU; ++k) {
        if (g->hold_until_ns[k] != 0) {
            if (now_ns >= g->hold_until_ns[k]) {
                g->hold_until_ns[k] = 0;
            } else {
                reserved += per_job_bytes;
            }
        }
    }
    return reserved;
}

static void record_launch_hold(GpuSlotInfo* g, uint64_t expiry_ns) {
    size_t oldest_idx = 0;
    uint64_t oldest_val = UINT64_MAX;
    for (size_t k = 0; k < GNP_MAX_HOLDS_PER_GPU; ++k) {
        if (g->hold_until_ns[k] == 0) {
            g->hold_until_ns[k] = expiry_ns;
            return;
        }
        if (g->hold_until_ns[k] < oldest_val) {
            oldest_val = g->hold_until_ns[k];
            oldest_idx = k;
        }
    }
    g->hold_until_ns[oldest_idx] = expiry_ns;
}

int32_t gnp_gpu_acquire(GNP_GpuManager* gm, uint64_t now_ns) {
    if (!gm || gm->num_gpus == 0) return -1;

    uint64_t need = gm->vram_per_job_bytes;

    /* Round-robin across eligible GPUs, preferring least-loaded device */
    int32_t best_idx = -1;
    uint32_t best_active = UINT32_MAX;

    for (uint32_t step = 0; step < gm->num_gpus; ++step) {
        uint32_t idx = (gm->rr_cursor + step) % gm->num_gpus;
        GpuSlotInfo* g = &gm->gpus[idx];

        uint64_t pending_bytes = sweep_active_holds_bytes(g, now_ns, need);
        uint64_t effective_free = 0;

        if (gm->is_mock && !gm->mock_simulate_lag) {
            effective_free = g->mock_free_bytes;
        } else if (gm->is_mock && gm->mock_simulate_lag) {
            uint64_t live_free = g->mock_free_bytes;
            effective_free = (live_free > pending_bytes) ? (live_free - pending_bytes) : 0;
        } else if (gm->fn_mem_info) {
            nvmlMemory_t mem = {0};
            if (gm->fn_mem_info(g->handle, &mem) == 0) {
                uint64_t live_free = (uint64_t)mem.free;
                effective_free = (live_free > pending_bytes) ? (live_free - pending_bytes) : 0;
            }
        }

        if (need == 0 || effective_free >= need) {
            if (g->active_jobs < best_active) {
                best_active = g->active_jobs;
                best_idx = (int32_t)idx;
                if (best_active == 0) break;
            }
        }
    }

    if (best_idx < 0) {
        return -1;
    }

    GpuSlotInfo* chosen = &gm->gpus[best_idx];
    chosen->active_jobs++;
    if (gm->is_mock && !gm->mock_simulate_lag) {
        if (chosen->mock_free_bytes >= need) {
            chosen->mock_free_bytes -= need;
        }
    } else if (need > 0) {
        record_launch_hold(chosen, now_ns + NVML_RESERVATION_HOLD_NS);
    }

    gm->rr_cursor = ((uint32_t)best_idx + 1) % gm->num_gpus;
    return best_idx;
}

void gnp_gpu_release(GNP_GpuManager* gm, int32_t gpu_idx, uint64_t now_ns) {
    if (!gm || gpu_idx < 0 || (uint32_t)gpu_idx >= gm->num_gpus) return;
    GpuSlotInfo* g = &gm->gpus[gpu_idx];
    if (g->active_jobs > 0) {
        g->active_jobs--;
    }
    uint64_t need = gm->vram_per_job_bytes;
    if (gm->is_mock && !gm->mock_simulate_lag) {
        g->mock_free_bytes += need;
        if (g->mock_free_bytes > g->total_bytes) {
            g->mock_free_bytes = g->total_bytes;
        }
    } else {
        /* Sweep only holds that have genuinely reached NVML_RESERVATION_HOLD_NS.
         * Keeping unexpired holds intact prevents early-crash double-booking (B5)
         * AND stops older job completions from erasing newer in-flight holds. */
        (void)sweep_active_holds_bytes(g, now_ns, need);
    }
}

int gnp_gpu_device_id(const GNP_GpuManager* gm, int32_t gpu_idx) {
    if (!gm || gpu_idx < 0 || (uint32_t)gpu_idx >= gm->num_gpus) return -1;
    return gm->gpus[gpu_idx].os_dev_id;
}

void gnp_gpu_shutdown(GNP_GpuManager* gm) {
    if (!gm) return;
    if (gm->dl_handle) {
        if (gm->fn_shutdown) {
            (void)gm->fn_shutdown();
        }
        (void)dlclose(gm->dl_handle);
        gm->dl_handle = nullptr;
    }
}
