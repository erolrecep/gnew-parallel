/**
 * @file reactor.c
 * @brief Single-Threaded Event Reactor (kqueue / epoll) & Engine Entry (Rule #3)
 *
 * Strictly single-threaded state machine:
 *  - Async signals (SIGCHLD, SIGINT, SIGTERM) are serialized through a 1-byte
 *    non-blocking self-pipe so zero slot state is mutated in signal context.
 *  - Slot I/O lives in slots.c; task feed & launch in dispatch.c; both are
 *    driven from the main loop here on the sole reactor thread.
 */

#include "engine_int.h"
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

/* ========================================================================= */
/* Platform Reactor Registration Helpers                                     */
/* ========================================================================= */

static inline uintptr_t pack_udata(EventKind kind, uint32_t slot_idx) {
    return ((uintptr_t)slot_idx << 4) | (uintptr_t)(kind & 0xF);
}

static inline void unpack_udata(uintptr_t u, EventKind* out_kind, uint32_t* out_slot_idx) {
    *out_kind     = (EventKind)(u & 0xF);
    *out_slot_idx = (uint32_t)(u >> 4);
}

int gnp_int_reactor_watch_fd(EngineState* st, int raw_fd, bool write_ev, EventKind kind, uint32_t slot_idx) {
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

void gnp_int_reactor_unwatch_fd(EngineState* st, int raw_fd, bool write_ev) {
    if (raw_fd < 0) return;
#if defined(GNP_USE_KQUEUE)
    struct kevent kev;
    int16_t filt = write_ev ? EVFILT_WRITE : EVFILT_READ;
    EV_SET(&kev, (uintptr_t)raw_fd, filt, EV_DELETE, 0, 0, nullptr);
    (void)kevent(st->reactor_fd.raw, &kev, 1, nullptr, 0, nullptr);
#elif defined(GNP_USE_EPOLL)
    (void)write_ev;
    (void)epoll_ctl(st->reactor_fd.raw, EPOLL_CTL_DEL, raw_fd, nullptr);
#endif
}

void gnp_int_reactor_watch_proc(EngineState* st, pid_t pid, uint32_t slot_idx) {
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

static bool is_heavy_interpreter(RCRE_Slice cmd0) {
    RCRE_Slice base = rcre_path_basename(cmd0);
    return rcre_slice_eq_cstr(base, "python")  ||
           rcre_slice_eq_cstr(base, "python3") ||
           rcre_slice_eq_cstr(base, "node")    ||
           rcre_slice_eq_cstr(base, "ruby")    ||
           rcre_slice_eq_cstr(base, "perl")    ||
           rcre_slice_eq_cstr(base, "Rscript") ||
           rcre_slice_eq_cstr(base, "julia");
}

/* ========================================================================= */
/* Top-Level Engine Entry                                                    */
/* ========================================================================= */

int gnp_engine_run(const GNP_Config* cfg,
                   RCRE_Arena* perm_arena,
                   RCRE_ProfContext* prof) {
    return gnp_engine_run_audit(cfg, perm_arena, prof, nullptr);
}

int gnp_engine_run_audit(const GNP_Config* cfg,
                         RCRE_Arena* perm_arena,
                         RCRE_ProfContext* prof,
                         GNP_ResourceAudit* out_audit) {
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

    st->gpu_mgr = cfg->use_gpus
                  ? gnp_gpu_init(cfg->gpu_limit, cfg->vram_per_job_mb, perm_arena)
                  : nullptr;
    st->num_slots = gnp_int_resolve_slot_count(cfg);
    if (cfg->use_gpus && cfg->jobs == 0 && gnp_gpu_count(st->gpu_mgr) > 0) {
        st->num_slots = gnp_gpu_count(st->gpu_mgr);
    }
    if (st->num_slots == 0) st->num_slots = 1;

    /* Determine shell-bypass eligibility & implicit {} append rule */
    st->use_shell = cfg->shell_force || gnp_tokens_need_shell(cfg->cmd_tokens, cfg->num_cmd_tokens);
    bool has_arg_ref = false;
    bool has_any_ph  = gnp_template_has_placeholder(cfg->raw_cmd_template, &has_arg_ref);
    st->auto_append_arg = (!cfg->pipe_mode && !cfg->worker_mode && cfg->num_cmd_tokens > 0 && !has_any_ph);
    if (!cfg->pipe_mode && !cfg->worker_mode && cfg->num_sources > 0 && has_any_ph && !has_arg_ref) {
        fprintf(stderr, "gnewp: warning: command template uses {#}/{%%}/{gpu} without {}/{N}; input arguments are not auto-appended\n");
    }

    if (!cfg->pipe_mode && cfg->num_sources > 0) {
        size_t prod = 1;
        for (size_t s = 0; s < cfg->num_sources; ++s) {
            size_t cnt = cfg->sources[s].count;
            if (cnt == 0) {
                prod = 0;
                break;
            }
            if (prod > SIZE_MAX / cnt) {
                fprintf(stderr, "gnewp: cartesian job count overflows size_t\n");
                rcre_arena_destroy(st->scratch_arena);
                gnp_gpu_shutdown(st->gpu_mgr);
                return -1;
            }
            prod *= cnt;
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
    for (size_t i = 0; i < st->num_slots; ++i) {
        gnp_int_slot_init(&st->slots[i], i,
                          slab_pool + (i * 2 + 0) * GNP_SLOT_RING_BYTES,
                          slab_pool + (i * 2 + 1) * GNP_SLOT_RING_BYTES);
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

    (void)gnp_int_reactor_watch_fd(st, st->sig_r.raw, false, EV_TAG_SIGPIPE, 0);

    /* Partition persistent --worker streams if requested, then prime initial slots */
    if (cfg->worker_mode && !cfg->pipe_mode) {
        if (gnp_int_prepare_persistent_workers(st) != 0) {
            s_sig_pipe_w = -1;
            (void)sigaction(SIGCHLD, &old_chld, nullptr);
            (void)sigaction(SIGINT,  &old_int,  nullptr);
            (void)sigaction(SIGTERM, &old_term, nullptr);
            gnp_fd_close(&st->sig_r);
            gnp_fd_close(&st->sig_w);
            gnp_fd_close(&st->reactor_fd);
            free(slab_pool);
            gnp_pipe_reader_close(st->pipe_reader);
            gnp_joblog_close(st->joblog);
            rcre_arena_destroy(st->scratch_arena);
            gnp_gpu_shutdown(st->gpu_mgr);
            return -1;
        }
    }
    if (!cfg->worker_mode && !cfg->pipe_mode && !cfg->dry_run &&
        st->total_arg_jobs > 20 && cfg->num_cmd_tokens > 0 &&
        getenv("GNEWP_NO_TIPS") == nullptr &&
        is_heavy_interpreter(cfg->cmd_tokens[0])) {
        RCRE_Slice base = rcre_path_basename(cfg->cmd_tokens[0]);
        fprintf(stderr,
                "gnewp: tip: %zu per-item '%.*s' invocations detected; --worker amortizes interpreter startup across %zu persistent processes (set GNEWP_NO_TIPS=1 to silence)\n",
                st->total_arg_jobs, (int)base.len, (const char*)base.data, st->num_slots);
    }

    st->engine_start_ns = rcre_prof_now_ns();
    gnp_int_dispatch_available_slots(st);

    /* Main single-threaded reactor loop */
    while (st->active_count > 0 || (!st->stop_dispatch && !st->inputs_exhausted)) {
        gnp_int_dispatch_available_slots(st);
        if (st->active_count == 0 && (st->stop_dispatch || st->inputs_exhausted)) {
            break;
        }

        bool fast_handshake_poll = gnp_int_advance_worker_handshakes(st);

#if defined(GNP_USE_KQUEUE)
        struct kevent events[128];
        struct timespec timeout = {
            .tv_sec  = 0,
            .tv_nsec = (fast_handshake_poll ? 1 : 50) * 1000 * 1000
        };
        int nev = kevent(st->reactor_fd.raw, nullptr, 0, events, 128, &timeout);
        if (nev < 0) {
            if (errno == EINTR) {
                gnp_int_drain_signal_pipe(st);
                continue;
            }
            break;
        }
        for (int e = 0; e < nev; ++e) {
            EventKind kind = 0;
            uint32_t sidx  = 0;
            unpack_udata((uintptr_t)events[e].udata, &kind, &sidx);
            if (kind == EV_TAG_SIGPIPE) {
                gnp_int_drain_signal_pipe(st);
            } else if (sidx < st->num_slots && st->slots[sidx].busy) {
                if (kind == EV_TAG_SLOT_OUT) {
                    gnp_int_drain_capture_pipe(st, &st->slots[sidx], false);
                    (void)gnp_int_advance_worker_handshakes(st);
                    gnp_int_try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_ERR) {
                    gnp_int_drain_capture_pipe(st, &st->slots[sidx], true);
                    (void)gnp_int_advance_worker_handshakes(st);
                    gnp_int_try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_IN) {
                    gnp_int_pump_slot_stdin(st, sidx);
                } else if (kind == EV_TAG_SLOT_PROC) {
                    gnp_int_reap_exited_children(st);
                }
            }
        }
#elif defined(GNP_USE_EPOLL)
        struct epoll_event events[128];
        int nev = epoll_wait(st->reactor_fd.raw, events, 128, fast_handshake_poll ? 1 : 50);
        if (nev < 0) {
            if (errno == EINTR) {
                gnp_int_drain_signal_pipe(st);
                continue;
            }
            break;
        }
        for (int e = 0; e < nev; ++e) {
            EventKind kind = 0;
            uint32_t sidx  = 0;
            unpack_udata((uintptr_t)events[e].data.u64, &kind, &sidx);
            if (kind == EV_TAG_SIGPIPE) {
                gnp_int_drain_signal_pipe(st);
            } else if (sidx < st->num_slots && st->slots[sidx].busy) {
                if (kind == EV_TAG_SLOT_OUT) {
                    gnp_int_drain_capture_pipe(st, &st->slots[sidx], false);
                    (void)gnp_int_advance_worker_handshakes(st);
                    gnp_int_try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_ERR) {
                    gnp_int_drain_capture_pipe(st, &st->slots[sidx], true);
                    (void)gnp_int_advance_worker_handshakes(st);
                    gnp_int_try_finalize_slot(st, sidx);
                } else if (kind == EV_TAG_SLOT_IN) {
                    gnp_int_pump_slot_stdin(st, sidx);
                }
            }
        }
#endif
        /* Safety sweep on every reactor tick */
        gnp_int_reap_exited_children(st);
    }

    gnp_int_flush_ordered_ready(st);
    if (cfg->eta_bar && st->total_arg_jobs > 0) {
        fprintf(stderr, "\n");
    }

    /* Compute and emit resource efficiency audit if requested */
    uint64_t engine_end_ns = rcre_prof_now_ns();
    st->audit.wall_time_ns = (engine_end_ns > st->engine_start_ns) ? (engine_end_ns - st->engine_start_ns) : 0;
    st->audit.slots        = st->num_slots;
    st->audit.jobs_completed = st->completed_jobs;
    st->audit.jobs_failed    = (uint64_t)st->failed_jobs;
    st->audit.jobs_retried   = (uint64_t)st->retried_jobs;

    RCRE_CpuTopology topo = rcre_cpu_get_topology();
    st->audit.host_logical_cores = topo.logical_cores;
    st->audit.host_perf_cores    = topo.perf_cores;
    st->audit.host_eff_cores     = topo.eff_cores;
    st->audit.host_ram_bytes     = gnp_host_physical_ram_bytes();

    gnp_audit_compute(&st->audit);

    if (out_audit) {
        *out_audit = st->audit;
    }
    if (cfg->audit) {
        gnp_audit_print_report(&st->audit, cfg->audit_format, stderr);
    }

    /* Restore signal handlers & tear down cleanly */
    s_sig_pipe_w = -1;
    (void)sigaction(SIGCHLD, &old_chld, nullptr);
    (void)sigaction(SIGINT,  &old_int,  nullptr);
    (void)sigaction(SIGTERM, &old_term, nullptr);

    for (size_t i = 0; i < st->num_slots; ++i) {
        gnp_int_slot_teardown(&st->slots[i]);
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

    /*
     * GNU Parallel exit-status semantics (verified against GNU parallel 20261022):
     *   --halt <mode,fail=...>  -> exit with the failing job's own status
     *   no --halt, N failures   -> exit N, capped at 101
     *   terminated by signal    -> 128 + signal
     */
    if (st->halt_triggered) {
        return st->halt_exit_code;
    }
    if (st->term_signal_received != 0 && st->failed_jobs == 0) {
        return 128 + st->term_signal_received;
    }
    return (st->failed_jobs > 100) ? 101 : st->failed_jobs;
}
