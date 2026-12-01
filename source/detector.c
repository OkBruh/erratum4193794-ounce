#include "detector.h"

#include <malloc.h>
#include <stdalign.h>
#include <string.h>

#define DET_STOP_SENTINEL UINT64_MAX

// Cache-line separated state to avoid false sharing between cores.
static alignas(64) volatile u64 g_go = 0;
static alignas(64) volatile u64 g_done = 0;
static alignas(64) volatile u64 g_sentinel_log = 0;
static alignas(64) volatile u64 g_pressure_lines = 0;
static alignas(64) volatile u32 g_variant = DET_VARIANT_STR;
static alignas(64) volatile s32 g_writer_reported_core = -1;

static u8 *g_region = NULL;
static volatile u64 *g_scratch = NULL;
static Thread g_writer_thread;
static bool g_writer_started = false;
static bool g_initialized = false;
static s32 g_main_core = -1;
static s32 g_writer_core = -1;
static u64 g_rng_state = 0x9e3779b97f4a7c15ULL;

static inline u64 ldar64(const volatile u64 *p) {
    u64 v;
    __asm__ volatile("ldar %0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static inline void stlr64(volatile u64 *p, u64 v) {
    __asm__ volatile("stlr %0, [%1]" :: "r"(v), "r"(p) : "memory");
}

static inline void store_target(u64 v) {
    volatile u64 *target = (volatile u64 *)g_region;
    switch (g_variant) {
        case DET_VARIANT_STNP:
            __asm__ volatile("stnp %0, %0, [%1]" :: "r"(v), "r"(target) : "memory");
            break;
        case DET_VARIANT_STP:
            __asm__ volatile("stp %0, %0, [%1]" :: "r"(v), "r"(target) : "memory");
            break;
        case DET_VARIANT_STR:
        default:
            *target = v;
            break;
    }
}

static inline u64 rng_next(void) {
    u64 x = g_rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_rng_state = x ? x : 0x243f6a8885a308d3ULL;
    return g_rng_state;
}

static inline void spin_cycles(u64 n) {
    for (u64 i = 0; i < n; i++) {
        __asm__ volatile("" ::: "memory");
    }
}

// Issue volatile stores across distinct cache lines in a 4 MiB buffer so
// the compiler cannot optimize them away and lines genuinely miss L1/L2.
static void apply_pressure(u64 v, u64 *cursor) {
    u64 lines = g_pressure_lines;
    u64 idx = *cursor;
    for (u64 i = 0; i < lines; i++) {
        g_scratch[idx] = v;
        idx = (idx + 16u) & (DET_SCRATCH_WORDS - 1u);
    }
    *cursor = idx;
}

static void writer_thread_main(void *arg) {
    (void)arg;
    g_writer_reported_core = (s32)svcGetCurrentProcessorNumber();

    u64 seen = 0;
    u64 cursor = 0;
    for (;;) {
        u64 g;
        do {
            g = ldar64(&g_go);
        } while (g == seen);

        if (g == DET_STOP_SENTINEL) {
            stlr64(&g_done, DET_STOP_SENTINEL);
            break;
        }

        seen = g;
        apply_pressure(seen, &cursor);
        store_target(seen);
        stlr64(&g_done, seen);
    }
}

const char *det_variant_name(u32 variant) {
    switch (variant) {
        case DET_VARIANT_STR:  return "STR";
        case DET_VARIANT_STNP: return "STNP";
        case DET_VARIANT_STP:  return "STP";
        default:               return "UNKNOWN";
    }
}

Result det_init(DetSetupInfo *info) {
    memset(info, 0, sizeof(*info));
    info->main_core = -1;
    info->writer_core = -1;
    info->writer_reported_core = -1;

    if (g_initialized) {
        info->initialized = true;
        info->main_core = g_main_core;
        info->writer_core = g_writer_core;
        info->writer_reported_core = g_writer_reported_core;
        info->region_addr = (u64)g_region;
        info->region_size = DET_REGION_MAX_PAGES * 0x1000ULL;
        return 0;
    }

    g_rng_state ^= svcGetSystemTick();

    // Allocate page-aligned target region from heap (MemType_Heap).
    size_t region_bytes = DET_REGION_MAX_PAGES * 0x1000u;
    g_region = (u8 *)memalign(0x1000u, region_bytes);
    if (!g_region) {
        info->init_error_step = "memalign(det_region)";
        info->init_rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        return info->init_rc;
    }
    memset(g_region, 0, region_bytes);

    // Allocate 4 MiB scratch buffer for store-buffer pressure.
    size_t scratch_bytes = DET_SCRATCH_WORDS * sizeof(u64);
    g_scratch = (volatile u64 *)memalign(0x1000u, scratch_bytes);
    if (!g_scratch) {
        free(g_region);
        g_region = NULL;
        info->init_error_step = "memalign(scratch)";
        info->init_rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        return info->init_rc;
    }
    memset((void *)g_scratch, 0, scratch_bytes);

    // Query memory info for the target region.
    MemoryInfo meminfo = {0};
    u32 pageinfo = 0;
    Result rc = svcQueryMemory(&meminfo, &pageinfo, (u64)g_region);
    info->region_addr = (u64)g_region;
    info->region_size = region_bytes;
    info->mem_type = meminfo.type;
    info->mem_perm = meminfo.perm;
    if (R_FAILED(rc)) {
        info->init_error_step = "svcQueryMemory";
        info->init_rc = rc;
        det_shutdown();
        return rc;
    }

    // Smoke-test svcSetMemoryPermission on the allocated region.
    rc = svcSetMemoryPermission(g_region, 0x1000u, Perm_R);
    if (R_FAILED(rc)) {
        info->init_error_step = "svcSetMemoryPermission(Perm_R)";
        info->init_rc = rc;
        det_shutdown();
        return rc;
    }
    rc = svcSetMemoryPermission(g_region, 0x1000u, Perm_Rw);
    if (R_FAILED(rc)) {
        info->init_error_step = "svcSetMemoryPermission(Perm_Rw)";
        info->init_rc = rc;
        det_shutdown();
        return rc;
    }

    // Query allowed core mask for this process.
    u64 core_mask = 0;
    rc = svcGetInfo(&core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(rc) || core_mask == 0) {
        // Fallback: assume at least cores 0..2 if InfoType_CoreMask is unavailable.
        core_mask = 0x7u;
    }
    info->core_mask = core_mask;

    s32 cur_core = (s32)svcGetCurrentProcessorNumber();
    s32 chosen_main = cur_core;
    if (((core_mask >> chosen_main) & 1u) == 0) {
        for (s32 c = 0; c < 64; c++) {
            if ((core_mask >> c) & 1u) {
                chosen_main = c;
                break;
            }
        }
    }

    s32 chosen_writer = -1;
    for (s32 i = 1; i < 64; i++) {
        s32 c = (chosen_main + i) & 63;
        if (c != chosen_main && ((core_mask >> c) & 1u)) {
            chosen_writer = c;
            break;
        }
    }

    if (chosen_writer < 0) {
        info->init_error_step = "need >= 2 allowed cores";
        info->init_rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        det_shutdown();
        return info->init_rc;
    }

    // Pin controller (main) thread to chosen_main.
    rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, chosen_main, 1u << chosen_main);
    if (R_FAILED(rc)) {
        info->init_error_step = "svcSetThreadCoreMask(main)";
        info->init_rc = rc;
        det_shutdown();
        return rc;
    }

    s32 prio = 0x2C;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);

    g_go = 0;
    g_done = 0;
    g_writer_reported_core = -1;

    rc = threadCreate(&g_writer_thread, writer_thread_main, NULL, NULL, 0x10000, prio, chosen_writer);
    if (R_FAILED(rc)) {
        info->init_error_step = "threadCreate(writer)";
        info->init_rc = rc;
        det_shutdown();
        return rc;
    }

    // Strictly pin writer thread to chosen_writer so it cannot migrate to chosen_main.
    rc = svcSetThreadCoreMask(g_writer_thread.handle, chosen_writer, 1u << chosen_writer);
    if (R_FAILED(rc)) {
        threadClose(&g_writer_thread);
        info->init_error_step = "svcSetThreadCoreMask(writer)";
        info->init_rc = rc;
        det_shutdown();
        return rc;
    }

    rc = threadStart(&g_writer_thread);
    if (R_FAILED(rc)) {
        threadClose(&g_writer_thread);
        info->init_error_step = "threadStart(writer)";
        info->init_rc = rc;
        det_shutdown();
        return rc;
    }
    g_writer_started = true;

    // Wait briefly for writer thread to report its actual physical core.
    u64 start_ns = armTicksToNs(svcGetSystemTick());
    while (g_writer_reported_core < 0) {
        if (armTicksToNs(svcGetSystemTick()) - start_ns > 500000000ULL) {
            break;
        }
        svcSleepThread(1000000ULL);
    }

    g_main_core = (s32)svcGetCurrentProcessorNumber();
    g_writer_core = chosen_writer;
    g_initialized = true;

    info->initialized = true;
    info->main_core = g_main_core;
    info->writer_core = g_writer_core;
    info->writer_reported_core = g_writer_reported_core;
    return 0;
}

void det_shutdown(void) {
    if (g_writer_started) {
        if (g_region) {
            svcSetMemoryPermission(g_region, DET_REGION_MAX_PAGES * 0x1000u, Perm_Rw);
        }
        stlr64(&g_go, DET_STOP_SENTINEL);
        threadWaitForExit(&g_writer_thread);
        threadClose(&g_writer_thread);
        g_writer_started = false;
    }

    if (g_region) {
        svcSetMemoryPermission(g_region, DET_REGION_MAX_PAGES * 0x1000u, Perm_Rw);
        free(g_region);
        g_region = NULL;
    }

    if (g_scratch) {
        free((void *)g_scratch);
        g_scratch = NULL;
    }

    g_initialized = false;
    g_main_core = -1;
    g_writer_core = -1;
}

static u64 median_u64(u64 *arr, size_t n) {
    for (size_t i = 1; i < n; i++) {
        u64 key = arr[i];
        size_t j = i;
        while (j > 0 && arr[j - 1] > key) {
            arr[j] = arr[j - 1];
            j--;
        }
        arr[j] = key;
    }
    return arr[n / 2];
}

Result det_calibrate(u64 pressure_lines, u32 variant, u64 region_pages, DetCalibResult *out) {
    memset(out, 0, sizeof(*out));
    if (!g_initialized) {
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    if (pressure_lines > (DET_SCRATCH_WORDS / 16u) ||
        !region_pages || region_pages > DET_REGION_MAX_PAGES ||
        variant >= DET_VARIANT_COUNT) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }

    g_pressure_lines = pressure_lines;
    g_variant = variant;

    const size_t N = 64;
    u64 w_samples[64];
    u64 s_samples[64];
    u64 base = ldar64(&g_go);

    // Measure dry writer round-trip time (no permission flip).
    for (size_t i = 0; i < N; i++) {
        u64 v = ++base;
        u64 t0 = svcGetSystemTick();
        stlr64(&g_go, v);
        while (ldar64(&g_done) != v) {}
        u64 t1 = svcGetSystemTick();
        w_samples[i] = t1 - t0;
    }

    // Measure svcSetMemoryPermission(Perm_R) duration.
    u64 region_size = region_pages * 0x1000ULL;
    for (size_t i = 0; i < N; i++) {
        u64 t0 = svcGetSystemTick();
        Result rc = svcSetMemoryPermission(g_region, region_size, Perm_R);
        u64 t1 = svcGetSystemTick();
        if (R_FAILED(rc)) return rc;
        rc = svcSetMemoryPermission(g_region, region_size, Perm_Rw);
        if (R_FAILED(rc)) return rc;
        s_samples[i] = t1 - t0;
    }

    u64 w_med = median_u64(w_samples, N);
    u64 s_med = median_u64(s_samples, N);

    // Aim for the TLBI inside svcSetMemoryPermission(Perm_R) to land right at
    // store_target completion, slightly on the safe side to avoid insta-aborts.
    u64 lead = s_med / 2u;
    u64 delay = (w_med > lead) ? (w_med - lead) : 0;

    out->writer_ticks = w_med;
    out->svc_ticks = s_med;
    out->base_ticks = delay;
    return 0;
}

Result det_run_batch(const DetCombo *combo, DetBatchResult *out, volatile bool *cancel_flag) {
    memset(out, 0, sizeof(*out));
    if (!g_initialized || !combo) {
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    if (!combo->rounds || combo->rounds > DET_BATCH_MAX_ROUNDS ||
        combo->jitter_max > (1u << 22) ||
        combo->pressure_lines > (DET_SCRATCH_WORDS / 16u) ||
        !combo->drain_iters || combo->drain_iters > 200000u ||
        !combo->region_pages || combo->region_pages > DET_REGION_MAX_PAGES ||
        combo->variant >= DET_VARIANT_COUNT) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }

    g_pressure_lines = combo->pressure_lines;
    g_variant = combo->variant;

    u64 region_size = combo->region_pages * 0x1000ULL;
    volatile u64 *target = (volatile u64 *)g_region;

    u64 base = ldar64(&g_go);
    out->base_round = base;
    out->main_core = g_main_core;
    out->writer_core = g_writer_core;

    g_rng_state ^= svcGetSystemTick() + combo->rounds * 0x100000001b3ULL;

    u64 consec_anomalies = 0;

    for (u64 v = base + 1; v <= base + combo->rounds; v++) {
        if (cancel_flag && *cancel_flag) {
            break;
        }

        stlr64(&g_go, v);
        if (combo->base_ticks > 0) {
            u64 t0 = svcGetSystemTick();
            while (svcGetSystemTick() - t0 < combo->base_ticks) {}
        }
        if (combo->jitter_max > 0) {
            spin_cycles(rng_next() % (combo->jitter_max + 1u));
        }

        Result rc = svcSetMemoryPermission(g_region, region_size, Perm_R);
        if (R_FAILED(rc)) {
            out->perm_errors++;
            out->last_perm_rc = rc;
            break;
        }

        // Value immediately after SVC return (TLBI + DSB completed in kernel).
        u64 r0 = ldar64(target);
        // Post-DSB ordered store to sentinel_log.
        stlr64(&g_sentinel_log, v);

        // Drain window while page is still Perm_R.
        u64 vmax = r0;
        for (u64 i = 0; i < combo->drain_iters; i++) {
            u64 cur = ldar64(target);
            if (cur > vmax) vmax = cur;
        }

        rc = svcSetMemoryPermission(g_region, region_size, Perm_Rw);
        if (R_FAILED(rc)) {
            out->perm_errors++;
            out->last_perm_rc = rc;
            break;
        }

        // Bounded join on writer completion.
        u64 since_ns = armTicksToNs(svcGetSystemTick());
        bool lost = false;
        while (ldar64(&g_done) != v) {
            if (armTicksToNs(svcGetSystemTick()) - since_ns > DET_JOIN_TIMEOUT_NS) {
                lost = true;
                break;
            }
        }
        if (lost) {
            out->stuck++;
            break;
        }

        u64 vfinal = ldar64(target);
        out->done_rounds++;

        if (vfinal != v) {
            out->anomalies++;
            consec_anomalies++;
            if (consec_anomalies >= 3) {
                break;
            }
            continue;
        }
        consec_anomalies = 0;

        if (r0 == v) {
            out->misses++;
        } else if (vmax == v) {
            out->hits++;
            out->last_hit_round = v;
            out->last_r0 = r0;
            out->last_vmax = vmax;
        } else {
            out->borderline++;
        }
    }

    return 0;
}
