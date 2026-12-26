/**
 * @file gnewp.h
 * @brief GNew Parallel — Topology-, SIMD-I/O-, and Accelerator-Aware Process Engine
 *
 * Built on ISO C23 and RCRE v2.7 under four non-negotiable invariants:
 *   1. Zero raw NUL-terminated string slicing (RCRE_Slice fat-pointers everywhere).
 *   2. Poison-on-close wrapped file descriptors (GNP_Fd).
 *   3. Single-threaded OS event reactor (kqueue / epoll + self-pipe signal serialization).
 *   4. Progressive C23 portability + continuous ASan/UBSan & fuzz verification.
 */

#ifndef GNEWP_H
#define GNEWP_H

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "rcre.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* ========================================================================= */
/* Rule #2: Wrapped Poison-on-Close File Descriptor                          */
/* ========================================================================= */

typedef struct GNP_Fd {
    int raw;
} GNP_Fd;

#define GNP_FD_INVALID ((GNP_Fd){ .raw = -1 })
#define GNEWP_VERSION_STR "0.2.2"

RCRE_NODISCARD static inline bool gnp_fd_valid(GNP_Fd fd) {
    return fd.raw >= 0;
}

void gnp_fd_close(GNP_Fd* fd);
RCRE_NODISCARD int gnp_pipe_open(GNP_Fd* out_read, GNP_Fd* out_write, bool nonblock_read, bool nonblock_write);
RCRE_NODISCARD int gnp_pipe_open_sized(GNP_Fd* out_read, GNP_Fd* out_write, bool nonblock_read, bool nonblock_write, size_t hint_bytes);
RCRE_NODISCARD int gnp_fd_set_nonblock(GNP_Fd fd);
RCRE_NODISCARD int gnp_fd_unread_bytes(GNP_Fd fd, size_t* out_bytes);
RCRE_NODISCARD int gnp_temp_spill_open(GNP_Fd* out_fd);
int gnp_fd_write_all(int raw_fd, const uint8_t* buf, size_t len);
int gnp_fd_copy_to(GNP_Fd src_fd, int dst_raw_fd, uint8_t* scratch, size_t scratch_cap);

/* ========================================================================= */
/* Core Configuration & Scheduling Policies                                  */
/* ========================================================================= */

#define GNP_MAX_INPUT_SOURCES 16
#define GNP_MAX_GPUS          32
#define GNP_SLOT_RING_BYTES   (64 * 1024)

typedef enum {
    GNP_CORES_ALL  = 0,
    GNP_CORES_PERF = 1,
    GNP_CORES_EFF  = 2
} GNP_CorePolicy;

typedef enum {
    GNP_HALT_NEVER      = 0,
    GNP_HALT_SOON_FAIL  = 1, /* Stop dispatching new jobs; let active finish */
    GNP_HALT_NOW_FAIL   = 2  /* Immediately SIGTERM active jobs on failure   */
} GNP_HaltPolicy;

typedef enum {
    GNP_SPLIT_LINES = 0,
    GNP_SPLIT_DELIM = 1,
    GNP_SPLIT_FASTA = 2, /* Split on '\n>' record starts */
    GNP_SPLIT_FASTQ = 3  /* Atomic 4-line FASTQ records  */
} GNP_SplitMode;

typedef enum {
    GNP_AUDIT_TABLE = 0,
    GNP_AUDIT_JSON  = 1,
    GNP_AUDIT_CSV   = 2
} GNP_AuditFormat;

typedef enum {
    GNP_CLASS_UNKNOWN = 0,
    GNP_CLASS_COMPUTE_BOUND,
    GNP_CLASS_IO_BOUND,
    GNP_CLASS_OVERSUBSCRIBED,
    GNP_CLASS_UNDERSUBSCRIBED,
    GNP_CLASS_MEMORY_CONSTRAINED
} GNP_WorkloadClass;

typedef struct GNP_ResourceAudit {
    /* Aggregated child process metrics */
    uint64_t total_user_ns;
    uint64_t total_sys_ns;
    uint64_t peak_job_rss_bytes;
    uint64_t sum_job_rss_bytes;
    uint64_t total_in_blocks;
    uint64_t total_out_blocks;
    uint64_t total_vol_csw;
    uint64_t total_invol_csw;
    uint64_t total_majflt;
    uint64_t total_minflt;

    /* Execution context */
    uint64_t wall_time_ns;
    size_t   slots;
    uint32_t host_logical_cores;
    uint32_t host_perf_cores;
    uint32_t host_eff_cores;
    uint64_t host_ram_bytes;
    uint64_t jobs_completed;
    uint64_t jobs_failed;
    uint64_t jobs_retried;

    /* Computed ratios & analysis */
    double   cpu_efficiency_pct;  /* (user + sys) / (slots * wall) * 100 */
    double   cpu_user_pct;        /* user / (slots * wall) * 100 */
    double   cpu_sys_pct;         /* sys  / (slots * wall) * 100 */
    double   active_cores_eq;     /* (user + sys) / wall */
    double   contention_idx_pct;  /* invol / (vol + invol) * 100 */
    uint64_t est_peak_ram_bytes;

    /* Diagnostics & Recommendations */
    GNP_WorkloadClass classification;
    const char*       classification_str;
    const char*       diagnosis_str;
    const char*       recommendation_str;
} GNP_ResourceAudit;

typedef struct GNP_InputSource {
    RCRE_Slice* items;
    size_t      count;
} GNP_InputSource;

typedef struct GNP_Config {
    size_t          jobs;              /* 0 = auto from topology & core_policy */
    GNP_CorePolicy  core_policy;       /* all | perf | eff                     */
    GNP_HaltPolicy  halt_policy;
    uint32_t        retries;
    bool            pipe_mode;         /* --pipe                               */
    size_t          block_bytes;       /* --block (default 1 MiB)              */
    GNP_SplitMode   split_mode;
    RCRE_Slice      rec_end;           /* default "\n"                         */
    RCRE_Slice      colsep;            /* --colsep (empty = disabled)          */
    bool            null_delim;        /* -0 / --null                          */
    bool            dry_run;           /* --dry-run                            */
    bool            keep_order;        /* -k / --keep-order (default true)     */
    bool            eta_bar;           /* --bar / --eta                        */
    bool            mem_guard;         /* Unified Memory / PSI guard           */
    bool            shell_force;       /* Force /bin/sh -c                     */
    bool            worker_mode;       /* --worker persistent stdin/stdout     */
    bool            use_gpus;          /* --gpus                               */
    uint32_t        gpu_limit;         /* 0 = all detected GPUs                */
    uint64_t        vram_per_job_mb;   /* --vram-per-job                       */
    bool            resume;            /* --resume                             */
    bool            resume_failed;     /* --resume-failed                      */
    const char*     joblog_path;       /* --joblog <path>                      */
    const char*     profile_path;      /* --profile <trace.json>               */
    bool            audit;             /* --audit                              */
    GNP_AuditFormat audit_format;      /* GNP_AUDIT_TABLE | JSON | CSV         */

    /* Command template tokens (pre-split before :::) */
    RCRE_Slice*     cmd_tokens;
    size_t          num_cmd_tokens;
    RCRE_Slice      raw_cmd_template;  /* Joined command template              */

    /* Input argument sources (from ::: and :::: or stdin lines) */
    GNP_InputSource sources[GNP_MAX_INPUT_SOURCES];
    size_t          num_sources;
} GNP_Config;

/* ========================================================================= */
/* Rule #1: RCRE_Slice Template Engine                                       */
/* ========================================================================= */

typedef struct GNP_JobContext {
    uint64_t          seq;        /* {#} 1-based job sequence ID          */
    uint32_t          slot_id;    /* {%} 1-based worker slot ID           */
    int32_t           gpu_id;     /* {gpu} 0-based GPU index, or -1       */
    const RCRE_Slice* args;       /* Positional slices {1}..{N}           */
    size_t            num_args;
} GNP_JobContext;

bool gnp_template_needs_shell(RCRE_Slice raw_cmd);
bool gnp_tokens_need_shell(const RCRE_Slice* tokens, size_t num_tokens);
bool gnp_template_has_placeholder(RCRE_Slice tmpl, bool* out_has_arg_ref);

RCRE_NODISCARD RCRE_Slice gnp_template_expand(RCRE_Slice tmpl,
                                              const GNP_JobContext* ctx,
                                              bool shell_escape_args,
                                              RCRE_Arena* scratch);

RCRE_NODISCARD size_t gnp_colsep_split(RCRE_Slice line,
                                       RCRE_Slice sep,
                                       RCRE_Slice* out_cols,
                                       size_t max_cols);

RCRE_NODISCARD RCRE_Slice* gnp_colsep_split_arena(RCRE_Slice line,
                                                  RCRE_Slice sep,
                                                  RCRE_Arena* arena,
                                                  size_t* out_ncols);

/* ========================================================================= */
/* SIMD Stream & Pipe Splitter                                               */
/* ========================================================================= */

typedef struct GNP_PipeChunk {
    const uint8_t* data;
    size_t         len;
    bool           eof;
} GNP_PipeChunk;

typedef struct GNP_PipeReader GNP_PipeReader;

RCRE_NODISCARD GNP_PipeReader* gnp_pipe_reader_open(int stdin_fd,
                                                    size_t block_bytes,
                                                    GNP_SplitMode mode,
                                                    RCRE_Slice rec_end,
                                                    RCRE_Arena* perm_arena);

/* Reads next record-aligned chunk. Caller owns buffer until next next_chunk call. */
int gnp_pipe_reader_next(GNP_PipeReader* pr, GNP_PipeChunk* out_chunk);
bool gnp_pipe_reader_is_zero_copy(const GNP_PipeReader* pr);
void gnp_pipe_reader_release_chunk(GNP_PipeReader* pr, const uint8_t* data, size_t len);
void gnp_pipe_reader_close(GNP_PipeReader* pr);

/* Pure buffer boundary finder (exposed for unit & fuzz testing) */
RCRE_NODISCARD size_t gnp_find_record_cut(const uint8_t* buf,
                                          size_t available,
                                          size_t target_block,
                                          GNP_SplitMode mode,
                                          RCRE_Slice rec_end);

/* ========================================================================= */
/* Dynamic NVML / CUDA Accelerator Ledger                                    */
/* ========================================================================= */

typedef struct GNP_GpuManager GNP_GpuManager;

RCRE_NODISCARD GNP_GpuManager* gnp_gpu_init(uint32_t max_gpus,
                                            uint64_t vram_per_job_mb,
                                            RCRE_Arena* arena);
uint32_t gnp_gpu_count(const GNP_GpuManager* gm);
/* Returns >= 0 device index when a GPU has sufficient VRAM, or -1 if busy */
int32_t  gnp_gpu_acquire(GNP_GpuManager* gm, uint64_t now_ns);
void     gnp_gpu_release(GNP_GpuManager* gm, int32_t gpu_idx, uint64_t now_ns);
int      gnp_gpu_device_id(const GNP_GpuManager* gm, int32_t gpu_idx);
void     gnp_gpu_shutdown(GNP_GpuManager* gm);

/* ========================================================================= */
/* Process Spawner (Shell-Bypass posix_spawnp + QoS / Affinity)              */
/* ========================================================================= */

typedef struct GNP_SpawnSpec {
    char* const*   argv;          /* Direct exec argv (NULL-terminated)       */
    const char*    shell_cmd;     /* Used only if argv == NULL                */
    int            stdin_fd;      /* -1 = inherit / /dev/null, >=0 = dup2     */
    int            stdout_fd;     /* >=0 = dup2 to child stdout               */
    int            stderr_fd;     /* >=0 = dup2 to child stderr               */
    GNP_CorePolicy core_policy;   /* Apple Silicon QoS / Linux scheduler hint */
    int32_t        cuda_dev_id;   /* >=0 injects CUDA_VISIBLE_DEVICES=<id>    */
} GNP_SpawnSpec;

RCRE_NODISCARD int gnp_spawn_process(const GNP_SpawnSpec* spec,
                                     RCRE_Arena* scratch,
                                     pid_t* out_pid);

/* ========================================================================= */
/* Joblog & Crash-Proof Resume                                               */
/* ========================================================================= */

typedef struct GNP_JobLog GNP_JobLog;

RCRE_NODISCARD GNP_JobLog* gnp_joblog_open(const char* path,
                                           bool resume,
                                           bool resume_failed,
                                           RCRE_Arena* arena);
bool gnp_joblog_should_skip(const GNP_JobLog* jl, uint64_t seq);
int  gnp_joblog_record(GNP_JobLog* jl,
                       uint64_t seq,
                       double start_epoch_sec,
                       double runtime_sec,
                       size_t bytes_sent,
                       size_t bytes_recv,
                       int exit_code,
                       int term_signal,
                       RCRE_Slice cmd_display);
void gnp_joblog_close(GNP_JobLog* jl);

/* ========================================================================= */
/* CLI Argument & ::: Pre-Lexer                                              */
/* ========================================================================= */

RCRE_NODISCARD int gnp_cli_parse(int argc,
                                 const char* const* argv,
                                 RCRE_Arena* arena,
                                 GNP_Config* out_cfg,
                                 bool* out_help_or_version);

void gnp_cli_print_help(const char* prog);
void gnp_cli_print_probe(void);

/* ========================================================================= */
/* Single-Threaded Event Reactor & Orchestrator                              */
/* ========================================================================= */

uint64_t gnp_host_physical_ram_bytes(void);
bool     gnp_host_core_groups(uint32_t* out_perf_cnt, uint32_t* out_eff_cnt);
void     gnp_audit_compute(GNP_ResourceAudit* audit);
void     gnp_audit_print_report(const GNP_ResourceAudit* audit, GNP_AuditFormat fmt, void* file_ptr);

RCRE_NODISCARD int gnp_engine_run(const GNP_Config* cfg,
                                  RCRE_Arena* perm_arena,
                                  RCRE_ProfContext* prof);

RCRE_NODISCARD int gnp_engine_run_audit(const GNP_Config* cfg,
                                        RCRE_Arena* perm_arena,
                                        RCRE_ProfContext* prof,
                                        GNP_ResourceAudit* out_audit);

#endif /* GNEWP_H */
