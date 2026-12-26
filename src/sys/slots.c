/**
 * @file slots.c
 * @brief Job Slot I/O: capture slabs, stdin pumping, ordered commit, finalization
 *
 * Slot-level state machines of the single-threaded engine. All functions here
 * run exclusively on the reactor thread; no locking is involved by design.
 */

#include "engine_int.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ========================================================================= */
/* Output Buffer Slab + Spill File                                           */
/* ========================================================================= */

void gnp_int_cap_reset(CaptureBuf* cb) {
    cb->len         = 0;
    cb->total_bytes = 0;
    cb->spilled     = false;
    gnp_fd_close(&cb->spill_fd);
}

int gnp_int_cap_append(CaptureBuf* cb, const uint8_t* data, size_t n) {
    if (n == 0) return 0;
    cb->total_bytes += n;

    if (!cb->spilled && cb->len + n <= GNP_SLOT_RING_BYTES) {
        memcpy(cb->slab + cb->len, data, n);
        cb->len += n;
        return 0;
    }

    if (!cb->spilled) {
        if (gnp_temp_spill_open(&cb->spill_fd) != 0) {
            return -1;
        }
        if (cb->len > 0 && gnp_fd_write_all(cb->spill_fd.raw, cb->slab, cb->len) != 0) {
            return -1;
        }
        cb->len     = 0;
        cb->spilled = true;
    }
    return gnp_fd_write_all(cb->spill_fd.raw, data, n);
}

void gnp_int_cap_flush_to_fd(CaptureBuf* cb, int dst_fd, uint8_t* copy_scratch, size_t scratch_cap) {
    if (cb->spilled) {
        (void)gnp_fd_copy_to(cb->spill_fd, dst_fd, copy_scratch, scratch_cap);
    } else if (cb->len > 0) {
        (void)gnp_fd_write_all(dst_fd, cb->slab, cb->len);
    }
    gnp_int_cap_reset(cb);
}

/* ========================================================================= */
/* Non-Blocking Pipe Drainers                                                */
/* ========================================================================= */

void gnp_int_drain_capture_pipe(EngineState* st, JobSlot* slot, bool is_stderr) {
    GNP_Fd* pfd     = is_stderr ? &slot->err_r : &slot->out_r;
    bool*   eof_flg = is_stderr ? &slot->err_eof : &slot->out_eof;
    CaptureBuf* cap = is_stderr ? &slot->err_cap : &slot->out_cap;

    if (*eof_flg || !gnp_fd_valid(*pfd)) {
        *eof_flg = true;
        return;
    }

    while (true) {
        ssize_t n = read(pfd->raw, st->io_scratch, sizeof(st->io_scratch));
        if (n > 0) {
            if (gnp_int_cap_append(cap, st->io_scratch, (size_t)n) != 0) {
                if (!slot->io_error) {
                    slot->io_error = true;
                    fprintf(stderr, "gnewp: error: failed to buffer/spill output for seq %llu: %s\n",
                            (unsigned long long)slot->seq, strerror(errno));
                }
            }
            if (st->prof) {
                rcre_prof_io_record(st->prof, false, (uint64_t)n);
            }
        } else if (n == 0) {
            *eof_flg = true;
            gnp_fd_close(pfd);
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            *eof_flg = true;
            gnp_fd_close(pfd);
            break;
        }
    }
}

/* ========================================================================= */
/* Worker Two-Phase Stdin Handshake                                          */
/* ========================================================================= */

static void release_slot_mmap_chunk(EngineState* st, JobSlot* slot) {
    if (st->cfg->pipe_mode && st->pipe_reader &&
        gnp_pipe_reader_is_zero_copy(st->pipe_reader) &&
        !slot->in_chunk_released && slot->in_ptr && slot->in_len > 0) {
        gnp_pipe_reader_release_chunk(st->pipe_reader, slot->in_ptr, slot->in_len);
        slot->in_chunk_released = true;
    }
}

void gnp_int_pump_slot_stdin(EngineState* st, uint32_t slot_idx) {
    JobSlot* slot = &st->slots[slot_idx];
    if (!gnp_fd_valid(slot->in_w)) return;

    size_t limit = slot->in_tail_unlocked ? slot->in_len : slot->in_head_len;

    while (slot->in_written < limit) {
        size_t rem = limit - slot->in_written;
        ssize_t w = write(slot->in_w.raw, slot->in_ptr + slot->in_written, rem);
        if (w > 0) {
            slot->in_written += (size_t)w;
            if (st->prof) {
                rcre_prof_io_record(st->prof, true, (uint64_t)w);
            }
        } else if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!slot->in_watching) {
                    if (gnp_int_reactor_watch_fd(st, slot->in_w.raw, true, EV_TAG_SLOT_IN, slot_idx) == 0) {
                        slot->in_watching = true;
                    }
                }
                return;
            }
            /* EPIPE or child closed stdin before receiving full payload */
            slot->in_delivery_partial = true;
            slot->in_watching         = false;
            gnp_fd_close(&slot->in_w);
            release_slot_mmap_chunk(st, slot);
            return;
        } else {
            break;
        }
    }

    if (slot->in_written >= slot->in_len) {
        slot->in_watching = false;
        gnp_fd_close(&slot->in_w);
        release_slot_mmap_chunk(st, slot);
    } else if (slot->in_watching) {
        /* Reached Phase 1 head_len boundary; pause write readiness until child drains head */
        gnp_int_reactor_unwatch_fd(st, slot->in_w.raw, true);
        slot->in_watching = false;
    }
}

bool gnp_int_advance_worker_handshakes(EngineState* st) {
    if (!st->cfg->worker_mode) return false;
    bool waiting = false;
    for (uint32_t i = 0; i < (uint32_t)st->num_slots; ++i) {
        JobSlot* slot = &st->slots[i];
        if (!slot->busy || slot->proc_exited || !gnp_fd_valid(slot->in_w)) continue;
        if (!slot->in_tail_unlocked && slot->in_written >= slot->in_head_len) {
            size_t unread = 0;
            if (gnp_fd_unread_bytes(slot->in_r_probe, &unread) == 0 && unread == 0) {
                slot->in_tail_unlocked = true;
                gnp_int_pump_slot_stdin(st, i);
            } else {
                waiting = true;
            }
        }
    }
    return waiting;
}

/* ========================================================================= */
/* Ordered (-k) Commit Queue                                                 */
/* ========================================================================= */

void gnp_int_flush_ordered_ready(EngineState* st) {
    while (st->ordered_head && st->ordered_head->seq == st->next_commit_seq) {
        OrderedNode* node = st->ordered_head;
        st->ordered_head  = node->next;

        if (gnp_fd_valid(node->out_spill)) {
            (void)gnp_fd_copy_to(node->out_spill, STDOUT_FILENO, st->io_scratch, sizeof(st->io_scratch));
            gnp_fd_close(&node->out_spill);
        } else if (node->out_len > 0 && node->out_mem) {
            (void)gnp_fd_write_all(STDOUT_FILENO, node->out_mem, node->out_len);
        }

        if (gnp_fd_valid(node->err_spill)) {
            (void)gnp_fd_copy_to(node->err_spill, STDERR_FILENO, st->io_scratch, sizeof(st->io_scratch));
            gnp_fd_close(&node->err_spill);
        } else if (node->err_len > 0 && node->err_mem) {
            (void)gnp_fd_write_all(STDERR_FILENO, node->err_mem, node->err_len);
        }

        free(node->out_mem);
        free(node->err_mem);
        free(node);
        st->next_commit_seq++;
    }
}

void gnp_int_commit_slot_output(EngineState* st, JobSlot* slot) {
    if (!st->cfg->keep_order) {
        gnp_int_cap_flush_to_fd(&slot->out_cap, STDOUT_FILENO, st->io_scratch, sizeof(st->io_scratch));
        gnp_int_cap_flush_to_fd(&slot->err_cap, STDERR_FILENO, st->io_scratch, sizeof(st->io_scratch));
        return;
    }

    if (slot->seq == st->next_commit_seq) {
        gnp_int_cap_flush_to_fd(&slot->out_cap, STDOUT_FILENO, st->io_scratch, sizeof(st->io_scratch));
        gnp_int_cap_flush_to_fd(&slot->err_cap, STDERR_FILENO, st->io_scratch, sizeof(st->io_scratch));
        st->next_commit_seq++;
        gnp_int_flush_ordered_ready(st);
        return;
    }

    /* Park out-of-order completion in sorted list so slot is freed immediately */
    OrderedNode* node = (OrderedNode*)calloc(1, sizeof(OrderedNode));
    if (!node) {
        gnp_int_cap_flush_to_fd(&slot->out_cap, STDOUT_FILENO, st->io_scratch, sizeof(st->io_scratch));
        gnp_int_cap_flush_to_fd(&slot->err_cap, STDERR_FILENO, st->io_scratch, sizeof(st->io_scratch));
        return;
    }
    node->seq       = slot->seq;
    node->out_spill = GNP_FD_INVALID;
    node->err_spill = GNP_FD_INVALID;

    if (slot->out_cap.spilled) {
        node->out_spill        = slot->out_cap.spill_fd;
        slot->out_cap.spill_fd = GNP_FD_INVALID;
    } else if (slot->out_cap.len > 0) {
        node->out_mem = (uint8_t*)malloc(slot->out_cap.len);
        if (node->out_mem) {
            memcpy(node->out_mem, slot->out_cap.slab, slot->out_cap.len);
            node->out_len = slot->out_cap.len;
        }
    }
    gnp_int_cap_reset(&slot->out_cap);

    if (slot->err_cap.spilled) {
        node->err_spill        = slot->err_cap.spill_fd;
        slot->err_cap.spill_fd = GNP_FD_INVALID;
    } else if (slot->err_cap.len > 0) {
        node->err_mem = (uint8_t*)malloc(slot->err_cap.len);
        if (node->err_mem) {
            memcpy(node->err_mem, slot->err_cap.slab, slot->err_cap.len);
            node->err_len = slot->err_cap.len;
        }
    }
    gnp_int_cap_reset(&slot->err_cap);

    OrderedNode** cur = &st->ordered_head;
    while (*cur && (*cur)->seq < node->seq) {
        cur = &((*cur)->next);
    }
    node->next = *cur;
    *cur       = node;
}

/* Advances the commit cursor past a resume-skipped (never launched) seq */
void gnp_int_commit_seq_skipped(EngineState* st, uint64_t seq) {
    if (st->cfg->keep_order && seq == st->next_commit_seq) {
        st->next_commit_seq++;
        gnp_int_flush_ordered_ready(st);
    }
}

/* ========================================================================= */
/* Failure Policy & Slot Finalization                                        */
/* ========================================================================= */

static void kill_slot_tree(pid_t pid, int sig) {
    if (pid <= 0) return;
    /* Signal the child's dedicated process group first so grandchildren/pipelines
     * die promptly and release capture pipe write fds, then fall back to PID. */
    (void)kill(-pid, sig);
    (void)kill(pid, sig);
}

void gnp_int_record_failure_policy(EngineState* st, int job_exit_code, RCRE_Slice cmd_display) {
    if (st->failed_jobs < 254) {
        st->failed_jobs++;
    }
    if (st->cfg->halt_policy != GNP_HALT_NEVER) {
        if (!st->halt_triggered) {
            st->halt_triggered = true;
            st->halt_exit_code = (job_exit_code != 0) ? job_exit_code : 1;
            if (cmd_display.len > 0 && cmd_display.data) {
                fprintf(stderr, "gnewp: This job failed:\n%.*s\n",
                        (int)cmd_display.len, (const char*)cmd_display.data);
            }
        }
        if (st->cfg->halt_policy == GNP_HALT_SOON_FAIL) {
            st->stop_dispatch = true;
        } else if (st->cfg->halt_policy == GNP_HALT_NOW_FAIL) {
            st->stop_dispatch = true;
            st->abort_now     = true;
            for (size_t i = 0; i < st->num_slots; ++i) {
                if (st->slots[i].busy && !st->slots[i].proc_exited && st->slots[i].pid > 0) {
                    kill_slot_tree(st->slots[i].pid, SIGTERM);
                }
            }
        }
    }
}

static inline void gnp_int_accumulate_rusage(EngineState* st, const struct rusage* ru) {
    if (!st || !ru) return;
    uint64_t u_ns = (uint64_t)ru->ru_utime.tv_sec * 1000000000ULL +
                    (uint64_t)ru->ru_utime.tv_usec * 1000ULL;
    uint64_t s_ns = (uint64_t)ru->ru_stime.tv_sec * 1000000000ULL +
                    (uint64_t)ru->ru_stime.tv_usec * 1000ULL;
    uint64_t rss_b = (ru->ru_maxrss > 0) ?
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
        (uint64_t)ru->ru_maxrss : 0;
#else
        (uint64_t)ru->ru_maxrss * 1024ULL : 0;
#endif
    st->audit.total_user_ns += u_ns;
    st->audit.total_sys_ns  += s_ns;
    if (rss_b > st->audit.peak_job_rss_bytes) {
        st->audit.peak_job_rss_bytes = rss_b;
    }
    st->audit.sum_job_rss_bytes += rss_b;
    st->audit.total_in_blocks   += (uint64_t)ru->ru_inblock;
    st->audit.total_out_blocks  += (uint64_t)ru->ru_oublock;
    st->audit.total_vol_csw     += (uint64_t)ru->ru_nvcsw;
    st->audit.total_invol_csw   += (uint64_t)ru->ru_nivcsw;
    st->audit.total_majflt      += (uint64_t)ru->ru_majflt;
    st->audit.total_minflt      += (uint64_t)ru->ru_minflt;
}

void gnp_int_try_finalize_slot(EngineState* st, uint32_t slot_idx) {
    JobSlot* slot = &st->slots[slot_idx];
    if (!slot->busy || !slot->proc_exited || !slot->out_eof || !slot->err_eof) {
        return;
    }

    uint64_t now_ns  = rcre_prof_now_ns();
    double runtime_s = (now_ns > slot->start_mono_ns)
                       ? ((double)(now_ns - slot->start_mono_ns) * 1e-9) : 0.0;

    size_t leftover_stdin = 0;
    if (gnp_fd_valid(slot->in_r_probe)) {
        (void)gnp_fd_unread_bytes(slot->in_r_probe, &leftover_stdin);
    }

    slot->in_watching = false;
    gnp_fd_close(&slot->in_w);
    gnp_fd_close(&slot->in_r_probe);
    gnp_fd_close(&slot->out_r);
    gnp_fd_close(&slot->err_r);
    release_slot_mmap_chunk(st, slot);

    if (st->cfg->worker_mode && !st->cfg->dry_run && slot->worker_items_assigned > 0) {
        if (slot->in_delivery_partial || slot->in_written < slot->in_len || leftover_stdin > 0) {
            fprintf(stderr,
                    "gnewp: error: --worker slot %u (seq %llu) exited before draining stdin to EOF "
                    "(%zu/%zu bytes written to pipe; %zu bytes still unread in kernel buffer at exit)\n",
                    slot->slot_id, (unsigned long long)slot->seq,
                    slot->in_written, slot->in_len, leftover_stdin);
            if (slot->exit_code == 0) {
                slot->exit_code = 1;
            }
        }
    }

    if (slot->io_error && slot->exit_code == 0) {
        slot->exit_code = 1;
    }

    bool failed = (slot->exit_code != 0 || slot->term_sig != 0);

    /* Retry failed non-pipe, non-worker job if --retries > attempt and not halting */
    if (failed && !st->abort_now && !st->cfg->pipe_mode && !st->cfg->worker_mode &&
        slot->attempt < st->cfg->retries) {
        uint32_t next_attempt = slot->attempt + 1;
        uint64_t seq          = slot->seq;
        int32_t  held_gpu     = slot->gpu_idx;
        size_t   nargs        = slot->num_saved_args;

        RCRE_ArenaTemp retry_tmp = rcre_arena_temp_begin(st->scratch_arena);
        RCRE_Slice* saved = nullptr;
        if (nargs > 0) {
            saved = (RCRE_Slice*)rcre_arena_alloc(st->scratch_arena, nargs * sizeof(RCRE_Slice), 8);
            if (saved) {
                memcpy(saved, slot->saved_args, nargs * sizeof(RCRE_Slice));
            }
        }

        if (nargs == 0 || saved != nullptr) {
            st->retried_jobs++;
            gnp_int_accumulate_rusage(st, &slot->rusage);
            memset(&slot->rusage, 0, sizeof(slot->rusage));
            gnp_int_cap_reset(&slot->out_cap);
            gnp_int_cap_reset(&slot->err_cap);
            slot->busy    = false;
            slot->gpu_idx = -1;
            st->active_count--;

            int lrc = gnp_int_launch_on_slot(st, slot_idx, seq, next_attempt, saved, nargs,
                                             nullptr, 0, 0, false, 0, held_gpu);
            rcre_arena_temp_end(retry_tmp);
            if (lrc == 0) {
                return;
            }
            /* Retry spawn failed: restore held_gpu so finalization below releases it once */
            slot->gpu_idx = held_gpu;
        } else {
            rcre_arena_temp_end(retry_tmp);
        }
    }

    if (slot->gpu_idx >= 0) {
        gnp_gpu_release(st->gpu_mgr, slot->gpu_idx, now_ns);
        slot->gpu_idx = -1;
    }

    if (st->prof) {
        RCRE_ProfScope fake_scope = {
            .ctx    = st->prof,
            .name   = "job_slot_exec",
            .begin  = slot->start_cycles,
            .active = 1
        };
        (void)rcre_prof_scope_end(&fake_scope);
    }

    size_t recv_bytes = slot->out_cap.total_bytes + slot->err_cap.total_bytes;
    (void)gnp_joblog_record(st->joblog,
                            slot->seq,
                            slot->start_epoch,
                            runtime_s,
                            slot->in_written,
                            recv_bytes,
                            slot->exit_code,
                            slot->term_sig,
                            rcre_slice_from_parts(slot->cmd_summary, slot->cmd_summary_len));

    gnp_int_commit_slot_output(st, slot);
    gnp_int_accumulate_rusage(st, &slot->rusage);
    memset(&slot->rusage, 0, sizeof(slot->rusage));

    if (slot->busy) {
        slot->busy = false;
        st->active_count--;
    }
    slot->pid = -1;
    st->completed_jobs++;

    if (st->cfg->eta_bar && st->total_arg_jobs > 0) {
        fprintf(stderr, "\rgnewp: %llu / %zu jobs completed (%d failed)",
                (unsigned long long)st->completed_jobs, st->total_arg_jobs, st->failed_jobs + (failed ? 1 : 0));
    }

    if (failed) {
        gnp_int_record_failure_policy(st, slot->exit_code,
                                      rcre_slice_from_parts(slot->cmd_summary, slot->cmd_summary_len));
    }
}

/* ========================================================================= */
/* Child Reaping & Signal Draining                                           */
/* ========================================================================= */

void gnp_int_reap_exited_children(EngineState* st) {
    while (true) {
        int wstatus = 0;
        struct rusage ru;
        memset(&ru, 0, sizeof(ru));
        pid_t pid = wait4(-1, &wstatus, WNOHANG, &ru);
        if (pid <= 0) break;

        for (uint32_t i = 0; i < (uint32_t)st->num_slots; ++i) {
            JobSlot* slot = &st->slots[i];
            if (slot->busy && slot->pid == pid) {
                slot->proc_exited = true;
                slot->pid         = -1;
                slot->rusage      = ru;
                if (WIFEXITED(wstatus)) {
                    slot->exit_code = WEXITSTATUS(wstatus);
                } else if (WIFSIGNALED(wstatus)) {
                    slot->term_sig  = WTERMSIG(wstatus);
                    slot->exit_code = 128 + slot->term_sig;
                }
                /* Immediate non-blocking pipe drain to capture final trailing bytes */
                gnp_int_drain_capture_pipe(st, slot, false);
                gnp_int_drain_capture_pipe(st, slot, true);
                gnp_int_try_finalize_slot(st, i);
                break;
            }
        }
    }
}

void gnp_int_drain_signal_pipe(EngineState* st) {
    uint8_t sigbuf[64];
    while (true) {
        ssize_t n = read(st->sig_r.raw, sigbuf, sizeof(sigbuf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
            int sig = (int)sigbuf[i];
            if (sig == SIGINT || sig == SIGTERM) {
                if (st->term_signal_received == 0) {
                    st->term_signal_received = sig;
                }
                st->stop_dispatch = true;
                st->abort_now     = true;
                for (size_t k = 0; k < st->num_slots; ++k) {
                    if (st->slots[k].busy && !st->slots[k].proc_exited && st->slots[k].pid > 0) {
                        kill_slot_tree(st->slots[k].pid, SIGTERM);
                    }
                }
            }
        }
    }
    gnp_int_reap_exited_children(st);
}

/* ========================================================================= */
/* Slot Table Init / Teardown                                                */
/* ========================================================================= */

void gnp_int_slot_init(JobSlot* slot, size_t idx, uint8_t* out_slab, uint8_t* err_slab) {
    memset(slot, 0, sizeof(*slot));
    slot->slot_id          = (uint32_t)(idx + 1);
    slot->pid              = -1;
    slot->gpu_idx          = -1;
    slot->in_w             = GNP_FD_INVALID;
    slot->in_r_probe       = GNP_FD_INVALID;
    slot->out_r            = GNP_FD_INVALID;
    slot->err_r            = GNP_FD_INVALID;
    slot->out_cap.slab     = out_slab;
    slot->out_cap.spill_fd = GNP_FD_INVALID;
    slot->err_cap.slab     = err_slab;
    slot->err_cap.spill_fd = GNP_FD_INVALID;
}

void gnp_int_slot_teardown(JobSlot* slot) {
    gnp_fd_close(&slot->in_w);
    gnp_fd_close(&slot->in_r_probe);
    gnp_fd_close(&slot->out_r);
    gnp_fd_close(&slot->err_r);
    gnp_int_cap_reset(&slot->out_cap);
    gnp_int_cap_reset(&slot->err_cap);
    free(slot->owned_in_buf);
    free(slot->saved_args);
    slot->owned_in_buf = nullptr;
    slot->saved_args   = nullptr;
}
