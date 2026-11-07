/**
 * @file main.c
 * @brief GNew Parallel (gnewp) Entry Point — Powered by ISO C23 & RCRE v1.1
 */

#include "gnewp.h"
#include <stdio.h>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

int main(int argc, char** argv) {
    /* 1. Probe silicon ISA (ARM NEON / x86 AVX2) & asymmetric CPU topology */
    rcre_hal_init();

    /* 2. Allocate persistent configuration & slot metadata arena (32 MiB) */
    RCRE_Arena* perm_arena = rcre_arena_create(32ULL * 1024ULL * 1024ULL);
    if (!perm_arena) {
        fprintf(stderr, "gnewp: fatal out of memory initializing RCRE_Arena\n");
        return 1;
    }

    GNP_Config cfg;
    bool help_or_ver = false;
    if (gnp_cli_parse(argc, (const char* const*)argv, perm_arena, &cfg, &help_or_ver) != 0) {
        rcre_arena_destroy(perm_arena);
        return 255;
    }
    if (help_or_ver) {
        rcre_arena_destroy(perm_arena);
        return 0;
    }

#if defined(__APPLE__)
    /* Steer orchestrator onto P-cores when --cores=perf so spawned children inherit P-core QoS */
    if (cfg.core_policy == GNP_CORES_PERF) {
        (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    }
#endif

    RCRE_ProfContext* prof = nullptr;
    if (cfg.profile_path != nullptr) {
        prof = rcre_prof_init(65536);
    }

    RCRE_ProfScope total_scope = {0};
    if (prof) {
        total_scope = rcre_prof_scope_begin(prof, "gnewp_total_execution");
    }

    int exit_status = gnp_engine_run(&cfg, perm_arena, prof);

    if (prof) {
        (void)rcre_prof_scope_end(&total_scope);
        rcre_prof_sample_rss(prof);
        rcre_prof_sample_arena(prof, perm_arena);
        RCRE_Slice pslice = rcre_slice_from_cstr(cfg.profile_path);
        if (rcre_slice_ends_with(pslice, rcre_slice_from_cstr(".html"))) {
            (void)rcre_prof_export_html(prof, cfg.profile_path);
        } else {
            (void)rcre_prof_export_perfetto_json(prof, cfg.profile_path);
        }
        rcre_prof_free(prof);
    }

    rcre_arena_destroy(perm_arena);
    return exit_status;
}
