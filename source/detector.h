#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <switch.h>

#define DET_REGION_MAX_PAGES 64u
#define DET_SCRATCH_WORDS    524288u   // 4 MiB (exceeds L1/L2 to force cache misses)
#define DET_JOIN_TIMEOUT_NS  50000000ULL // 50 ms in ns
#define DET_BATCH_MAX_ROUNDS 500000u

typedef enum {
    DET_VARIANT_STR  = 0,
    DET_VARIANT_STNP = 1,
    DET_VARIANT_STP  = 2,
    DET_VARIANT_COUNT = 3
} DetVariant;

typedef struct {
    u64 rounds;
    u64 base_ticks;
    u64 jitter_max;
    u64 pressure_lines;
    u64 drain_iters;
    u64 region_pages;
    u32 variant;
} DetCombo;

typedef struct {
    u64 writer_ticks;
    u64 svc_ticks;
    u64 base_ticks;
} DetCalibResult;

typedef struct {
    u64 done_rounds;
    u64 hits;
    u64 misses;
    u64 borderline;
    u64 anomalies;
    u64 stuck;
    u64 perm_errors;
    Result last_perm_rc;
    u64 last_hit_round;
    u64 last_r0;
    u64 last_vmax;
    u64 base_round;
    s32 main_core;
    s32 writer_core;
} DetBatchResult;

typedef struct {
    bool initialized;
    u64 core_mask;
    s32 main_core;
    s32 writer_core;
    s32 writer_reported_core;
    u64 region_addr;
    u64 region_size;
    u32 mem_type;
    u32 mem_perm;
    Result init_rc;
    const char *init_error_step;
} DetSetupInfo;

Result det_init(DetSetupInfo *info);
void det_shutdown(void);

Result det_calibrate(u64 pressure_lines, u32 variant, u64 region_pages, DetCalibResult *out);
Result det_run_batch(const DetCombo *combo, DetBatchResult *out, volatile bool *cancel_flag);
const char *det_variant_name(u32 variant);
