/**
 * @file dispatch.c
 * @brief Job Launch, Cartesian/Worker Task Feed & Slot Dispatch
 *
 * Builds the exec vector (shell vs. direct shell-bypass), spawns children on
 * free slots, feeds --pipe chunks / --worker batches / Cartesian argument
 * tuples, and applies the VRAM + memory-pressure admission gates.
 */

#include "engine_int.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ========================================================================= */
/* Job Launch                                                                */
/* ========================================================================= */

static double wall_epoch_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int gnp_int_launch_on_slot(EngineState* st,
                           uint32_t slot_idx,
                           uint64_t seq,
                           uint32_t attempt,
                           const RCRE_Slice* args,
                           size_t num_args,
                           const uint8_t* pipe_data,
                           size_t pipe_len,
                           size_t pipe_head_len,
                           bool pipe_is_zero_copy,
                           size_t worker_items,
                           int32_t gpu_idx) {
    JobSlot* slot = &st->slots[slot_idx];
    RCRE_ArenaTemp tmp = rcre_arena_temp_begin(st->scratch_arena);

    int cuda_dev = (gpu_idx >= 0) ? gnp_gpu_device_id(st->gpu_mgr, gpu_idx) : -1;
    GNP_JobContext jctx = {
        .seq      = seq,
        .slot_id  = slot->slot_id,
        .gpu_id   = cuda_dev,
        .args     = args,
        .num_args = num_args
    };

    /* Build command display & execution vector */
    char** exec_argv   = nullptr;
    const char* sh_cmd = nullptr;
    RCRE_Slice display_cmd = rcre_slice_empty();

    if (st->use_shell || st->cfg->num_cmd_tokens == 0) {
        RCRE_Slice base_tmpl = (st->cfg->num_cmd_tokens == 0)
                               ? rcre_slice_from_cstr("{}")
                               : st->cfg->raw_cmd_template;
        bool esc = (st->cfg->num_cmd_tokens > 0);
        RCRE_Slice expanded = gnp_template_expand(base_tmpl, &jctx, esc, st->scratch_arena);
        if (st->auto_append_arg && num_args > 0) {
            RCRE_StrBuilder full = rcre_sb_init(st->scratch_arena, expanded.len + 64);
            (void)rcre_sb_append_slice(&full, expanded);
            for (size_t a = 0; a < num_args; ++a) {
                (void)rcre_sb_append_byte(&full, ' ');
                RCRE_Slice q = gnp_template_expand(rcre_slice_from_cstr("{}"),
                    &(GNP_JobContext){ .seq = seq, .slot_id = slot->slot_id, .gpu_id = cuda_dev, .args = &args[a], .num_args = 1 },
                    true, st->scratch_arena);
                (void)rcre_sb_append_slice(&full, q);
            }
            expanded = rcre_sb_to_slice(&full);
        }
        sh_cmd      = rcre_arena_cstr_dup(st->scratch_arena, expanded);
        display_cmd = expanded;
    } else {
        size_t extra = st->auto_append_arg ? num_args : 0;
        size_t argc_total = st->cfg->num_cmd_tokens + extra;
        exec_argv = (char**)rcre_arena_alloc(st->scratch_arena, (argc_total + 1) * sizeof(char*), 8);
        if (!exec_argv) {
            rcre_arena_temp_end(tmp);
            return -1;
        }
        RCRE_StrBuilder disp = rcre_sb_init(st->scratch_arena, 128);
        size_t out_k = 0;
        for (size_t k = 0; k < st->cfg->num_cmd_tokens; ++k) {
            RCRE_Slice exp_tok = gnp_template_expand(st->cfg->cmd_tokens[k], &jctx, false, st->scratch_arena);
            exec_argv[out_k++] = rcre_arena_cstr_dup(st->scratch_arena, exp_tok);
            if (k > 0) (void)rcre_sb_append_byte(&disp, ' ');
            (void)rcre_sb_append_slice(&disp, exp_tok);
        }
        if (st->auto_append_arg) {
            for (size_t a = 0; a < num_args; ++a) {
                exec_argv[out_k++] = rcre_arena_cstr_dup(st->scratch_arena, args[a]);
                (void)rcre_sb_append_byte(&disp, ' ');
                (void)rcre_sb_append_slice(&disp, args[a]);
            }
        }
        exec_argv[out_k] = nullptr;
        display_cmd = rcre_sb_to_slice(&disp);
    }

    if (st->cfg->dry_run) {
        (void)gnp_fd_write_all(STDOUT_FILENO, display_cmd.data, display_cmd.len);
        (void)gnp_fd_write_all(STDOUT_FILENO, (const uint8_t*)"\n", 1);
        if (gpu_idx >= 0) {
            gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
        }
        gnp_int_commit_seq_skipped(st, seq);
        st->completed_jobs++;
        rcre_arena_temp_end(tmp);
        return 0;
    }

    GNP_Fd out_r = GNP_FD_INVALID, out_w = GNP_FD_INVALID;
    GNP_Fd err_r = GNP_FD_INVALID, err_w = GNP_FD_INVALID;
    GNP_Fd in_r  = GNP_FD_INVALID, in_w  = GNP_FD_INVALID;

    if (gnp_pipe_open(&out_r, &out_w, true, false) != 0 ||
        gnp_pipe_open(&err_r, &err_w, true, false) != 0) {
        gnp_fd_close(&out_r); gnp_fd_close(&out_w);
        gnp_fd_close(&err_r); gnp_fd_close(&err_w);
        rcre_arena_temp_end(tmp);
        return -1;
    }

    bool has_stdin_payload = (pipe_data != nullptr && pipe_len > 0) || st->cfg->pipe_mode || (worker_items > 0);
    if (has_stdin_payload) {
        size_t pipe_hint = st->cfg->pipe_mode ? st->cfg->block_bytes : (1024ULL * 1024ULL);
        if (gnp_pipe_open_sized(&in_r, &in_w, false, true, pipe_hint) != 0) {
            gnp_fd_close(&out_r); gnp_fd_close(&out_w);
            gnp_fd_close(&err_r); gnp_fd_close(&err_w);
            rcre_arena_temp_end(tmp);
            return -1;
        }
    }

    GNP_SpawnSpec spec = {
        .argv        = exec_argv,
        .shell_cmd   = sh_cmd,
        .stdin_fd    = has_stdin_payload ? in_r.raw : -1,
        .stdout_fd   = out_w.raw,
        .stderr_fd   = err_w.raw,
        .core_policy = st->cfg->core_policy,
        .cuda_dev_id = cuda_dev
    };

    pid_t child_pid = -1;
    int rc = gnp_spawn_process(&spec, st->scratch_arena, &child_pid);

    /* Close child-side write pipes in parent; keep in_r as FD_CLOEXEC probe ONLY in --worker mode */
    gnp_fd_close(&out_w);
    gnp_fd_close(&err_w);
    if (rc != 0 || worker_items == 0) {
        gnp_fd_close(&in_r);
    }

    if (rc != 0) {
        fprintf(stderr, "gnewp: failed to spawn '%.*s': %s\n",
                (int)display_cmd.len, (const char*)display_cmd.data, strerror(errno));
        gnp_fd_close(&out_r);
        gnp_fd_close(&err_r);
        gnp_fd_close(&in_w);
        rcre_arena_temp_end(tmp);
        return -1;
    }

    gnp_fd_close(&slot->in_r_probe);

    slot->busy                  = true;
    slot->pid                   = child_pid;
    slot->seq                   = seq;
    slot->attempt               = attempt;
    slot->gpu_idx               = gpu_idx;
    slot->start_epoch           = wall_epoch_seconds();
    slot->start_mono_ns         = rcre_prof_now_ns();
    slot->start_cycles          = rcre_prof_cycles();
    slot->proc_exited           = false;
    slot->out_eof               = false;
    slot->err_eof               = false;
    slot->io_error              = false;
    slot->exit_code             = 0;
    slot->term_sig              = 0;
    slot->out_r                 = out_r;
    slot->err_r                 = err_r;
    slot->in_r_probe            = (worker_items > 0) ? in_r : GNP_FD_INVALID;
    slot->worker_items_assigned = worker_items;
    slot->in_watching           = false;
    slot->in_delivery_partial   = false;
    slot->in_chunk_released     = false;
    gnp_int_cap_reset(&slot->out_cap);
    gnp_int_cap_reset(&slot->err_cap);

    if (num_args > slot->saved_args_cap) {
        size_t ncap = (slot->saved_args_cap == 0) ? 16 : slot->saved_args_cap;
        while (ncap < num_args) ncap *= 2;
        RCRE_Slice* grown = (RCRE_Slice*)realloc(slot->saved_args, ncap * sizeof(RCRE_Slice));
        if (grown) {
            slot->saved_args     = grown;
            slot->saved_args_cap = ncap;
        }
    }
    slot->num_saved_args = (num_args <= slot->saved_args_cap) ? num_args : slot->saved_args_cap;
    for (size_t a = 0; a < slot->num_saved_args; ++a) {
        slot->saved_args[a] = args[a];
    }

    size_t sum_len = (display_cmd.len < sizeof(slot->cmd_summary))
                     ? display_cmd.len : (sizeof(slot->cmd_summary) - 1);
    if (sum_len > 0 && display_cmd.data) {
        memcpy(slot->cmd_summary, display_cmd.data, sum_len);
    }
    slot->cmd_summary[sum_len] = '\0';
    slot->cmd_summary_len      = sum_len;

    (void)gnp_int_reactor_watch_fd(st, slot->out_r.raw, false, EV_TAG_SLOT_OUT, slot_idx);
    (void)gnp_int_reactor_watch_fd(st, slot->err_r.raw, false, EV_TAG_SLOT_ERR, slot_idx);
    gnp_int_reactor_watch_proc(st, child_pid, slot_idx);

    if (has_stdin_payload) {
        size_t hlen = (pipe_head_len > 0 && pipe_head_len <= pipe_len) ? pipe_head_len : pipe_len;
        slot->in_w             = in_w;
        slot->in_len           = pipe_len;
        slot->in_head_len      = hlen;
        slot->in_written       = 0;
        slot->in_tail_unlocked = (hlen >= pipe_len);

        if (pipe_len == 0) {
            gnp_fd_close(&slot->in_w);
        } else if (pipe_is_zero_copy) {
            slot->in_ptr = pipe_data;
            gnp_int_pump_slot_stdin(st, slot_idx);
        } else {
            if (slot->owned_in_cap < pipe_len) {
                uint8_t* nb = (uint8_t*)realloc(slot->owned_in_buf, pipe_len);
                if (nb) {
                    slot->owned_in_buf = nb;
                    slot->owned_in_cap = pipe_len;
                }
            }
            if (slot->owned_in_buf && slot->owned_in_cap >= pipe_len) {
                memcpy(slot->owned_in_buf, pipe_data, pipe_len);
                slot->in_ptr = slot->owned_in_buf;
                gnp_int_pump_slot_stdin(st, slot_idx);
            } else {
                slot->in_delivery_partial = true;
                gnp_fd_close(&slot->in_w);
            }
        }
    }

    st->active_count++;
    rcre_arena_temp_end(tmp);
    return 0;
}

/* ========================================================================= */
/* Cartesian / Colsep Argument Feed                                          */
/* ========================================================================= */

bool gnp_int_fetch_next_arg_tuple(EngineState* st,
                                  RCRE_Arena* scratch,
                                  const RCRE_Slice** out_args,
                                  size_t* out_nargs) {
    const GNP_Config* cfg = st->cfg;
    *out_args  = nullptr;
    *out_nargs = 0;

    if (st->inputs_exhausted || cfg->num_sources == 0) {
        return false;
    }

    for (size_t s = 0; s < cfg->num_sources; ++s) {
        if (cfg->sources[s].count == 0) {
            st->inputs_exhausted = true;
            return false;
        }
    }

    if (cfg->num_sources == 1 && cfg->colsep.len > 0) {
        RCRE_Slice raw_line = cfg->sources[0].items[st->cart_indices[0]];
        size_t ncols = 0;
        RCRE_Slice* cols = gnp_colsep_split_arena(raw_line, cfg->colsep, scratch, &ncols);
        if (!cols) return false;
        *out_args  = cols;
        *out_nargs = ncols;
    } else {
        RCRE_Slice* tuple = (RCRE_Slice*)rcre_arena_alloc(scratch, cfg->num_sources * sizeof(RCRE_Slice), 8);
        if (!tuple) return false;
        for (size_t s = 0; s < cfg->num_sources; ++s) {
            tuple[s] = cfg->sources[s].items[st->cart_indices[s]];
        }
        *out_args  = tuple;
        *out_nargs = cfg->num_sources;
    }

    /* Advance odometer (rightmost source increments fastest, matching GNU Parallel) */
    size_t pos = cfg->num_sources;
    while (pos > 0) {
        pos--;
        st->cart_indices[pos]++;
        if (st->cart_indices[pos] < cfg->sources[pos].count) {
            return true;
        }
        st->cart_indices[pos] = 0;
    }

    st->inputs_exhausted = true;
    return true;
}

static void gnp_int_handle_spawn_failure(EngineState* st, uint64_t seq, int32_t gpu_idx) {
    if (gpu_idx >= 0) {
        gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
    }
    (void)gnp_joblog_record(st->joblog, seq, wall_epoch_seconds(), 0.0, 0, 0, 127, 0,
                            st->cfg->raw_cmd_template);
    gnp_int_commit_seq_skipped(st, seq);
    st->completed_jobs++;
    gnp_int_record_failure_policy(st, 127, st->cfg->raw_cmd_template);
}

/* ========================================================================= */
/* Slot Dispatch (admission: memory pressure, GPU VRAM, job count)           */
/* ========================================================================= */

void gnp_int_dispatch_available_slots(EngineState* st) {
    while (!st->stop_dispatch && !st->inputs_exhausted && st->active_count < st->num_slots) {
        /* Unified Memory / Linux PSI Guardrail: throttle concurrency > 1 under critical pressure */
        if (st->cfg->mem_guard && st->active_count >= 1) {
            if (rcre_cpu_get_memory_pressure() >= 2) {
                break;
            }
        }

        /* Find an idle slot */
        uint32_t free_idx = UINT32_MAX;
        for (uint32_t i = 0; i < (uint32_t)st->num_slots; ++i) {
            if (!st->slots[i].busy) {
                free_idx = i;
                break;
            }
        }
        if (free_idx == UINT32_MAX) break;

        /* Acquire GPU slot if --gpus is active */
        int32_t gpu_idx = -1;
        if (st->cfg->use_gpus && gnp_gpu_count(st->gpu_mgr) > 0) {
            gpu_idx = gnp_gpu_acquire(st->gpu_mgr, rcre_prof_now_ns());
            if (gpu_idx < 0) {
                break; /* All GPUs currently VRAM-saturated; wait for a completion */
            }
        }

        if (st->cfg->pipe_mode) {
            GNP_PipeChunk chunk = {0};
            if (gnp_pipe_reader_next(st->pipe_reader, &chunk) != 0 || chunk.eof) {
                st->inputs_exhausted = true;
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                break;
            }
            uint64_t seq = st->next_seq++;
            if (gnp_joblog_should_skip(st->joblog, seq)) {
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                gnp_int_commit_seq_skipped(st, seq);
                continue;
            }
            bool is_zc = gnp_pipe_reader_is_zero_copy(st->pipe_reader);
            if (gnp_int_launch_on_slot(st, free_idx, seq, 0, nullptr, 0,
                                       chunk.data, chunk.len, chunk.len, is_zc, 0, gpu_idx) != 0) {
                gnp_int_handle_spawn_failure(st, seq, gpu_idx);
            }
        } else if (st->cfg->worker_mode) {
            if (st->next_worker_batch >= st->num_worker_batches) {
                st->inputs_exhausted = true;
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                break;
            }
            const WorkerBatch* wb = &st->worker_batches[st->next_worker_batch++];
            if (st->next_worker_batch >= st->num_worker_batches) {
                st->inputs_exhausted = true;
            }
            uint64_t seq = st->next_seq++;
            if (gnp_joblog_should_skip(st->joblog, seq)) {
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                gnp_int_commit_seq_skipped(st, seq);
                continue;
            }
            if (gnp_int_launch_on_slot(st, free_idx, seq, 0, nullptr, 0,
                                       wb->payload.data, wb->payload.len, wb->head_len,
                                       true, wb->item_count, gpu_idx) != 0) {
                gnp_int_handle_spawn_failure(st, seq, gpu_idx);
            }
        } else {
            RCRE_ArenaTemp arg_tmp = rcre_arena_temp_begin(st->scratch_arena);
            const RCRE_Slice* tuple = nullptr;
            size_t nargs = 0;
            if (!gnp_int_fetch_next_arg_tuple(st, st->scratch_arena, &tuple, &nargs)) {
                rcre_arena_temp_end(arg_tmp);
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                break;
            }
            uint64_t seq = st->next_seq++;
            if (gnp_joblog_should_skip(st->joblog, seq)) {
                rcre_arena_temp_end(arg_tmp);
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                gnp_int_commit_seq_skipped(st, seq);
                continue;
            }
            int lrc = gnp_int_launch_on_slot(st, free_idx, seq, 0, tuple, nargs,
                                             nullptr, 0, 0, false, 0, gpu_idx);
            rcre_arena_temp_end(arg_tmp);
            if (lrc != 0) {
                gnp_int_handle_spawn_failure(st, seq, gpu_idx);
            }
        }
    }
}

/* ========================================================================= */
/* Persistent --worker Stream Batch Partitioner                              */
/* ========================================================================= */

typedef struct {
    size_t idx;
    size_t len;
} WorkerLptEntry;

static int worker_lpt_cmp_desc(const void* a, const void* b) {
    const WorkerLptEntry* ea = (const WorkerLptEntry*)a;
    const WorkerLptEntry* eb = (const WorkerLptEntry*)b;
    if (ea->len > eb->len) return -1;
    if (ea->len < eb->len) return 1;
    if (ea->idx < eb->idx) return -1;
    if (ea->idx > eb->idx) return 1;
    return 0;
}

int gnp_int_prepare_persistent_workers(EngineState* st) {
    size_t workers = st->num_slots;
    if (st->total_arg_jobs > 0 && st->total_arg_jobs < workers) {
        workers = st->total_arg_jobs;
    }
    if (workers == 0) {
        st->inputs_exhausted = true;
        return 0;
    }

    RCRE_StrBuilder* feeds = (RCRE_StrBuilder*)rcre_arena_alloc(st->perm_arena, workers * sizeof(RCRE_StrBuilder), 8);
    size_t* last_start     = (size_t*)rcre_arena_alloc(st->perm_arena, workers * sizeof(size_t), 8);
    size_t* counts         = (size_t*)rcre_arena_alloc(st->perm_arena, workers * sizeof(size_t), 8);
    WorkerBatch* batches   = (WorkerBatch*)rcre_arena_alloc(st->perm_arena, workers * sizeof(WorkerBatch), 8);
    if (!feeds || !last_start || !counts || !batches) return -1;

    for (size_t w = 0; w < workers; ++w) {
        feeds[w]      = rcre_sb_init(st->perm_arena, 1024);
        last_start[w] = 0;
        counts[w]     = 0;
    }

    bool used_lpt = false;
    if (st->cfg->num_sources == 1 && st->cfg->colsep.len == 0 &&
        st->cfg->sources[0].count > 1 && workers > 1) {
        const RCRE_Slice* items = st->cfg->sources[0].items;
        size_t n = st->cfg->sources[0].count;
        size_t min_len = items[0].len;
        size_t max_len = items[0].len;
        for (size_t i = 1; i < n; ++i) {
            if (items[i].len < min_len) min_len = items[i].len;
            if (items[i].len > max_len) max_len = items[i].len;
        }
        if (max_len > 64 && max_len > (min_len > 0 ? min_len : 1) * 4) {
            WorkerLptEntry* entries = (WorkerLptEntry*)malloc(n * sizeof(WorkerLptEntry));
            if (entries) {
                for (size_t i = 0; i < n; ++i) {
                    entries[i].idx = i;
                    entries[i].len = items[i].len;
                }
                qsort(entries, n, sizeof(WorkerLptEntry), worker_lpt_cmp_desc);
                for (size_t k = 0; k < n; ++k) {
                    size_t best_w = 0;
                    size_t best_load = feeds[0].len;
                    for (size_t w = 1; w < workers; ++w) {
                        if (feeds[w].len < best_load) {
                            best_load = feeds[w].len;
                            best_w = w;
                        }
                    }
                    last_start[best_w] = feeds[best_w].len;
                    (void)rcre_sb_append_slice(&feeds[best_w], items[entries[k].idx]);
                    (void)rcre_sb_append_byte(&feeds[best_w], '\n');
                    counts[best_w]++;
                }
                free(entries);
                st->inputs_exhausted = true;
                used_lpt = true;
            }
        }
    }

    if (!used_lpt) {
        size_t rr = 0;
        while (true) {
            RCRE_ArenaTemp arg_tmp = rcre_arena_temp_begin(st->scratch_arena);
            const RCRE_Slice* tuple = nullptr;
            size_t nargs = 0;
            if (!gnp_int_fetch_next_arg_tuple(st, st->scratch_arena, &tuple, &nargs)) {
                rcre_arena_temp_end(arg_tmp);
                break;
            }
            last_start[rr] = feeds[rr].len;
            for (size_t a = 0; a < nargs; ++a) {
                if (a > 0) (void)rcre_sb_append_byte(&feeds[rr], '\t');
                (void)rcre_sb_append_slice(&feeds[rr], tuple[a]);
            }
            (void)rcre_sb_append_byte(&feeds[rr], '\n');
            counts[rr]++;
            rr = (rr + 1) % workers;
            rcre_arena_temp_end(arg_tmp);
        }
    }

    size_t nbatches = 0;
    for (size_t w = 0; w < workers; ++w) {
        if (counts[w] == 0) continue;
        RCRE_Slice p = rcre_sb_to_slice(&feeds[w]);
        batches[nbatches++] = (WorkerBatch){
            .payload    = p,
            .head_len   = (counts[w] >= 2) ? last_start[w] : p.len,
            .item_count = counts[w]
        };
    }

    st->worker_batches     = batches;
    st->num_worker_batches = nbatches;
    st->next_worker_batch  = 0;
    st->total_arg_jobs     = nbatches;
    st->inputs_exhausted   = (nbatches == 0);
    return 0;
}

/* ========================================================================= */
/* Slot Count Resolution (-j / --cores / GPU count)                          */
/* ========================================================================= */

size_t gnp_int_resolve_slot_count(const GNP_Config* cfg) {
    if (cfg->jobs > 0) return cfg->jobs;
    RCRE_CpuTopology topo = rcre_cpu_get_topology();
    if (cfg->core_policy == GNP_CORES_PERF && topo.perf_cores > 0) {
        return (topo.perf_cores < topo.effective_quota_cores)
               ? topo.perf_cores : topo.effective_quota_cores;
    }
    if (cfg->core_policy == GNP_CORES_EFF && topo.eff_cores > 0) {
        return (topo.eff_cores < topo.effective_quota_cores)
               ? topo.eff_cores : topo.effective_quota_cores;
    }
    return (topo.effective_quota_cores > 0) ? topo.effective_quota_cores : 4;
}
