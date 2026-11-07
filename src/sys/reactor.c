/**
 * @file reactor.c
 * @brief Single-Threaded Event Reactor (kqueue / epoll) & Job Orchestrator (Rule #3)
 *
 * Strictly single-threaded state machine:
 *  - Async signals (SIGCHLD, SIGINT, SIGTERM) are serialized through a 1-byte
 *    non-blocking self-pipe so zero slot state is mutated in signal context.
 *  - Child stdout/stderr capture uses pre-allocated 64 KiB slabs per slot,
 *    spilling to unlinked temp files only if output exceeds 64 KiB.
 *  - Enforces Unified Memory / Linux PSI guardrails and NVML VRAM reservations.
 */

#include "gnewp.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define GNP_USE_KQUEUE 1
#include <sys/event.h>
#elif defined(__linux__)
#define GNP_USE_EPOLL 1
#include <sys/epoll.h>
#endif

/* ========================================================================= */
/* Async-Signal-Safe Self-Pipe                                               */
/* ========================================================================= */

static volatile sig_atomic_t s_sig_pipe_w = -1;

static void reactor_signal_handler(int signo) {
    int saved = errno;
    int fd = (int)s_sig_pipe_w;
    if (fd >= 0) {
        uint8_t b = (uint8_t)signo;
        ssize_t ignored = write(fd, &b, 1);
        (void)ignored;
    }
    errno = saved;
}

static double wall_epoch_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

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

static void cap_reset(CaptureBuf* cb) {
    cb->len         = 0;
    cb->total_bytes = 0;
    cb->spilled     = false;
    gnp_fd_close(&cb->spill_fd);
}

static int cap_append(CaptureBuf* cb, const uint8_t* data, size_t n) {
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

static void cap_flush_to_fd(CaptureBuf* cb, int dst_fd, uint8_t* copy_scratch, size_t scratch_cap) {
    if (cb->spilled) {
        (void)gnp_fd_copy_to(cb->spill_fd, dst_fd, copy_scratch, scratch_cap);
    } else if (cb->len > 0) {
        (void)gnp_fd_write_all(dst_fd, cb->slab, cb->len);
    }
    cap_reset(cb);
}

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
    uint32_t    slot_id;        /* 1-based slot number {%} */
    bool        busy;
    pid_t       pid;
    uint64_t    seq;            /* 1-based {#}             */
    uint32_t    attempt;        /* 0 .. cfg->retries       */
    int32_t     gpu_idx;        /* >=0 when holding GPU    */
    double      start_epoch;
    uint64_t    start_mono_ns;
    uint64_t    start_cycles;

    /* Saved argument slices for retries & joblog */
    RCRE_Slice  saved_args[GNP_MAX_INPUT_SOURCES];
    size_t      num_saved_args;
    char        cmd_summary[256];
    size_t      cmd_summary_len;

    /* Pipe input state (--pipe or --worker) */
    GNP_Fd         in_w;
    const uint8_t* in_ptr;      /* Zero-copy mmap pointer or owned_in_buf */
    uint8_t*       owned_in_buf;
    size_t         owned_in_cap;
    size_t         in_len;
    size_t         in_written;

    /* Output capture pipes */
    GNP_Fd      out_r;
    GNP_Fd      err_r;
    CaptureBuf  out_cap;
    CaptureBuf  err_cap;

    bool        proc_exited;
    bool        out_eof;
    bool        err_eof;
    int         exit_code;
    int         term_sig;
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

    /* Argument Cartesian iterator */
    size_t            cart_indices[GNP_MAX_INPUT_SOURCES];
    size_t            total_arg_jobs;
    bool              inputs_exhausted;
    uint64_t          next_seq;

    /* Ordered output commit queue (-k) */
    uint64_t          next_commit_seq;
    OrderedNode*      ordered_head;

    /* Termination & exit status tracking */
    bool              stop_dispatch;
    bool              abort_now;
    int               failed_jobs;
    uint64_t          completed_jobs;

    uint8_t           io_scratch[65536];
} EngineState;

static inline uintptr_t pack_udata(EventKind kind, uint32_t slot_idx) {
    return ((uintptr_t)slot_idx << 4) | (uintptr_t)(kind & 0xF);
}

static inline void unpack_udata(uintptr_t u, EventKind* out_kind, uint32_t* out_slot_idx) {
    *out_kind     = (EventKind)(u & 0xF);
    *out_slot_idx = (uint32_t)(u >> 4);
}

/* ========================================================================= */
/* Platform Reactor Registration Helpers                                     */
/* ========================================================================= */

static int reactor_watch_fd(EngineState* st, int raw_fd, bool write_ev, EventKind kind, uint32_t slot_idx) {
    if (raw_fd < 0) return -1;
    uintptr_t tag = pack_udata(kind, slot_idx);
#if defined(GNP_USE_KQUEUE)
    struct kevent kev;
    int16_t filt = write_ev ? EVFILT_WRITE : EVFILT_READ;
    EV_SET(&kev, (uintptr_t)raw_fd, filt, EV_ADD | EV_ENABLE, 0, 0, (void*)tag);
    return kevent(st->reactor_fd.raw, &kev, 1, nullptr, 0, nullptr);
#elif defined(GNP_USE_EPOLL)
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events   = write_ev ? EPOLLOUT : EPOLLIN;
    ev.data.u64 = (uint64_t)tag;
    return epoll_ctl(st->reactor_fd.raw, EPOLL_CTL_ADD, raw_fd, &ev);
#endif
}

static void reactor_watch_proc(EngineState* st, pid_t pid, uint32_t slot_idx) {
#if defined(GNP_USE_KQUEUE)
    if (pid <= 0) return;
    struct kevent kev;
    uintptr_t tag = pack_udata(EV_TAG_SLOT_PROC, slot_idx);
    EV_SET(&kev, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, (void*)tag);
    /* Ignore ESRCH if short-lived child already exited; SIGCHLD sweep catches it */
    (void)kevent(st->reactor_fd.raw, &kev, 1, nullptr, 0, nullptr);
#else
    (void)st;
    (void)pid;
    (void)slot_idx;
#endif
}

/* ========================================================================= */
/* Non-Blocking Pipe Read/Write Drainers                                     */
/* ========================================================================= */

static void drain_capture_pipe(EngineState* st, JobSlot* slot, bool is_stderr) {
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
            (void)cap_append(cap, st->io_scratch, (size_t)n);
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

static void pump_slot_stdin(EngineState* st, JobSlot* slot) {
    if (!gnp_fd_valid(slot->in_w)) return;

    while (slot->in_written < slot->in_len) {
        size_t rem = slot->in_len - slot->in_written;
        ssize_t w = write(slot->in_w.raw, slot->in_ptr + slot->in_written, rem);
        if (w > 0) {
            slot->in_written += (size_t)w;
            if (st->prof) {
                rcre_prof_io_record(st->prof, true, (uint64_t)w);
            }
        } else if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            /* EPIPE or child closed stdin early -> close our write end cleanly */
            slot->in_written = slot->in_len;
            break;
        } else {
            break;
        }
    }

    if (slot->in_written >= slot->in_len) {
        gnp_fd_close(&slot->in_w);
    }
}

/* ========================================================================= */
/* Output Commit & Ordered (-k) Queue                                        */
/* ========================================================================= */

static void flush_ordered_ready(EngineState* st) {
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

static void commit_slot_output(EngineState* st, JobSlot* slot) {
    if (!st->cfg->keep_order) {
        cap_flush_to_fd(&slot->out_cap, STDOUT_FILENO, st->io_scratch, sizeof(st->io_scratch));
        cap_flush_to_fd(&slot->err_cap, STDERR_FILENO, st->io_scratch, sizeof(st->io_scratch));
        return;
    }

    if (slot->seq == st->next_commit_seq) {
        cap_flush_to_fd(&slot->out_cap, STDOUT_FILENO, st->io_scratch, sizeof(st->io_scratch));
        cap_flush_to_fd(&slot->err_cap, STDERR_FILENO, st->io_scratch, sizeof(st->io_scratch));
        st->next_commit_seq++;
        flush_ordered_ready(st);
        return;
    }

    /* Park out-of-order completion in sorted list so slot is freed immediately */
    OrderedNode* node = (OrderedNode*)calloc(1, sizeof(OrderedNode));
    if (!node) {
        cap_flush_to_fd(&slot->out_cap, STDOUT_FILENO, st->io_scratch, sizeof(st->io_scratch));
        cap_flush_to_fd(&slot->err_cap, STDERR_FILENO, st->io_scratch, sizeof(st->io_scratch));
        return;
    }
    node->seq       = slot->seq;
    node->out_spill = GNP_FD_INVALID;
    node->err_spill = GNP_FD_INVALID;

    if (slot->out_cap.spilled) {
        node->out_spill      = slot->out_cap.spill_fd;
        slot->out_cap.spill_fd = GNP_FD_INVALID;
    } else if (slot->out_cap.len > 0) {
        node->out_mem = (uint8_t*)malloc(slot->out_cap.len);
        if (node->out_mem) {
            memcpy(node->out_mem, slot->out_cap.slab, slot->out_cap.len);
            node->out_len = slot->out_cap.len;
        }
    }
    cap_reset(&slot->out_cap);

    if (slot->err_cap.spilled) {
        node->err_spill      = slot->err_cap.spill_fd;
        slot->err_cap.spill_fd = GNP_FD_INVALID;
    } else if (slot->err_cap.len > 0) {
        node->err_mem = (uint8_t*)malloc(slot->err_cap.len);
        if (node->err_mem) {
            memcpy(node->err_mem, slot->err_cap.slab, slot->err_cap.len);
            node->err_len = slot->err_cap.len;
        }
    }
    cap_reset(&slot->err_cap);

    OrderedNode** cur = &st->ordered_head;
    while (*cur && (*cur)->seq < node->seq) {
        cur = &((*cur)->next);
    }
    node->next = *cur;
    *cur       = node;
}

/* ========================================================================= */
/* Job Launch & Retry Logic                                                  */
/* ========================================================================= */

static int launch_on_slot(EngineState* st,
                          uint32_t slot_idx,
                          uint64_t seq,
                          uint32_t attempt,
                          const RCRE_Slice* args,
                          size_t num_args,
                          const uint8_t* pipe_data,
                          size_t pipe_len,
                          bool pipe_is_zero_copy,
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
        if (st->cfg->keep_order && seq == st->next_commit_seq) {
            st->next_commit_seq++;
        }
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

    bool has_stdin_payload = (pipe_data != nullptr && pipe_len > 0) || st->cfg->pipe_mode;
    if (has_stdin_payload) {
        if (gnp_pipe_open(&in_r, &in_w, false, true) != 0) {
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

    /* Always close child-side pipe ends in parent immediately */
    gnp_fd_close(&out_w);
    gnp_fd_close(&err_w);
    gnp_fd_close(&in_r);

    if (rc != 0) {
        fprintf(stderr, "gnewp: failed to spawn '%.*s': %s\n",
                (int)display_cmd.len, (const char*)display_cmd.data, strerror(errno));
        gnp_fd_close(&out_r);
        gnp_fd_close(&err_r);
        gnp_fd_close(&in_w);
        if (gpu_idx >= 0) {
            gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
        }
        st->failed_jobs++;
        rcre_arena_temp_end(tmp);
        return -1;
    }

    slot->busy          = true;
    slot->pid           = child_pid;
    slot->seq           = seq;
    slot->attempt       = attempt;
    slot->gpu_idx       = gpu_idx;
    slot->start_epoch   = wall_epoch_seconds();
    slot->start_mono_ns = rcre_prof_now_ns();
    slot->start_cycles  = rcre_prof_cycles();
    slot->proc_exited   = false;
    slot->out_eof       = false;
    slot->err_eof       = false;
    slot->exit_code     = 0;
    slot->term_sig      = 0;
    slot->out_r         = out_r;
    slot->err_r         = err_r;
    cap_reset(&slot->out_cap);
    cap_reset(&slot->err_cap);

    slot->num_saved_args = (num_args <= GNP_MAX_INPUT_SOURCES) ? num_args : GNP_MAX_INPUT_SOURCES;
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

    (void)reactor_watch_fd(st, slot->out_r.raw, false, EV_TAG_SLOT_OUT, slot_idx);
    (void)reactor_watch_fd(st, slot->err_r.raw, false, EV_TAG_SLOT_ERR, slot_idx);
    reactor_watch_proc(st, child_pid, slot_idx);

    if (has_stdin_payload) {
        slot->in_w       = in_w;
        slot->in_len     = pipe_len;
        slot->in_written = 0;
        if (pipe_len == 0) {
            gnp_fd_close(&slot->in_w);
        } else if (pipe_is_zero_copy) {
            slot->in_ptr = pipe_data;
            pump_slot_stdin(st, slot);
            if (gnp_fd_valid(slot->in_w)) {
                (void)reactor_watch_fd(st, slot->in_w.raw, true, EV_TAG_SLOT_IN, slot_idx);
            }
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
                pump_slot_stdin(st, slot);
                if (gnp_fd_valid(slot->in_w)) {
                    (void)reactor_watch_fd(st, slot->in_w.raw, true, EV_TAG_SLOT_IN, slot_idx);
                }
            } else {
                gnp_fd_close(&slot->in_w);
            }
        }
    }

    st->active_count++;
    rcre_arena_temp_end(tmp);
    return 0;
}

static bool fetch_next_arg_tuple(EngineState* st, RCRE_Slice* out_args, size_t* out_nargs) {
    const GNP_Config* cfg = st->cfg;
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
        *out_nargs = gnp_colsep_split(raw_line, cfg->colsep, out_args, GNP_MAX_INPUT_SOURCES);
    } else {
        for (size_t s = 0; s < cfg->num_sources; ++s) {
            out_args[s] = cfg->sources[s].items[st->cart_indices[s]];
        }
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

static void dispatch_available_slots(EngineState* st) {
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
                if (st->cfg->keep_order && seq == st->next_commit_seq) {
                    st->next_commit_seq++;
                    flush_ordered_ready(st);
                }
                continue;
            }
            bool is_zc = gnp_pipe_reader_is_zero_copy(st->pipe_reader);
            (void)launch_on_slot(st, free_idx, seq, 0, nullptr, 0, chunk.data, chunk.len, is_zc, gpu_idx);
        } else {
            RCRE_Slice tuple[GNP_MAX_INPUT_SOURCES];
            size_t nargs = 0;
            if (!fetch_next_arg_tuple(st, tuple, &nargs)) {
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                break;
            }
            uint64_t seq = st->next_seq++;
            if (gnp_joblog_should_skip(st->joblog, seq)) {
                if (gpu_idx >= 0) gnp_gpu_release(st->gpu_mgr, gpu_idx, rcre_prof_now_ns());
                if (st->cfg->keep_order && seq == st->next_commit_seq) {
                    st->next_commit_seq++;
                    flush_ordered_ready(st);
                }
                continue;
            }
            (void)launch_on_slot(st, free_idx, seq, 0, tuple, nargs, nullptr, 0, false, gpu_idx);
        }
    }
}

/* ========================================================================= */
/* Slot Completion & Signal Reaping                                          */
/* ========================================================================= */

static void try_finalize_slot(EngineState* st, uint32_t slot_idx) {
    JobSlot* slot = &st->slots[slot_idx];
    if (!slot->busy || !slot->proc_exited || !slot->out_eof || !slot->err_eof) {
        return;
    }

    uint64_t now_ns  = rcre_prof_now_ns();
    double runtime_s = (now_ns > slot->start_mono_ns)
                       ? ((double)(now_ns - slot->start_mono_ns) * 1e-9) : 0.0;

    gnp_fd_close(&slot->in_w);
    gnp_fd_close(&slot->out_r);
    gnp_fd_close(&slot->err_r);

    bool failed = (slot->exit_code != 0 || slot->term_sig != 0);

    /* Retry failed non-pipe job if --retries > attempt and not halting */
    if (failed && !st->abort_now && !st->cfg->pipe_mode && slot->attempt < st->cfg->retries) {
        uint32_t next_attempt = slot->attempt + 1;
        uint64_t seq          = slot->seq;
        int32_t  held_gpu     = slot->gpu_idx;
        size_t   nargs        = slot->num_saved_args;
        RCRE_Slice saved[GNP_MAX_INPUT_SOURCES];
        for (size_t a = 0; a < nargs; ++a) saved[a] = slot->saved_args[a];

        cap_reset(&slot->out_cap);
        cap_reset(&slot->err_cap);
        slot->busy = false;
        st->active_count--;

        if (launch_on_slot(st, slot_idx, seq, next_attempt, saved, nargs, nullptr, 0, false, held_gpu) == 0) {
            return;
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

    commit_slot_output(st, slot);

    slot->busy = false;
    slot->pid  = -1;
    st->active_count--;
    st->completed_jobs++;

    if (st->cfg->eta_bar && st->total_arg_jobs > 0) {
        fprintf(stderr, "\rgnewp: %llu / %zu jobs completed (%d failed)",
                (unsigned long long)st->completed_jobs, st->total_arg_jobs, st->failed_jobs + (failed ? 1 : 0));
    }

    if (failed) {
        if (st->failed_jobs < 254) st->failed_jobs++;
        if (st->cfg->halt_policy == GNP_HALT_SOON_FAIL) {
            st->stop_dispatch = true;
        } else if (st->cfg->halt_policy == GNP_HALT_NOW_FAIL) {
            st->stop_dispatch = true;
            st->abort_now     = true;
            for (size_t i = 0; i < st->num_slots; ++i) {
                if (st->slots[i].busy && st->slots[i].pid > 0) {
                    (void)kill(st->slots[i].pid, SIGTERM);
                }
            }
        }
    }
}

static void reap_exited_children(EngineState* st) {
    while (true) {
        int wstatus = 0;
        pid_t pid = waitpid(-1, &wstatus, WNOHANG);
        if (pid <= 0) break;

        for (uint32_t i = 0; i < (uint32_t)st->num_slots; ++i) {
            JobSlot* slot = &st->slots[i];
            if (slot->busy && slot->pid == pid) {
                slot->proc_exited = true;
                if (WIFEXITED(wstatus)) {
                    slot->exit_code = WEXITSTATUS(wstatus);
                } else if (WIFSIGNALED(wstatus)) {
                    slot->term_sig  = WTERMSIG(wstatus);
                    slot->exit_code = 128 + slot->term_sig;
                }
                /* Immediate non-blocking pipe drain to capture final trailing bytes */
                drain_capture_pipe(st, slot, false);
                drain_capture_pipe(st, slot, true);
                try_finalize_slot(st, i);
                break;
            }
        }
    }
}

static void drain_signal_pipe(EngineState* st) {
    uint8_t sigbuf[64];
    while (true) {
        ssize_t n = read(st->sig_r.raw, sigbuf, sizeof(sigbuf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
            int sig = (int)sigbuf[i];
            if (sig == SIGINT || sig == SIGTERM) {
                st->stop_dispatch = true;
                st->abort_now     = true;
                for (size_t k = 0; k < st->num_slots; ++k) {
                    if (st->slots[k].busy && st->slots[k].pid > 0) {
                        (void)kill(st->slots[k].pid, SIGTERM);
                    }
                }
            }
        }
    }
    reap_exited_children(st);
}

/* ========================================================================= */
/* Persistent --worker Stream Mode                                           */
/* ========================================================================= */

static int run_persistent_workers(EngineState* st) {
    /* Spawn up to num_slots long-lived worker processes, round-robin feeding input lines */
    size_t workers = st->num_slots;
    if (st->total_arg_jobs > 0 && st->total_arg_jobs < workers) {
        workers = st->total_arg_jobs;
    }
    if (workers == 0) return 0;

    /* Concatenate partitioned lines per worker upfront so non-blocking reactor feeds all */
    RCRE_StrBuilder* feeds = (RCRE_StrBuilder*)rcre_arena_alloc(st->perm_arena, workers * sizeof(RCRE_StrBuilder), 8);
    if (!feeds) return -1;
    for (size_t w = 0; w < workers; ++w) {
        feeds[w] = rcre_sb_init(st->perm_arena, 1024);
    }

    size_t rr = 0;
    RCRE_Slice tuple[GNP_MAX_INPUT_SOURCES];
    size_t nargs = 0;
    while (fetch_next_arg_tuple(st, tuple, &nargs)) {
        for (size_t a = 0; a < nargs; ++a) {
            if (a > 0) (void)rcre_sb_append_byte(&feeds[rr], '\t');
            (void)rcre_sb_append_slice(&feeds[rr], tuple[a]);
        }
        (void)rcre_sb_append_byte(&feeds[rr], '\n');
        rr = (rr + 1) % workers;
    }

    st->inputs_exhausted = true;
    for (uint32_t w = 0; w < (uint32_t)workers; ++w) {
        RCRE_Slice payload = rcre_sb_to_slice(&feeds[w]);
        if (payload.len == 0) continue;
        int32_t gpu_idx = -1;
        if (st->cfg->use_gpus && gnp_gpu_count(st->gpu_mgr) > 0) {
            gpu_idx = (int32_t)(w % gnp_gpu_count(st->gpu_mgr));
        }
        (void)launch_on_slot(st, w, (uint64_t)(w + 1), 0, nullptr, 0, payload.data, payload.len, true, gpu_idx);
    }
    return 0;
}

/* ========================================================================= */
/* Top-Level Engine Entry                                                    */
/* ========================================================================= */

static size_t resolve_slot_count(const GNP_Config* cfg) {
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

int gnp_engine_run(const GNP_Config* cfg,
                   RCRE_Arena* perm_arena,
                   RCRE_ProfContext* prof) {
    if (!cfg || !perm_arena) return -1;

    EngineState* st = (EngineState*)rcre_arena_alloc(perm_arena, sizeof(EngineState), 64);
    if (!st) return -1;
    memset(st, 0, sizeof(*st));

    st->cfg             = cfg;
    st->perm_arena      = perm_arena;
    st->prof            = prof;
    st->reactor_fd      = GNP_FD_INVALID;
    st->sig_r           = GNP_FD_INVALID;
    st->sig_w           = GNP_FD_INVALID;
    st->next_seq        = 1;
    st->next_commit_seq = 1;

    st->scratch_arena = rcre_arena_create(4 * 1024 * 1024);
    if (!st->scratch_arena) return -1;

    st->gpu_mgr = gnp_gpu_init(cfg->gpu_limit, cfg->vram_per_job_mb, perm_arena);
    st->num_slots = resolve_slot_count(cfg);
    if (cfg->use_gpus && cfg->jobs == 0 && gnp_gpu_count(st->gpu_mgr) > 0) {
        st->num_slots = gnp_gpu_count(st->gpu_mgr);
    }
    if (st->num_slots == 0) st->num_slots = 1;

    /* Determine shell-bypass eligibility & implicit {} append rule */
    st->use_shell = cfg->shell_force || gnp_template_needs_shell(cfg->raw_cmd_template);
    bool has_brace = (rcre_slice_find_byte(cfg->raw_cmd_template, '{') != RCRE_NPOS);
    st->auto_append_arg = (!cfg->pipe_mode && !cfg->worker_mode && cfg->num_cmd_tokens > 0 && !has_brace);

    if (!cfg->pipe_mode && cfg->num_sources > 0) {
        size_t prod = 1;
        for (size_t s = 0; s < cfg->num_sources; ++s) {
            prod *= cfg->sources[s].count;
        }
        st->total_arg_jobs = prod;
        if (prod == 0) {
            rcre_arena_destroy(st->scratch_arena);
            gnp_gpu_shutdown(st->gpu_mgr);
            return 0;
        }
    }

    if (cfg->joblog_path) {
        st->joblog = gnp_joblog_open(cfg->joblog_path, cfg->resume, cfg->resume_failed, perm_arena);
        if (!st->joblog) {
            fprintf(stderr, "gnewp: cannot open joblog '%s'\n", cfg->joblog_path);
            rcre_arena_destroy(st->scratch_arena);
            gnp_gpu_shutdown(st->gpu_mgr);
            return -1;
        }
    }

    if (cfg->pipe_mode) {
        st->pipe_reader = gnp_pipe_reader_open(STDIN_FILENO, cfg->block_bytes,
                                               cfg->split_mode, cfg->rec_end, perm_arena);
        if (!st->pipe_reader) {
            gnp_joblog_close(st->joblog);
            rcre_arena_destroy(st->scratch_arena);
            gnp_gpu_shutdown(st->gpu_mgr);
            return -1;
        }
    }

    /* Allocate slot table + contiguous 64-byte aligned I/O capture slabs */
    st->slots = (JobSlot*)rcre_arena_alloc(perm_arena, st->num_slots * sizeof(JobSlot), 64);
    uint8_t* slab_pool = (uint8_t*)malloc(st->num_slots * 2 * GNP_SLOT_RING_BYTES);
    if (!st->slots || !slab_pool) {
        free(slab_pool);
        gnp_pipe_reader_close(st->pipe_reader);
        gnp_joblog_close(st->joblog);
        rcre_arena_destroy(st->scratch_arena);
        gnp_gpu_shutdown(st->gpu_mgr);
        return -1;
    }
    memset(st->slots, 0, st->num_slots * sizeof(JobSlot));
    for (size_t i = 0; i < st->num_slots; ++i) {
        st->slots[i].slot_id          = (uint32_t)(i + 1);
        st->slots[i].pid              = -1;
        st->slots[i].gpu_idx          = -1;
        st->slots[i].in_w             = GNP_FD_INVALID;
        st->slots[i].out_r            = GNP_FD_INVALID;
        st->slots[i].err_r            = GNP_FD_INVALID;
        st->slots[i].out_cap.slab     = slab_pool + (i * 2 + 0) * GNP_SLOT_RING_BYTES;
        st->slots[i].out_cap.spill_fd = GNP_FD_INVALID;
        st->slots[i].err_cap.slab     = slab_pool + (i * 2 + 1) * GNP_SLOT_RING_BYTES;
        st->slots[i].err_cap.spill_fd = GNP_FD_INVALID;
    }

    /* Open OS event reactor & signal serialization self-pipe */
#if defined(GNP_USE_KQUEUE)
    st->reactor_fd.raw = kqueue();
    if (st->reactor_fd.raw >= 0) (void)fcntl(st->reactor_fd.raw, F_SETFD, FD_CLOEXEC);
#elif defined(GNP_USE_EPOLL)
    st->reactor_fd.raw = epoll_create1(EPOLL_CLOEXEC);
#endif

    if (!gnp_fd_valid(st->reactor_fd) || gnp_pipe_open(&st->sig_r, &st->sig_w, true, true) != 0) {
        gnp_fd_close(&st->reactor_fd);
        free(slab_pool);
        gnp_pipe_reader_close(st->pipe_reader);
        gnp_joblog_close(st->joblog);
        rcre_arena_destroy(st->scratch_arena);
        gnp_gpu_shutdown(st->gpu_mgr);
        return -1;
    }

    s_sig_pipe_w = st->sig_w.raw;
    (void)signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = reactor_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    struct sigaction old_chld, old_int, old_term;
    (void)sigaction(SIGCHLD, &sa, &old_chld);
    (void)sigaction(SIGINT,  &sa, &old_int);
    (void)sigaction(SIGTERM, &sa, &old_term);

    (void)reactor_watch_fd(st, st->sig_r.raw, false, EV_TAG_SIGPIPE, 0);

    /* Prime initial batch */
    if (cfg->worker_mode && !cfg->pipe_mode) {
        (void)run_persistent_workers(st);
    } else {
        dispatch_available_slots(st);
    }

    /* Main single-threaded reactor loop */
    while (st->active_count > 0 || (!st->stop_dispatch && !st->inputs_exhausted)) {
        dispatch_available_slots(st);
        if (st->active_count == 0 && (st->stop_dispatch || st->inputs_exhausted)) {
            break;
        }

#if defined(GNP_USE_KQUEUE)
        struct kevent events[128];
        struct timespec timeout = { .tv_sec = 0, .tv_nsec = 50 * 1000 * 1000 }; /* 50ms periodic pressure/VRAM recheck */
        int nev = kevent(st->reactor_fd.raw, nullptr, 0, events, 128, &timeout);
        if (nev < 0) {
            if (errno == EINTR) {
                drain_signal_pipe(st);
                continue;
            }
            break;
        }
        for (int e = 0; e < nev; ++e) {
            EventKind kind = 0;
            uint32_t sidx  = 0;
            unpack_udata((uintptr_t)events[e].udata, &kind, &sidx);
            if (kind == EV_TAG_SIGPIPE) {
                drain_signal_pipe(st);
            } else if (sidx < st->num_slots && st->slots[sidx].busy) {
                if (kind == EV_TAG_SLOT_OUT) {
                    drain_capture_pipe(st, &st->slots[sidx], false);
                    try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_ERR) {
                    drain_capture_pipe(st, &st->slots[sidx], true);
                    try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_IN) {
                    pump_slot_stdin(st, &st->slots[sidx]);
                } else if (kind == EV_TAG_SLOT_PROC) {
                    reap_exited_children(st);
                }
            }
        }
#elif defined(GNP_USE_EPOLL)
        struct epoll_event events[128];
        int nev = epoll_wait(st->reactor_fd.raw, events, 128, 50);
        if (nev < 0) {
            if (errno == EINTR) {
                drain_signal_pipe(st);
                continue;
            }
            break;
        }
        for (int e = 0; e < nev; ++e) {
            EventKind kind = 0;
            uint32_t sidx  = 0;
            unpack_udata((uintptr_t)events[e].data.u64, &kind, &sidx);
            if (kind == EV_TAG_SIGPIPE) {
                drain_signal_pipe(st);
            } else if (sidx < st->num_slots && st->slots[sidx].busy) {
                if (kind == EV_TAG_SLOT_OUT) {
                    drain_capture_pipe(st, &st->slots[sidx], false);
                    try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_ERR) {
                    drain_capture_pipe(st, &st->slots[sidx], true);
                    try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_IN) {
                    pump_slot_stdin(st, &st->slots[sidx]);
                }
            }
        }
#endif
        /* Safety sweep on every reactor tick */
        reap_exited_children(st);
    }

    flush_ordered_ready(st);
    if (cfg->eta_bar && st->total_arg_jobs > 0) {
        fprintf(stderr, "\n");
    }

    /* Restore signal handlers & tear down cleanly */
    s_sig_pipe_w = -1;
    (void)sigaction(SIGCHLD, &old_chld, nullptr);
    (void)sigaction(SIGINT,  &old_int,  nullptr);
    (void)sigaction(SIGTERM, &old_term, nullptr);

    for (size_t i = 0; i < st->num_slots; ++i) {
        gnp_fd_close(&st->slots[i].in_w);
        gnp_fd_close(&st->slots[i].out_r);
        gnp_fd_close(&st->slots[i].err_r);
        cap_reset(&st->slots[i].out_cap);
        cap_reset(&st->slots[i].err_cap);
        free(st->slots[i].owned_in_buf);
    }
    while (st->ordered_head) {
        OrderedNode* n   = st->ordered_head;
        st->ordered_head = n->next;
        gnp_fd_close(&n->out_spill);
        gnp_fd_close(&n->err_spill);
        free(n->out_mem);
        free(n->err_mem);
        free(n);
    }

    gnp_fd_close(&st->sig_r);
    gnp_fd_close(&st->sig_w);
    gnp_fd_close(&st->reactor_fd);
    free(slab_pool);
    gnp_pipe_reader_close(st->pipe_reader);
    gnp_joblog_close(st->joblog);
    gnp_gpu_shutdown(st->gpu_mgr);
    rcre_arena_destroy(st->scratch_arena);

    return (st->failed_jobs > 100) ? 101 : st->failed_jobs;
}
