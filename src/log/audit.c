/**
 * @file audit.c
 * @brief GNew Parallel — Resource Utilization & Efficiency Audit Engine
 *
 * Implements low-level telemetry analysis, core saturation equations,
 * bottleneck classification (Compute-bound, I/O-bound, Oversubscribed,
 * Memory-constrained), and terminal/JSON/CSV reporting.
 */

#include "gnewp.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

/* ========================================================================= */
/* Host Memory Detection                                                     */
/* ========================================================================= */

uint64_t gnp_host_physical_ram_bytes(void) {
#if defined(__APPLE__)
    int64_t mem = 0;
    size_t len = sizeof(mem);
    if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0 && mem > 0) {
        return (uint64_t)mem;
    }
#elif defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    long pages = sysconf(_SC_PHYS_PAGES);
    long psize = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psize > 0) {
        return (uint64_t)pages * (uint64_t)psize;
    }
#endif
    return 0;
}

/* ========================================================================= */
/* Mathematical Analysis & Heuristic Decision Tree                           */
/* ========================================================================= */

void gnp_audit_compute(GNP_ResourceAudit* a) {
    if (!a) return;

    size_t slots = (a->slots > 0) ? a->slots : 1;
    double wall_sec = (double)a->wall_time_ns * 1e-9;
    double user_sec = (double)a->total_user_ns * 1e-9;
    double sys_sec  = (double)a->total_sys_ns  * 1e-9;
    double total_cpu_sec = user_sec + sys_sec;
    double budget_sec = (double)slots * wall_sec;

    if (budget_sec > 0.0) {
        a->cpu_efficiency_pct = (total_cpu_sec / budget_sec) * 100.0;
        a->cpu_user_pct       = (user_sec / budget_sec) * 100.0;
        a->cpu_sys_pct        = (sys_sec  / budget_sec) * 100.0;
    } else {
        a->cpu_efficiency_pct = 0.0;
        a->cpu_user_pct       = 0.0;
        a->cpu_sys_pct        = 0.0;
    }

    if (wall_sec > 0.0) {
        a->active_cores_eq = total_cpu_sec / wall_sec;
    } else {
        a->active_cores_eq = 0.0;
    }

    uint64_t total_csw = a->total_vol_csw + a->total_invol_csw;
    if (total_csw > 0) {
        a->contention_idx_pct = ((double)a->total_invol_csw / (double)total_csw) * 100.0;
    } else {
        a->contention_idx_pct = 0.0;
    }

    /* Estimated concurrent peak RAM */
    a->est_peak_ram_bytes = slots * a->peak_job_rss_bytes;
    if (a->host_ram_bytes > 0 && a->est_peak_ram_bytes > a->host_ram_bytes) {
        a->est_peak_ram_bytes = a->host_ram_bytes;
    }

    /* Heuristic classification rules */
    uint64_t swap_thrash_threshold = (a->jobs_completed * 50) + 500;
    bool memory_exhausted = (a->host_ram_bytes > 0 && a->est_peak_ram_bytes >= (a->host_ram_bytes * 90) / 100);

    if (a->total_majflt > swap_thrash_threshold || (memory_exhausted && a->total_majflt > a->jobs_completed * 10)) {
        a->classification      = GNP_CLASS_MEMORY_CONSTRAINED;
        a->classification_str  = "MEMORY CONSTRAINED (Paging to disk)";
        a->diagnosis_str       = "Swap thrashing detected from excessive physical disk paging.";
        a->recommendation_str  = "Reduce concurrency (-j) to fit aggregate memory footprint within physical RAM and prevent kernel OOM killer.";
    } else if (a->cpu_efficiency_pct > 115.0 || (a->cpu_efficiency_pct > 105.0 && a->total_invol_csw > (a->jobs_completed * 200))) {
        a->classification      = GNP_CLASS_OVERSUBSCRIBED;
        a->classification_str  = "OVERSUBSCRIBED (CPU Core Contention)";
        a->diagnosis_str       = "Child processes appear to be multi-threaded (e.g., OpenMP, BLAS) and contending for physical CPU cores.";
        a->recommendation_str  = "Reduce job slots (-j) or set OMP_NUM_THREADS=1 / MKL_NUM_THREADS=1 to eliminate scheduler thrashing.";
    } else if (a->cpu_efficiency_pct < 65.0 && (a->total_in_blocks > 100 || a->total_out_blocks > 100 ||
               (a->total_vol_csw > a->total_invol_csw * 10 && a->total_vol_csw > 200))) {
        a->classification      = GNP_CLASS_IO_BOUND;
        a->classification_str  = "I/O-BOUND (Storage / Pipe Latency)";
        a->diagnosis_str       = "Workload spends dominant time waiting on storage I/O, IPC, or disk bandwidth.";
        a->recommendation_str  = "Increasing -j will not improve throughput. Suggest staging inputs on NVMe SSD, tmpfs (/dev/shm), or fast scratch storage.";
    } else if (a->cpu_efficiency_pct < 70.0 && a->slots < (size_t)a->host_logical_cores && a->jobs_completed > 0) {
        a->classification      = GNP_CLASS_UNDERSUBSCRIBED;
        a->classification_str  = "UNDERSUBSCRIBED (Unused CPU Capacity)";
        a->diagnosis_str       = "Allocated concurrency does not fully saturate available CPU cores.";
        a->recommendation_str  = "Host has idle CPU capacity. Safely increase -j up to logical core count to maximize throughput.";
    } else {
        a->classification      = GNP_CLASS_COMPUTE_BOUND;
        a->classification_str  = "COMPUTE-BOUND (Optimal CPU Saturation)";
        a->diagnosis_str       = "Workload fully saturates assigned CPU cores with minimal contention.";
        a->recommendation_str  = "Optimal concurrency achieved. Resources are utilized at their utmost.";
    }
}

/* ========================================================================= */
/* Formatting Helpers                                                        */
/* ========================================================================= */

static void format_bytes(uint64_t bytes, char* buf, size_t cap) {
    if (bytes == 0) {
        snprintf(buf, cap, "0 B");
        return;
    }
    const char* units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    size_t u = 0;
    double val = (double)bytes;
    while (val >= 1024.0 && u < 4) {
        val /= 1024.0;
        u++;
    }
    if (u == 0) {
        snprintf(buf, cap, "%" PRIu64 " B", bytes);
    } else {
        snprintf(buf, cap, "%.2f %s", val, units[u]);
    }
}

static void format_gauge(double pct, char* buf, size_t cap, size_t width) {
    if (width == 0 || cap == 0) return;
    if (pct < 0.0) pct = 0.0;
    if (pct > 200.0) pct = 200.0;

    double ratio = pct / 100.0;
    if (ratio > 1.0) ratio = 1.0;
    size_t filled = (size_t)(ratio * (double)width);
    if (filled > width) filled = width;

    size_t pos = 0;
    if (pos + 1 < cap) buf[pos++] = '[';
    for (size_t i = 0; i < width && pos + 4 < cap; ++i) {
        if (i < filled) {
            /* UTF-8 full block: 0xE2 0x96 0x88 */
            buf[pos++] = (char)0xE2;
            buf[pos++] = (char)0x96;
            buf[pos++] = (char)0x88;
        } else {
            /* UTF-8 light shade: 0xE2 0x96 0x91 */
            buf[pos++] = (char)0xE2;
            buf[pos++] = (char)0x96;
            buf[pos++] = (char)0x91;
        }
    }
    if (pos + 1 < cap) buf[pos++] = ']';
    buf[pos] = '\0';
}

/* ========================================================================= */
/* Report Renderers                                                          */
/* ========================================================================= */

static void print_table_report(const GNP_ResourceAudit* a, FILE* out) {
    bool tty = (isatty(fileno(out)) != 0);

    const char* c_reset  = tty ? "\033[0m"  : "";
    const char* c_bold   = tty ? "\033[1m"  : "";
    const char* c_cyan   = tty ? "\033[36m" : "";
    const char* c_green  = tty ? "\033[32m" : "";
    const char* c_yellow = tty ? "\033[33m" : "";
    const char* c_red    = tty ? "\033[31m" : "";
    const char* c_dim    = tty ? "\033[2m"  : "";

    /* Determine color for efficiency & classification */
    const char* eff_color = c_green;
    if (a->cpu_efficiency_pct > 115.0 || a->cpu_efficiency_pct < 60.0) {
        eff_color = (a->cpu_efficiency_pct > 115.0) ? c_red : c_yellow;
    }

    char gauge_buf[128];
    format_gauge(a->cpu_efficiency_pct, gauge_buf, sizeof(gauge_buf), 20);

    char peak_rss_buf[64];
    format_bytes(a->peak_job_rss_bytes, peak_rss_buf, sizeof(peak_rss_buf));

    char agg_rss_buf[64];
    format_bytes(a->est_peak_ram_bytes, agg_rss_buf, sizeof(agg_rss_buf));

    char host_ram_buf[64];
    format_bytes(a->host_ram_bytes, host_ram_buf, sizeof(host_ram_buf));

    uint64_t ram_free = (a->host_ram_bytes > a->est_peak_ram_bytes)
                      ? (a->host_ram_bytes - a->est_peak_ram_bytes) : 0;
    char free_ram_buf[64];
    format_bytes(ram_free, free_ram_buf, sizeof(free_ram_buf));

    double ram_pct = (a->host_ram_bytes > 0)
                   ? ((double)a->est_peak_ram_bytes / (double)a->host_ram_bytes) * 100.0 : 0.0;

    double wall_s = (double)a->wall_time_ns * 1e-9;
    double user_s = (double)a->total_user_ns * 1e-9;
    double sys_s  = (double)a->total_sys_ns * 1e-9;

    fprintf(out, "\n%s%s=================== GNew Parallel Resource Efficiency Audit ===================%s\n",
            c_bold, c_cyan, c_reset);

    fprintf(out, "%sExecution Summary:%s\n", c_bold, c_reset);
    fprintf(out, "  Jobs Completed:      %" PRIu64 " / %" PRIu64 " (%d failed, %" PRIu64 " retried)\n",
            a->jobs_completed, a->jobs_completed + a->jobs_failed,
            (int)a->jobs_failed, a->jobs_retried);
    fprintf(out, "  Wall Clock Time:     %.3f s\n", wall_s);
    fprintf(out, "  Concurrency (-j):    %zu worker slots on %u host cores (%u Perf, %u Eff)\n\n",
            a->slots, a->host_logical_cores, a->host_perf_cores, a->host_eff_cores);

    fprintf(out, "%sResource Saturation & Efficiency:%s\n", c_bold, c_reset);
    fprintf(out, "  CPU Efficiency:      %s%s%.1f%%%s %s (Target: 85-100%%)\n",
            c_bold, eff_color, a->cpu_efficiency_pct, c_reset, gauge_buf);
    fprintf(out, "    • User CPU Time:   %.3f s (%.1f%% of slot-walltime)\n",
            user_s, a->cpu_user_pct);
    fprintf(out, "    • System CPU Time: %.3f s (%.1f%% of slot-walltime)\n",
            sys_s, a->cpu_sys_pct);
    fprintf(out, "    • Active Cores Eq: %.2f / %zu cores\n",
            a->active_cores_eq, a->slots);

    bool is_high_contention = (a->contention_idx_pct > 25.0 && a->total_invol_csw > (a->jobs_completed * 100));
    const char* csw_stat = is_high_contention ? "High Contention" : "Clean";
    fprintf(out, "  Context Switching:   %" PRIu64 " voluntary, %" PRIu64 " involuntary (Contention Index: %.1f%% - %s)\n",
            a->total_vol_csw, a->total_invol_csw, a->contention_idx_pct, csw_stat);

    fprintf(out, "  Memory Peak (RSS):   %s per job | Aggregate Concurrent: ~%s\n",
            peak_rss_buf, agg_rss_buf);
    if (a->host_ram_bytes > 0) {
        fprintf(out, "  Memory Headroom:     %s free (%.1f%% of %s physical RAM)\n",
                free_ram_buf, ram_pct, host_ram_buf);
    }
    fprintf(out, "  I/O Operations:      %" PRIu64 " read blocks, %" PRIu64 " write blocks (%" PRIu64 " major page faults)\n",
            a->total_in_blocks, a->total_out_blocks, a->total_majflt);

    const char* class_color = (a->classification == GNP_CLASS_COMPUTE_BOUND) ? c_green :
                              (a->classification == GNP_CLASS_OVERSUBSCRIBED || a->classification == GNP_CLASS_MEMORY_CONSTRAINED) ? c_red : c_yellow;
    fprintf(out, "  Classification:      %s%s%s%s\n\n",
            c_bold, class_color, a->classification_str ? a->classification_str : "UNKNOWN", c_reset);

    fprintf(out, "%sDiagnostic Recommendation:%s\n", c_bold, c_reset);
    fprintf(out, "  %s %s\n",
            (a->classification == GNP_CLASS_COMPUTE_BOUND) ? "✓" : "!",
            a->diagnosis_str ? a->diagnosis_str : "");
    fprintf(out, "  %s %s\n",
            (a->classification == GNP_CLASS_COMPUTE_BOUND) ? "✓" : "→",
            a->recommendation_str ? a->recommendation_str : "");
    fprintf(out, "%s%s================================================================================%s\n",
            c_dim, c_cyan, c_reset);
}

static void print_json_report(const GNP_ResourceAudit* a, FILE* out) {
    double wall_s = (double)a->wall_time_ns * 1e-9;
    double user_s = (double)a->total_user_ns * 1e-9;
    double sys_s  = (double)a->total_sys_ns * 1e-9;

    fprintf(out, "{\n");
    fprintf(out, "  \"gnewp_version\": \"%s\",\n", GNEWP_VERSION_STR);
    fprintf(out, "  \"summary\": {\n");
    fprintf(out, "    \"jobs_completed\": %" PRIu64 ",\n", a->jobs_completed);
    fprintf(out, "    \"jobs_failed\": %" PRIu64 ",\n", a->jobs_failed);
    fprintf(out, "    \"jobs_retried\": %" PRIu64 ",\n", a->jobs_retried);
    fprintf(out, "    \"wall_time_sec\": %.4f,\n", wall_s);
    fprintf(out, "    \"slots\": %zu,\n", a->slots);
    fprintf(out, "    \"host_logical_cores\": %u,\n", a->host_logical_cores);
    fprintf(out, "    \"host_perf_cores\": %u,\n", a->host_perf_cores);
    fprintf(out, "    \"host_eff_cores\": %u,\n", a->host_eff_cores);
    fprintf(out, "    \"host_ram_bytes\": %" PRIu64 "\n", a->host_ram_bytes);
    fprintf(out, "  },\n");
    fprintf(out, "  \"metrics\": {\n");
    fprintf(out, "    \"cpu_efficiency_pct\": %.2f,\n", a->cpu_efficiency_pct);
    fprintf(out, "    \"user_time_sec\": %.4f,\n", user_s);
    fprintf(out, "    \"sys_time_sec\": %.4f,\n", sys_s);
    fprintf(out, "    \"active_cores_equivalent\": %.2f,\n", a->active_cores_eq);
    fprintf(out, "    \"voluntary_context_switches\": %" PRIu64 ",\n", a->total_vol_csw);
    fprintf(out, "    \"involuntary_context_switches\": %" PRIu64 ",\n", a->total_invol_csw);
    fprintf(out, "    \"contention_index_pct\": %.2f,\n", a->contention_idx_pct);
    fprintf(out, "    \"peak_rss_bytes\": %" PRIu64 ",\n", a->peak_job_rss_bytes);
    fprintf(out, "    \"estimated_peak_ram_bytes\": %" PRIu64 ",\n", a->est_peak_ram_bytes);
    fprintf(out, "    \"major_page_faults\": %" PRIu64 ",\n", a->total_majflt);
    fprintf(out, "    \"minor_page_faults\": %" PRIu64 ",\n", a->total_minflt);
    fprintf(out, "    \"read_io_blocks\": %" PRIu64 ",\n", a->total_in_blocks);
    fprintf(out, "    \"write_io_blocks\": %" PRIu64 "\n", a->total_out_blocks);
    fprintf(out, "  },\n");
    fprintf(out, "  \"classification\": \"%s\",\n", a->classification_str ? a->classification_str : "UNKNOWN");
    fprintf(out, "  \"diagnosis\": \"%s\",\n", a->diagnosis_str ? a->diagnosis_str : "");
    fprintf(out, "  \"recommendation\": \"%s\"\n", a->recommendation_str ? a->recommendation_str : "");
    fprintf(out, "}\n");
}

static void print_csv_report(const GNP_ResourceAudit* a, FILE* out) {
    double wall_s = (double)a->wall_time_ns * 1e-9;
    double user_s = (double)a->total_user_ns * 1e-9;
    double sys_s  = (double)a->total_sys_ns * 1e-9;

    fprintf(out, "jobs_completed,jobs_failed,wall_time_sec,slots,cpu_efficiency_pct,user_sec,sys_sec,peak_rss_bytes,majflt,invol_csw,classification\n");
    fprintf(out, "%" PRIu64 ",%" PRIu64 ",%.4f,%zu,%.2f,%.4f,%.4f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",\"%s\"\n",
            a->jobs_completed, a->jobs_failed, wall_s, a->slots,
            a->cpu_efficiency_pct, user_s, sys_s,
            a->peak_job_rss_bytes, a->total_majflt, a->total_invol_csw,
            a->classification_str ? a->classification_str : "UNKNOWN");
}

void gnp_audit_print_report(const GNP_ResourceAudit* audit, GNP_AuditFormat fmt, void* file_ptr) {
    if (!audit) return;
    FILE* out = file_ptr ? (FILE*)file_ptr : stderr;

    switch (fmt) {
        case GNP_AUDIT_JSON:
            print_json_report(audit, out);
            break;
        case GNP_AUDIT_CSV:
            print_csv_report(audit, out);
            break;
        case GNP_AUDIT_TABLE:
        default:
            print_table_report(audit, out);
            break;
    }
}
