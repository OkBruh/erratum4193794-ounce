#include "detector.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_DIR        "sdmc:/switch/erratum4193794"
#define LOG_PATH       LOG_DIR "/detector-log.jsonl"
#define CHECKPOINT_PATH LOG_DIR "/detector-checkpoint.txt"

#define SWEEP_ROUNDS_PER_COMBO 200000ULL
#define SWEEP_CHUNK_ROUNDS     25000ULL
#define SWEEP_DRAIN_ITERS      4000ULL

static const u64 kRegions[]   = { 1, 64 };
static const u32 kVariants[]  = { DET_VARIANT_STR, DET_VARIANT_STNP, DET_VARIANT_STP };
static const u64 kPressures[] = { 0, 8, 32, 128, 512 };
static const u64 kJitters[]   = { 0, 32, 256, 2048, 65536 };

#define NUM_REGIONS   (sizeof(kRegions) / sizeof(kRegions[0]))
#define NUM_VARIANTS  (sizeof(kVariants) / sizeof(kVariants[0]))
#define NUM_PRESSURES (sizeof(kPressures) / sizeof(kPressures[0]))
#define NUM_JITTERS   (sizeof(kJitters) / sizeof(kJitters[0]))
#define TOTAL_COMBOS  (NUM_REGIONS * NUM_VARIANTS * NUM_PRESSURES * NUM_JITTERS)

static void ensure_log_dir(void) {
    mkdir("sdmc:/switch", 0777);
    mkdir(LOG_DIR, 0777);
}

static void log_jsonl(const char *line) {
    ensure_log_dir();
    FILE *f = fopen(LOG_PATH, "a");
    if (!f) return;
    fprintf(f, "%s\n", line);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

static void get_combo(size_t index, DetCombo *out) {
    size_t j = index % NUM_JITTERS;
    index /= NUM_JITTERS;
    size_t p = index % NUM_PRESSURES;
    index /= NUM_PRESSURES;
    size_t v = index % NUM_VARIANTS;
    index /= NUM_VARIANTS;
    size_t r = index % NUM_REGIONS;

    out->rounds = SWEEP_ROUNDS_PER_COMBO;
    out->base_ticks = 0;
    out->jitter_max = kJitters[j];
    out->pressure_lines = kPressures[p];
    out->drain_iters = SWEEP_DRAIN_ITERS;
    out->region_pages = kRegions[r];
    out->variant = kVariants[v];
}

typedef struct {
    int next_index;
    int in_progress_index;
    int abort_count;
} Checkpoint;

static void checkpoint_save(const Checkpoint *cp) {
    ensure_log_dir();
    FILE *f = fopen(CHECKPOINT_PATH, "w");
    if (!f) return;
    fprintf(f, "next=%d\nin_progress=%d\naborts=%d\n",
            cp->next_index, cp->in_progress_index, cp->abort_count);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

static void checkpoint_load(Checkpoint *cp) {
    cp->next_index = 0;
    cp->in_progress_index = -1;
    cp->abort_count = 0;

    FILE *f = fopen(CHECKPOINT_PATH, "r");
    if (!f) return;
    char buf[128];
    while (fgets(buf, sizeof(buf), f)) {
        int val = 0;
        if (sscanf(buf, "next=%d", &val) == 1) cp->next_index = val;
        else if (sscanf(buf, "in_progress=%d", &val) == 1) cp->in_progress_index = val;
        else if (sscanf(buf, "aborts=%d", &val) == 1) cp->abort_count = val;
    }
    fclose(f);
}

static void log_setup(const DetSetupInfo *setup) {
    char buf[512];
    snprintf(buf, sizeof(buf),
        "{\"type\":\"setup\",\"ts\":%" PRIu64 ",\"coreMask\":\"0x%" PRIx64 "\","
        "\"mainCore\":%d,\"writerCore\":%d,\"writerReportedCore\":%d,"
        "\"regionAddr\":\"0x%" PRIx64 "\",\"regionSize\":%" PRIu64 ","
        "\"memType\":%" PRIu32 ",\"memPerm\":%" PRIu32 "}",
        (u64)time(NULL), setup->core_mask,
        setup->main_core, setup->writer_core, setup->writer_reported_core,
        setup->region_addr, setup->region_size,
        setup->mem_type, setup->mem_perm);
    log_jsonl(buf);
}

static void log_abort_candidate(int idx, const DetCombo *c) {
    char buf[512];
    snprintf(buf, sizeof(buf),
        "{\"type\":\"abort-candidate\",\"ts\":%" PRIu64 ",\"comboIndex\":%d,"
        "\"region\":%" PRIu64 ",\"variant\":\"%s\",\"pressure\":%" PRIu64 ","
        "\"jitter\":%" PRIu64 ",\"remark\":\"Process terminated mid-combo (likely healthy data abort on raced store)\"}",
        (u64)time(NULL), idx, c->region_pages, det_variant_name(c->variant),
        c->pressure_lines, c->jitter_max);
    log_jsonl(buf);
}

static void log_batch(int idx, const DetCombo *c, const DetBatchResult *r) {
    char buf[768];
    snprintf(buf, sizeof(buf),
        "{\"type\":\"%s\",\"ts\":%" PRIu64 ",\"comboIndex\":%d,"
        "\"region\":%" PRIu64 ",\"variant\":\"%s\",\"pressure\":%" PRIu64 ","
        "\"baseTicks\":%" PRIu64 ",\"jitter\":%" PRIu64 ",\"drain\":%" PRIu64 ","
        "\"rounds\":%" PRIu64 ",\"hits\":%" PRIu64 ",\"misses\":%" PRIu64 ","
        "\"borderline\":%" PRIu64 ",\"anomalies\":%" PRIu64 ",\"stuck\":%" PRIu64 ","
        "\"permErrors\":%" PRIu64 ",\"lastPermRc\":\"0x%08" PRIx32 "\","
        "\"lastHitRound\":%" PRIu64 ",\"lastR0\":%" PRIu64 ",\"lastVmax\":%" PRIu64 ","
        "\"mainCore\":%d,\"writerCore\":%d}",
        r->hits > 0 ? "HIT" : "batch",
        (u64)time(NULL), idx,
        c->region_pages, det_variant_name(c->variant), c->pressure_lines,
        c->base_ticks, c->jitter_max, c->drain_iters,
        r->done_rounds, r->hits, r->misses,
        r->borderline, r->anomalies, r->stuck,
        r->perm_errors, r->last_perm_rc,
        r->last_hit_round, r->last_r0, r->last_vmax,
        r->main_core, r->writer_core);
    log_jsonl(buf);
}

static void print_header(const DetSetupInfo *setup, const Checkpoint *cp) {
    printf("=== ARM Erratum 4193794 / CVE-2025-10263 Detector (Kaihen NRO) ===\n");
    printf("CoreMask: 0x%" PRIx64 " | Main: core %d | Writer: core %d (reported: %d)\n",
           setup->core_mask, setup->main_core, setup->writer_core, setup->writer_reported_core);
    printf("Region:   0x%" PRIx64 " (%" PRIu64 " KiB) | MemType: %u | Perm: %u\n",
           setup->region_addr, setup->region_size / 1024u, setup->mem_type, setup->mem_perm);
    printf("Log:      %s\n", LOG_PATH);
    printf("Progress: %d / %zu combos | Prior aborts: %d\n",
           cp->next_index, (size_t)TOTAL_COMBOS, cp->abort_count);
    printf("------------------------------------------------------------------\n");
    printf("[A] Start/Resume Sweep  [X] Quick Smoke Test  [Y] Reset  [+] Exit\n");
    printf("During sweep: [B] Pause  [+] Exit\n\n");
    consoleUpdate(NULL);
}

static void run_combo_chunked(int combo_idx, const DetCombo *combo, PadState *pad,
                              bool *hit_found, bool *paused, bool *want_exit) {
    DetBatchResult total = {0};
    total.main_core = -1;
    total.writer_core = -1;

    u64 remaining = combo->rounds;
    volatile bool cancel = false;

    while (remaining > 0 && !cancel) {
        DetCombo chunk = *combo;
        chunk.rounds = remaining > SWEEP_CHUNK_ROUNDS ? SWEEP_CHUNK_ROUNDS : remaining;

        DetBatchResult part = {0};
        Result rc = det_run_batch(&chunk, &part, &cancel);

        total.done_rounds += part.done_rounds;
        total.hits        += part.hits;
        total.misses      += part.misses;
        total.borderline  += part.borderline;
        total.anomalies   += part.anomalies;
        total.stuck       += part.stuck;
        total.perm_errors += part.perm_errors;
        if (part.last_perm_rc) total.last_perm_rc = part.last_perm_rc;
        if (part.hits > 0) {
            total.last_hit_round = part.last_hit_round;
            total.last_r0 = part.last_r0;
            total.last_vmax = part.last_vmax;
        }
        total.main_core = part.main_core;
        total.writer_core = part.writer_core;

        if (R_FAILED(rc) || part.perm_errors > 0 || part.stuck > 0 || part.hits > 0) {
            break;
        }
        remaining -= chunk.rounds;

        padUpdate(pad);
        u64 kDown = padGetButtonsDown(pad);
        if (kDown & HidNpadButton_Plus) {
            *want_exit = true;
            cancel = true;
        } else if (kDown & HidNpadButton_B) {
            *paused = true;
            cancel = true;
        }
        consoleUpdate(NULL);
    }

    log_batch(combo_idx, combo, &total);

    printf("[%3d/%zu] reg=%2" PRIu64 " %-4s P=%3" PRIu64 " bt=%3" PRIu64 " J=%5" PRIu64 " | "
           "rnd=%" PRIu64 " HIT=%" PRIu64 " miss=%" PRIu64 " bdr=%" PRIu64 "\n",
           combo_idx + 1, (size_t)TOTAL_COMBOS,
           combo->region_pages, det_variant_name(combo->variant),
           combo->pressure_lines, combo->base_ticks, combo->jitter_max,
           total.done_rounds, total.hits, total.misses,
           total.borderline);
    consoleUpdate(NULL);

    if (total.hits > 0) {
        *hit_found = true;
        printf("\n*** HIT DETECTED! round=%" PRIu64 " r0=%" PRIu64 " vmax=%" PRIu64 " ***\n",
               total.last_hit_round, total.last_r0, total.last_vmax);
        printf("See %s for full record.\n\n", LOG_PATH);
        consoleUpdate(NULL);
    }
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    DetSetupInfo setup = {0};
    Result init_rc = det_init(&setup);
    if (R_FAILED(init_rc)) {
        printf("Detector init FAILED at step '%s' with rc=0x%08" PRIx32 "\n",
               setup.init_error_step ? setup.init_error_step : "unknown", init_rc);
        printf("CoreMask=0x%" PRIx64 " Region=0x%" PRIx64 " MemType=%u Perm=%u\n",
               setup.core_mask, setup.region_addr, setup.mem_type, setup.mem_perm);
        printf("\nPress [+] to exit.\n");
        consoleUpdate(NULL);

        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
            consoleUpdate(NULL);
        }
        consoleExit(NULL);
        return 0;
    }

    log_setup(&setup);

    Checkpoint cp = {0};
    checkpoint_load(&cp);

    // If a previous run crashed mid-combo (healthy data abort), record it and advance.
    bool recovered_abort = false;
    int aborted_idx = -1;
    if (cp.in_progress_index >= 0 && cp.in_progress_index < (int)TOTAL_COMBOS) {
        DetCombo aborted_combo = {0};
        get_combo((size_t)cp.in_progress_index, &aborted_combo);
        log_abort_candidate(cp.in_progress_index, &aborted_combo);
        aborted_idx = cp.in_progress_index;
        cp.abort_count++;
        cp.next_index = cp.in_progress_index + 1;
        cp.in_progress_index = -1;
        checkpoint_save(&cp);
        recovered_abort = true;
    }

    print_header(&setup, &cp);
    if (recovered_abort) {
        printf("Recovered from prior crash on combo %d (logged as abort-candidate).\n\n",
               aborted_idx + 1);
        consoleUpdate(NULL);
    }

    bool running_sweep = false;
    bool want_exit = false;

    while (appletMainLoop() && !want_exit) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);

        if (kDown & HidNpadButton_Plus) {
            break;
        }

        if (!running_sweep) {
            if (kDown & HidNpadButton_A) {
                if (cp.next_index >= (int)TOTAL_COMBOS) {
                    printf("Sweep already complete! Press [Y] to reset.\n");
                    consoleUpdate(NULL);
                } else {
                    running_sweep = true;
                    printf("Starting/resuming sweep at combo %d/%zu...\n",
                           cp.next_index + 1, (size_t)TOTAL_COMBOS);
                    consoleUpdate(NULL);
                }
            } else if (kDown & HidNpadButton_X) {
                DetCombo smoke = {
                    .rounds = 10000,
                    .jitter_max = 64,
                    .pressure_lines = 16,
                    .drain_iters = 500,
                    .region_pages = 1,
                    .variant = DET_VARIANT_STR
                };
                printf("Running quick smoke test (10000 rounds)...\n");
                consoleUpdate(NULL);
                bool hit = false, paused = false;
                run_combo_chunked(-1, &smoke, &pad, &hit, &paused, &want_exit);
            } else if (kDown & HidNpadButton_Y) {
                cp.next_index = 0;
                cp.in_progress_index = -1;
                cp.abort_count = 0;
                checkpoint_save(&cp);
                consoleClear();
                print_header(&setup, &cp);
                printf("Checkpoint reset to 0.\n\n");
                consoleUpdate(NULL);
            }
        } else {
            if (cp.next_index >= (int)TOTAL_COMBOS) {
                running_sweep = false;
                printf("\nSweep complete without hits! Log: %s\n", LOG_PATH);
                consoleUpdate(NULL);
                continue;
            }

            DetCombo combo = {0};
            get_combo((size_t)cp.next_index, &combo);

            DetCalibResult calib = {0};
            if (R_SUCCEEDED(det_calibrate(combo.pressure_lines, combo.variant, combo.region_pages, &calib))) {
                combo.base_ticks = calib.base_ticks;
            }

            // Persist in_progress BEFORE running so a data abort is detected on next boot.
            cp.in_progress_index = cp.next_index;
            checkpoint_save(&cp);

            bool hit = false, paused = false;
            run_combo_chunked(cp.next_index, &combo, &pad, &hit, &paused, &want_exit);

            cp.in_progress_index = -1;
            if (!paused && !want_exit) {
                cp.next_index++;
            }
            checkpoint_save(&cp);

            if (hit || paused) {
                running_sweep = false;
                if (paused) {
                    printf("Paused at combo %d/%zu. Press [A] to resume.\n",
                           cp.next_index + 1, (size_t)TOTAL_COMBOS);
                    consoleUpdate(NULL);
                }
            }
        }

        consoleUpdate(NULL);
    }

    det_shutdown();
    consoleExit(NULL);
    return 0;
}
