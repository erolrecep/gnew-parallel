/**
 * @file engine_int.h
 * @brief Internal shared state for the single-threaded job engine.
 *
 * Included by exactly three translation units (reactor.c, slots.c, dispatch.c).
 * Nothing here is part of the public gnewp.h API.
 */

#ifndef GNEWP_ENGINE_INT_H
#define GNEWP_ENGINE_INT_H

#include "gnewp.h"
#include <stdint.h>
#include <sys/resource.h>

/* ========================================================================= */
/* Output Buffer Slab + Spill File                                           */
/* ========================================================================= */

typedef struct {
    uint8_t* slab;      /* Pre-allocated GNP_SLOT_RING_BYTES buffer */
    size_t   len;       /* Bytes in slab (when !spilled)            */
    size_t   total_bytes;
    bool     spilled;
    GNP_Fd   spill_fd;
} CaptureBuf;

/* Parked output node for -k / --keep-order out-of-order completions */
typedef struct OrderedNode {
    uint64_t            seq;
    uint8_t*            out_mem;
    size_t              out_len;
    GNP_Fd              out_spill;
    uint8_t*            err_mem;
    size_t              err_len;
    GNP_Fd              err_spill;
    struct OrderedNode* next;
} OrderedNode;

/* ========================================================================= */
/* Job Slot & Cartesian / Pipe Task Cursor                                   */
/* ========================================================================= */

typedef enum {
    EV_TAG_SIGPIPE   = 1,
    EV_TAG_SLOT_OUT  = 2,
    EV_TAG_SLOT_ERR  = 3,
    EV_TAG_SLOT_IN   = 4,
    EV_TAG_SLOT_PROC = 5
} EventKind;

typedef struct {
    RCRE_Slice payload;
    size_t     head_len;
    size_t     item_count;
} WorkerBatch;

typedef struct {
    uint32_t    slot_id;        /* 1-based slot number {%} */
    bool        busy;
    pid_t       pid;
    uint64_t    seq;            /* 1-based {#}             */
    uint32_t    attempt;        /* 0 .. cfg->retries       */
    int32_t     gpu_idx;        /* >=0 when holding GPU    */
    double      start_epoch;
    uint64_t    start_mono_ns;
    uint64_t    start_cycles;

    /* Saved argument slices for retries & joblog (unlimited columns) */
    RCRE_Slice* saved_args;
    size_t      saved_args_cap;
    size_t      num_saved_args;
    char        cmd_summary[256];
    size_t      cmd_summary_len;

    /* Pipe input state (--pipe or --worker) */
    GNP_Fd         in_w;
    GNP_Fd         in_r_probe;  /* Read-end probe kept in --worker mode to detect unread stdin */
    const uint8_t* in_ptr;      /* Zero-copy mmap/arena pointer or owned_in_buf                */
    uint8_t*       owned_in_buf;
    size_t         owned_in_cap;
    size_t         in_len;
    size_t         in_head_len;
    size_t         in_written;
    size_t         worker_items_assigned;
    bool           in_tail_unlocked;
    bool           in_watching;
    bool           in_delivery_partial;
    bool           in_chunk_released;

    /* Output capture pipes */
    GNP_Fd      out_r;
    GNP_Fd      err_r;
    CaptureBuf  out_cap;
    CaptureBuf  err_cap;
    bool        io_error;

    bool        proc_exited;
    bool        out_eof;
    bool        err_eof;
    int         exit_code;
    int         term_sig;
    struct rusage rusage;
} JobSlot;

typedef struct {
    const GNP_Config* cfg;
    RCRE_Arena*       perm_arena;
    RCRE_Arena*       scratch_arena;
    RCRE_ProfContext* prof;
    GNP_GpuManager*   gpu_mgr;
    GNP_JobLog*       joblog;
    GNP_PipeReader*   pipe_reader;

    GNP_Fd            reactor_fd;
    GNP_Fd            sig_r;
    GNP_Fd            sig_w;

    JobSlot*          slots;
    size_t            num_slots;
    size_t            active_count;

    bool              use_shell;
    bool              auto_append_arg;

    /* Argument Cartesian iterator & persistent worker batches */
    size_t            cart_indices[GNP_MAX_INPUT_SOURCES];
    size_t            total_arg_jobs;
    WorkerBatch*      worker_batches;
    size_t            num_worker_batches;
    size_t            next_worker_batch;
    bool              inputs_exhausted;
    uint64_t          next_seq;

    /* Ordered output commit queue (-k) */
    uint64_t          next_commit_seq;
    OrderedNode*      ordered_head;

    /* Termination & exit status tracking */
    bool              stop_dispatch;
    bool              abort_now;
    bool              halt_triggered;
    int               halt_exit_code;
    int               term_signal_received;
    int               failed_jobs;
    uint64_t          completed_jobs;
    uint32_t          retried_jobs;

    /* Resource Telemetry & Efficiency Audit */
    GNP_ResourceAudit audit;
    uint64_t          engine_start_ns;

    uint8_t           io_scratch[65536];
} EngineState;

/* ========================================================================= */
/* Cross-translation-unit helpers (defined across reactor/slots/dispatch)    */
/* ========================================================================= */

/* --- reactor.c --- */
int  gnp_int_reactor_watch_fd(EngineState* st, int raw_fd, bool write_ev, EventKind kind, uint32_t slot_idx);
void gnp_int_reactor_unwatch_fd(EngineState* st, int raw_fd, bool write_ev);
void gnp_int_reactor_watch_proc(EngineState* st, pid_t pid, uint32_t slot_idx);
void gnp_int_drain_signal_pipe(EngineState* st);

/* --- slots.c --- */
void gnp_int_cap_reset(CaptureBuf* cb);
int  gnp_int_cap_append(CaptureBuf* cb, const uint8_t* data, size_t n);
void gnp_int_cap_flush_to_fd(CaptureBuf* cb, int dst_fd, uint8_t* scratch, size_t scratch_cap);
void gnp_int_drain_capture_pipe(EngineState* st, JobSlot* slot, bool is_stderr);
void gnp_int_pump_slot_stdin(EngineState* st, uint32_t slot_idx);
bool gnp_int_advance_worker_handshakes(EngineState* st);
void gnp_int_flush_ordered_ready(EngineState* st);
void gnp_int_commit_slot_output(EngineState* st, JobSlot* slot);
void gnp_int_commit_seq_skipped(EngineState* st, uint64_t seq);
void gnp_int_record_failure_policy(EngineState* st, int job_exit_code, RCRE_Slice cmd_display);
void gnp_int_try_finalize_slot(EngineState* st, uint32_t slot_idx);
void gnp_int_reap_exited_children(EngineState* st);
void gnp_int_slot_init(JobSlot* slot, size_t idx, uint8_t* out_slab, uint8_t* err_slab);
void gnp_int_slot_teardown(JobSlot* slot);

/* --- dispatch.c --- */
int  gnp_int_launch_on_slot(EngineState* st, uint32_t slot_idx, uint64_t seq, uint32_t attempt,
                            const RCRE_Slice* args, size_t num_args,
                            const uint8_t* pipe_data, size_t pipe_len, size_t pipe_head_len,
                            bool pipe_is_zero_copy, size_t worker_items, int32_t gpu_idx);
bool gnp_int_fetch_next_arg_tuple(EngineState* st, RCRE_Arena* scratch,
                                  const RCRE_Slice** out_args, size_t* out_nargs);
void gnp_int_dispatch_available_slots(EngineState* st);
int  gnp_int_prepare_persistent_workers(EngineState* st);
size_t gnp_int_resolve_slot_count(const GNP_Config* cfg);

#endif /* GNEWP_ENGINE_INT_H */
