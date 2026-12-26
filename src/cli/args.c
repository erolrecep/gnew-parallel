/**
 * @file args.c
 * @brief GNU Parallel-Compatible CLI Flag & ::: / :::: Source Pre-Lexer
 */

#include "gnewp.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool is_regular_executable(const char* path) {
    if (!path || path[0] == '\0') return false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    return access(path, X_OK) == 0;
}

static bool parse_byte_size(RCRE_Slice s, size_t* out_bytes) {
    if (!s.data || s.len == 0 || !out_bytes) return false;
    uint64_t mult = 1;
    uint8_t last = s.data[s.len - 1];
    if (last == 'k' || last == 'K') {
        mult = 1024ULL;
        s.len--;
    } else if (last == 'm' || last == 'M') {
        mult = 1024ULL * 1024ULL;
        s.len--;
    } else if (last == 'g' || last == 'G') {
        mult = 1024ULL * 1024ULL * 1024ULL;
        s.len--;
    }
    uint64_t base = 0;
    if (!rcre_slice_parse_u64(s, &base) || base == 0) return false;
    if (base > ((uint64_t)SIZE_MAX) / mult) return false;
    *out_bytes = (size_t)(base * mult);
    return true;
}

static int parse_cores_policy(const char* val, GNP_CorePolicy* out) {
    if (strcmp(val, "perf") == 0)      { *out = GNP_CORES_PERF; return 0; }
    if (strcmp(val, "eff")  == 0)      { *out = GNP_CORES_EFF;  return 0; }
    if (strcmp(val, "all")  == 0)      { *out = GNP_CORES_ALL;  return 0; }
    fprintf(stderr, "gnewp: unknown --cores policy '%s'\n", val);
    return -1;
}

/*
 * Strict GNU-compatible --halt grammar: never|0, soon,fail=1|1, now,fail=1|2.
 * Bare 'now', bare 'soon', or unknown values are rejected (GNU exits 255 too).
 */
static int parse_halt_policy(const char* val, GNP_HaltPolicy* out) {
    if (strcmp(val, "never") == 0 || strcmp(val, "0") == 0) {
        *out = GNP_HALT_NEVER;      return 0;
    }
    if (strcmp(val, "soon,fail=1") == 0 || strcmp(val, "1") == 0) {
        *out = GNP_HALT_SOON_FAIL;  return 0;
    }
    if (strcmp(val, "now,fail=1") == 0 || strcmp(val, "2") == 0) {
        *out = GNP_HALT_NOW_FAIL;   return 0;
    }
    fprintf(stderr,
            "gnewp: invalid --halt value '%s' (supported: never, 0, soon,fail=1, 1, now,fail=1, 2)\n", val);
    return -1;
}

static uint8_t* read_entire_fd(FILE* fp, RCRE_Arena* arena, size_t* out_len) {
    *out_len = 0;
    size_t cap = 8192;
    size_t len = 0;
    uint8_t* tmp = (uint8_t*)malloc(cap);
    if (!tmp) return nullptr;

    while (true) {
        if (len == cap) {
            size_t ncap = cap * 2;
            uint8_t* grown = (uint8_t*)realloc(tmp, ncap);
            if (!grown) { free(tmp); return nullptr; }
            tmp = grown;
            cap = ncap;
        }
        size_t n = fread(tmp + len, 1, cap - len, fp);
        len += n;
        if (n == 0) {
            if (feof(fp)) break;
            free(tmp);
            return nullptr;
        }
    }

    uint8_t* perm = (uint8_t*)rcre_arena_alloc(arena, len > 0 ? len : 1, 8);
    if (!perm) {
        free(tmp);
        return nullptr;
    }
    if (len > 0) {
        memcpy(perm, tmp, len);
    }
    free(tmp);
    *out_len = len;
    return perm;
}

static int load_items_from_buffer(const uint8_t* buf,
                                  size_t len,
                                  bool null_delim,
                                  RCRE_Arena* arena,
                                  GNP_InputSource* dst_src) {
    uint8_t delim = null_delim ? '\0' : '\n';
    RCRE_Slice full = rcre_slice_from_parts(buf, len);
    size_t est = rcre_slice_count_byte(full, delim) + 1;

    RCRE_Slice* items = (RCRE_Slice*)rcre_arena_alloc(arena, est * sizeof(RCRE_Slice), 8);
    if (!items) return -1;

    size_t count = 0;
    RCRE_Slice rem = full;
    while (rem.len > 0) {
        RCRE_SlicePair p = rcre_slice_split_once_byte(rem, delim);
        RCRE_Slice tok = p.head;
        if (!null_delim && tok.len > 0 && tok.data[tok.len - 1] == '\r') {
            tok.len--;
        }
        /* Skip trailing empty line after final delimiter, matching GNU Parallel */
        if (p.found || tok.len > 0) {
            items[count++] = tok;
        }
        if (!p.found) break;
        rem = p.tail;
    }

    dst_src->items = items;
    dst_src->count = count;
    return 0;
}

static int load_items_from_file(const char* filepath,
                                bool null_delim,
                                RCRE_Arena* arena,
                                GNP_InputSource* dst_src) {
    FILE* fp = (strcmp(filepath, "-") == 0) ? stdin : fopen(filepath, "rb");
    if (!fp) {
        fprintf(stderr, "gnewp: cannot open input file '%s'\n", filepath);
        return -1;
    }
    size_t len = 0;
    uint8_t* data = read_entire_fd(fp, arena, &len);
    if (fp != stdin) fclose(fp);
    if (!data) return -1;
    return load_items_from_buffer(data, len, null_delim, arena, dst_src);
}

static void format_bytes_probe(uint64_t bytes, char* buf, size_t cap) {
    if (bytes == 0) {
        (void)snprintf(buf, cap, "unknown");
        return;
    }
    if (bytes >= 1024ULL * 1024ULL * 1024ULL && (bytes % (1024ULL * 1024ULL * 1024ULL)) == 0) {
        (void)snprintf(buf, cap, "%llu GiB", (unsigned long long)(bytes / (1024ULL * 1024ULL * 1024ULL)));
    } else if (bytes >= 1024ULL * 1024ULL) {
        (void)snprintf(buf, cap, "%.1f MiB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        (void)snprintf(buf, cap, "%.1f KiB", (double)bytes / 1024.0);
    } else {
        (void)snprintf(buf, cap, "%llu B", (unsigned long long)bytes);
    }
}

void gnp_cli_print_probe(void) {
    RCRE_CpuTopology topo = rcre_cpu_get_topology();
    uint32_t grp_perf = 0, grp_eff = 0;
    bool hetero = gnp_host_core_groups(&grp_perf, &grp_eff);

    char ram_buf[64], l1_buf[32], l2_buf[32], l3_buf[32];
    format_bytes_probe(gnp_host_physical_ram_bytes(), ram_buf, sizeof(ram_buf));
    format_bytes_probe((uint64_t)topo.l1d_bytes, l1_buf, sizeof(l1_buf));
    format_bytes_probe((uint64_t)topo.l2_bytes,  l2_buf, sizeof(l2_buf));
    format_bytes_probe((uint64_t)topo.l3_bytes,  l3_buf, sizeof(l3_buf));

#if defined(__APPLE__)
    const char* steering = hetero ? "Mach QoS (P/E cores)" : "homogeneous";
#elif defined(__linux__)
    const char* steering = hetero ? "big.LITTLE sched_setaffinity" : "homogeneous (no-op)";
#else
    const char* steering = "unsupported";
#endif

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    const char* reactor = "kqueue";
#elif defined(__linux__)
    const char* reactor = "epoll";
#else
    const char* reactor = "unknown";
#endif

    char pipe_buf[64];
#if defined(__linux__) && defined(F_SETPIPE_SZ)
    unsigned long long pipe_max = 1048576ULL;
    FILE* pfp = fopen("/proc/sys/fs/pipe-max-size", "r");
    if (pfp) {
        unsigned long long v = 0;
        if (fscanf(pfp, "%llu", &v) == 1 && v > 0) pipe_max = v;
        fclose(pfp);
    }
    (void)snprintf(pipe_buf, sizeof(pipe_buf), "F_SETPIPE_SZ (max %llu B)", pipe_max);
#else
    (void)snprintf(pipe_buf, sizeof(pipe_buf), "OS default");
#endif

    bool has_asan = false;
    bool has_ubsan = false;
#if defined(__SANITIZE_ADDRESS__)
    has_asan = true;
#elif defined(__has_feature)
  #if __has_feature(address_sanitizer)
    has_asan = true;
  #endif
#endif
#if defined(__SANITIZE_UNDEFINED__)
    has_ubsan = true;
#elif defined(__has_feature)
  #if __has_feature(undefined_behavior_sanitizer)
    has_ubsan = true;
  #endif
#endif
    const char* sanitizers = (has_asan && has_ubsan) ? "ASan + UBSan"
                           : has_asan                ? "ASan"
                           : has_ubsan               ? "UBSan"
                                                     : "none";

    printf("gnewp %s | RCRE %d.%d.%d | ABI 0x%06X\n",
           GNEWP_VERSION_STR,
           RCRE_VERSION_MAJOR, RCRE_VERSION_MINOR, RCRE_VERSION_PATCH,
           (unsigned)RCRE_ABI_VERSION);
    printf("CPU:         %s\n", rcre_cpu_get_brand());
    printf("SIMD HAL:    %s\n", rcre_hal.backend_name);
    printf("Topology:    %u logical (P: %u, E: %u, Quota: %u) | Steering: %s\n",
           topo.logical_cores, grp_perf, grp_eff, topo.effective_quota_cores, steering);
    printf("Caches:      L1d %s | L2 %s | L3 %s | cache_line %u B\n",
           l1_buf, l2_buf, l3_buf, topo.cache_line_bytes);
    printf("Memory:      %s physical RAM\n", ram_buf);
    printf("Reactor:     %s\n", reactor);
    printf("Pipe Buffer: %s\n", pipe_buf);
    printf("Sanitizers:  %s\n", sanitizers);
}

void gnp_cli_print_help(const char* prog) {
    RCRE_CpuTopology topo = rcre_cpu_get_topology();
    printf("GNew Parallel (gnewp) v%s — Modern C23 + RCRE Topology & SIMD Task Engine\n", GNEWP_VERSION_STR);
    printf("Host: %s | Logical: %u (P: %u, E: %u, Quota: %u) | SIMD: %s\n\n",
           rcre_cpu_get_brand(),
           topo.logical_cores, topo.perf_cores, topo.eff_cores, topo.effective_quota_cores,
           rcre_hal.backend_name);
    printf("Usage:\n");
    printf("  %s [options] [command [args...]] ::: arg1 arg2 ... [:::: argfile]\n", prog);
    printf("  cat data.fastq | %s --pipe --fastq --block 16M [command]\n\n", prog);
    printf("Core Options:\n");
    printf("  -j, --jobs <N>           Concurrent job slots (0 = auto from quota/tier)\n");
    printf("  --cores <perf|eff|all>   macOS P/E QoS / Linux big.LITTLE affinity (auto -j honors cgroups/SLURM)\n");
    printf("  -k, --keep-order         Preserve strict input sequence order on stdout\n");
    printf("  -u, --ungroup            Emit each job's output as soon as it finishes\n");
    printf("                           (overrides -k if both given; gnewp-specific, not GNU)\n");
    printf("  --use-cpus               GNU 20261022 boolean; mapped to --cores=perf (no-op on Linux)\n");
    printf("  -0, --null               Use NUL ('\\0') input delimiter instead of newline\n");
    printf("  --colsep <sep>           Split input lines into positional {1}..{N} columns\n");
    printf("  --pipe                   Split stdin into record-aligned chunks for children\n");
    printf("  --block <size>           Target chunk size for --pipe (e.g. 64K, 16M, 1G)\n");
    printf("  --recend <str>           Record end delimiter for --pipe (default: '\\n')\n");
    printf("  --fasta / --fastq        Atomic FASTA ('\\n>') or 4-line FASTQ SIMD splitting\n");
    printf("  --gpus[=<N>]             Enable NVML GPU scheduling & CUDA_VISIBLE_DEVICES\n");
    printf("  --vram-per-job <size>    Minimum free VRAM required per GPU task (e.g. 4G, 512M)\n");
    printf("  --worker                 Persistent stdin/stdout workers (drain stdin to EOF; batch --joblog; no --retries)\n");
    printf("  --retries <N>            Retry failed per-item tasks up to N times (not used with --pipe/--worker)\n");
    printf("  --halt <mode>            Halt policy: never | soon,fail=1 | now,fail=1 (propagates failing exit status)\n");
    printf("  --joblog <file>          Write GNU Parallel-compatible TSV execution log\n");
    printf("  --resume / --resume-failed Skip completed (or succeeded) Seq IDs in --joblog\n");
    printf("  --profile <trace.json>   Export Chrome Tracing / Perfetto hardware timeline\n");
    printf("  --audit[=<format>]       Resource efficiency audit: table (default) | json | csv\n");
    printf("  --no-mem-guard           Disable Unified Memory / Linux PSI pressure throttling\n");
    printf("  --shell                  Force /bin/sh -c even when command has no metacharacters\n");
    printf("  --dry-run                Print expanded commands without spawning processes\n");
    printf("  --bar, --eta             Display live progress on stderr\n");
    printf("  --probe                  Print HAL, SIMD, topology, cache, reactor, and pipe diagnostics\n");
    printf("  -h, --help / --version   Show help or version information\n");
}

int gnp_cli_parse(int argc,
                  const char* const* argv,
                  RCRE_Arena* arena,
                  GNP_Config* out_cfg,
                  bool* out_help_or_version) {
    if (!argv || !arena || !out_cfg || !out_help_or_version) return -1;
    *out_help_or_version = false;

    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->block_bytes = 1024ULL * 1024ULL; /* 1 MiB default */
    out_cfg->rec_end     = rcre_slice_from_cstr("\n");
    out_cfg->keep_order  = false;
    bool saw_keep_order = false;   /* -k / --ungroup footgun: warn if both given */
    bool saw_ungroup    = false;
    out_cfg->mem_guard   = true;

    /* Locate first ::: or :::: separator */
    int sep_idx = argc;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], ":::") == 0 || strcmp(argv[i], "::::") == 0) {
            sep_idx = i;
            break;
        }
    }

    int i = 1;
    while (i < sep_idx) {
        const char* a = argv[i];
        if (a[0] != '-' || strcmp(a, "-") == 0) {
            break; /* Start of command template */
        }
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            gnp_cli_print_help(argv[0]);
            *out_help_or_version = true;
            return 0;
        }
        if (strcmp(a, "--probe") == 0) {
            gnp_cli_print_probe();
            *out_help_or_version = true;
            return 0;
        }
        if (strcmp(a, "--version") == 0) {
            printf("gnewp (GNew Parallel) %s [RCRE %d.%d.%d | %s]\n",
                   GNEWP_VERSION_STR,
                   RCRE_VERSION_MAJOR, RCRE_VERSION_MINOR, RCRE_VERSION_PATCH,
                   rcre_hal.backend_name);
            *out_help_or_version = true;
            return 0;
        }
        if (strcmp(a, "-j") == 0 || strcmp(a, "--jobs") == 0) {
            if (++i >= sep_idx) { fprintf(stderr, "gnewp: %s requires an argument\n", a); return -1; }
            uint64_t v = 0;
            if (!rcre_slice_parse_u64(rcre_slice_from_cstr(argv[i]), &v)) {
                fprintf(stderr, "gnewp: invalid job count '%s'\n", argv[i]);
                return -1;
            }
            out_cfg->jobs = (size_t)v;
        } else if (strncmp(a, "-j", 2) == 0 && a[2] != '\0') {
            uint64_t v = 0;
            if (!rcre_slice_parse_u64(rcre_slice_from_cstr(a + 2), &v)) {
                fprintf(stderr, "gnewp: invalid job count '%s'\n", a);
                return -1;
            }
            out_cfg->jobs = (size_t)v;
        } else if (strcmp(a, "--cores") == 0 || strncmp(a, "--cores=", 8) == 0) {
            const char* val = (a[7] == '=') ? (a + 8) : ((++i < sep_idx) ? argv[i] : nullptr);
            if (!val) { fprintf(stderr, "gnewp: --cores requires perf|eff|all\n"); return -1; }
            if (parse_cores_policy(val, &out_cfg->core_policy) != 0) return -1;
        } else if (strcmp(a, "-k") == 0 || strcmp(a, "--keep-order") == 0) {
            out_cfg->keep_order = true;
            saw_keep_order = true;
        } else if (strcmp(a, "-u") == 0 || strcmp(a, "--ungroup") == 0) {
            out_cfg->keep_order = false;
            saw_ungroup = true;
        } else if (strcmp(a, "--use-cpus") == 0) {
            /* GNU 20261022: --use-cpus is a no-argument boolean ("use CPUs instead of
             * cores"). Map to P-core preference (macOS); no-op elsewhere. */
            out_cfg->core_policy = GNP_CORES_PERF;
            fprintf(stderr, "gnewp: note: --use-cpus mapped to --cores=perf (no-op on Linux)\n");
        } else if (strncmp(a, "--use-cpus=", 11) == 0) {
            fprintf(stderr, "gnewp: --use-cpus does not take an argument\n");
            return -1;
        } else if (strcmp(a, "-0") == 0 || strcmp(a, "--null") == 0) {
            out_cfg->null_delim = true;
        } else if (strcmp(a, "--pipe") == 0 || strcmp(a, "--pipepart") == 0) {
            out_cfg->pipe_mode = true;
        } else if (strcmp(a, "--block") == 0 || strncmp(a, "--block=", 8) == 0) {
            const char* val = (a[7] == '=') ? (a + 8) : ((++i < sep_idx) ? argv[i] : nullptr);
            size_t b = 0;
            if (!val || !parse_byte_size(rcre_slice_from_cstr(val), &b)) {
                fprintf(stderr, "gnewp: invalid --block size\n");
                return -1;
            }
            out_cfg->block_bytes = b;
        } else if (strcmp(a, "--recend") == 0) {
            if (++i >= sep_idx) { fprintf(stderr, "gnewp: --recend requires an argument\n"); return -1; }
            out_cfg->rec_end    = rcre_slice_from_cstr(argv[i]);
            out_cfg->split_mode = GNP_SPLIT_DELIM;
        } else if (strcmp(a, "--fasta") == 0) {
            out_cfg->split_mode = GNP_SPLIT_FASTA;
        } else if (strcmp(a, "--fastq") == 0) {
            out_cfg->split_mode = GNP_SPLIT_FASTQ;
        } else if (strcmp(a, "--colsep") == 0) {
            if (++i >= sep_idx) { fprintf(stderr, "gnewp: --colsep requires an argument\n"); return -1; }
            if (strcmp(argv[i], "\\t") == 0) {
                out_cfg->colsep = rcre_slice_from_cstr("\t");
            } else {
                out_cfg->colsep = rcre_slice_from_cstr(argv[i]);
            }
        } else if (strcmp(a, "--dry-run") == 0) {
            out_cfg->dry_run = true;
        } else if (strcmp(a, "--bar") == 0 || strcmp(a, "--eta") == 0) {
            out_cfg->eta_bar = true;
        } else if (strcmp(a, "--no-mem-guard") == 0) {
            out_cfg->mem_guard = false;
        } else if (strcmp(a, "--shell") == 0) {
            out_cfg->shell_force = true;
        } else if (strcmp(a, "--worker") == 0) {
            out_cfg->worker_mode = true;
        } else if (strcmp(a, "--gpus") == 0 || strncmp(a, "--gpus=", 7) == 0) {
            out_cfg->use_gpus = true;
            if (a[6] == '=') {
                uint64_t g = 0;
                if (!rcre_slice_parse_u64(rcre_slice_from_cstr(a + 7), &g)) {
                    fprintf(stderr, "gnewp: invalid --gpus value '%s'\n", a + 7);
                    return -1;
                }
                out_cfg->gpu_limit = (uint32_t)g;
            }
        } else if (strcmp(a, "--vram-per-job") == 0 || strncmp(a, "--vram-per-job=", 15) == 0) {
            const char* val = (a[14] == '=') ? (a + 15) : ((++i < sep_idx) ? argv[i] : nullptr);
            size_t bytes = 0;
            if (!val || !parse_byte_size(rcre_slice_from_cstr(val), &bytes)) {
                fprintf(stderr, "gnewp: invalid --vram-per-job value\n");
                return -1;
            }
            out_cfg->use_gpus = true;
            out_cfg->vram_per_job_mb = (bytes + (1024ULL * 1024ULL - 1ULL)) / (1024ULL * 1024ULL);
        } else if (strcmp(a, "--retries") == 0) {
            if (++i >= sep_idx) { fprintf(stderr, "gnewp: --retries requires a count\n"); return -1; }
            uint64_t r = 0;
            if (!rcre_slice_parse_u64(rcre_slice_from_cstr(argv[i]), &r)) {
                fprintf(stderr, "gnewp: invalid --retries count '%s'\n", argv[i]);
                return -1;
            }
            out_cfg->retries = (uint32_t)r;
        } else if (strcmp(a, "--halt") == 0 || strncmp(a, "--halt=", 7) == 0) {
            const char* val = (a[6] == '=') ? (a + 7) : ((++i < sep_idx) ? argv[i] : nullptr);
            if (!val) {
                fprintf(stderr, "gnewp: --halt requires an argument\n");
                return -1;
            }
            if (parse_halt_policy(val, &out_cfg->halt_policy) != 0) return -1;
        } else if (strcmp(a, "--joblog") == 0) {
            if (++i >= sep_idx) { fprintf(stderr, "gnewp: --joblog requires a file path\n"); return -1; }
            out_cfg->joblog_path = argv[i];
        } else if (strcmp(a, "--resume") == 0) {
            out_cfg->resume = true;
        } else if (strcmp(a, "--resume-failed") == 0) {
            out_cfg->resume_failed = true;
        } else if (strcmp(a, "--profile") == 0) {
            if (++i >= sep_idx) { fprintf(stderr, "gnewp: --profile requires a file path\n"); return -1; }
            out_cfg->profile_path = argv[i];
        } else if (strcmp(a, "--audit") == 0) {
            out_cfg->audit = true;
            out_cfg->audit_format = GNP_AUDIT_TABLE;
        } else if (strncmp(a, "--audit=", 8) == 0) {
            out_cfg->audit = true;
            const char* fmt = a + 8;
            if (strcmp(fmt, "json") == 0) {
                out_cfg->audit_format = GNP_AUDIT_JSON;
            } else if (strcmp(fmt, "table") == 0) {
                out_cfg->audit_format = GNP_AUDIT_TABLE;
            } else if (strcmp(fmt, "csv") == 0) {
                out_cfg->audit_format = GNP_AUDIT_CSV;
            } else {
                fprintf(stderr, "gnewp: invalid --audit format '%s' (supported: table, json, csv)\n", fmt);
                return -1;
            }
        } else {
            fprintf(stderr, "gnewp: unrecognized option '%s'\n", a);
            return -1;
        }
        i++;
    }

    /* Extract command template tokens [i .. sep_idx) */
    if (i < sep_idx) {
        size_t ntok = (size_t)(sep_idx - i);
        out_cfg->cmd_tokens = (RCRE_Slice*)rcre_arena_alloc(arena, ntok * sizeof(RCRE_Slice), 8);
        if (!out_cfg->cmd_tokens) return -1;
        out_cfg->num_cmd_tokens = ntok;

        RCRE_StrBuilder joined = rcre_sb_init(arena, 128);
        for (size_t k = 0; k < ntok; ++k) {
            RCRE_Slice tok = rcre_slice_from_cstr(argv[i + (int)k]);
            out_cfg->cmd_tokens[k] = tok;
            if (k > 0) (void)rcre_sb_append_byte(&joined, ' ');
            (void)rcre_sb_append_slice(&joined, tok);
        }
        out_cfg->raw_cmd_template = rcre_sb_to_slice(&joined);

        /* When the user passes a simple multi-word command as one quoted argument
           (e.g. gnewp 'gzip -9 {}' ::: a.txt) with no shell metacharacters, split on
           ASCII whitespace so direct shell-bypass posix_spawnp still executes cleanly! */
        if (ntok == 1 &&
            (rcre_slice_find_byte(out_cfg->raw_cmd_template, ' ') != RCRE_NPOS ||
             rcre_slice_find_byte(out_cfg->raw_cmd_template, '\t') != RCRE_NPOS) &&
            !gnp_template_needs_shell(out_cfg->raw_cmd_template) &&
            !is_regular_executable(argv[i])) {
            RCRE_Slice s = rcre_slice_trim_ascii(out_cfg->raw_cmd_template);
            size_t cap_toks = rcre_slice_count_byte(s, ' ') + rcre_slice_count_byte(s, '\t') + 1;
            RCRE_Slice* split_toks = (RCRE_Slice*)rcre_arena_alloc(arena, cap_toks * sizeof(RCRE_Slice), 8);
            if (split_toks) {
                size_t st_cnt = 0;
                size_t p = 0;
                while (p < s.len) {
                    while (p < s.len && (s.data[p] == ' ' || s.data[p] == '\t')) p++;
                    if (p >= s.len) break;
                    size_t start = p;
                    while (p < s.len && s.data[p] != ' ' && s.data[p] != '\t') p++;
                    split_toks[st_cnt++] = rcre_slice_sub(s, start, p);
                }
                if (st_cnt > 0) {
                    out_cfg->cmd_tokens     = split_toks;
                    out_cfg->num_cmd_tokens = st_cnt;
                }
            }
        }
    } else if (out_cfg->pipe_mode) {
        /* Default --pipe command is cat when omitted */
        out_cfg->cmd_tokens = (RCRE_Slice*)rcre_arena_alloc(arena, sizeof(RCRE_Slice), 8);
        if (!out_cfg->cmd_tokens) return -1;
        out_cfg->cmd_tokens[0]    = rcre_slice_from_cstr("cat");
        out_cfg->num_cmd_tokens   = 1;
        out_cfg->raw_cmd_template = out_cfg->cmd_tokens[0];
    }

    if (saw_keep_order && saw_ungroup) {
        fprintf(stderr, "gnewp: warning: both -k and -u given; last one wins (keep_order=%d). "
                        "Note: -u/--ungroup is a gnewp short flag, not a GNU option.\n",
                (int)out_cfg->keep_order);
    }

    /* Parse ::: and :::: input sources */
    int cur = sep_idx;
    while (cur < argc) {
        bool is_file_src = (strcmp(argv[cur], "::::") == 0);
        cur++;
        int next_sep = cur;
        while (next_sep < argc &&
               strcmp(argv[next_sep], ":::") != 0 &&
               strcmp(argv[next_sep], "::::") != 0) {
            next_sep++;
        }

        if (is_file_src) {
            for (int f = cur; f < next_sep; ++f) {
                if (out_cfg->num_sources >= GNP_MAX_INPUT_SOURCES) {
                    fprintf(stderr, "gnewp: exceeded maximum (%d) input sources\n", GNP_MAX_INPUT_SOURCES);
                    return -1;
                }
                if (load_items_from_file(argv[f], out_cfg->null_delim, arena,
                                         &out_cfg->sources[out_cfg->num_sources]) != 0) {
                    return -1;
                }
                out_cfg->num_sources++;
            }
        } else {
            if (out_cfg->num_sources >= GNP_MAX_INPUT_SOURCES) {
                fprintf(stderr, "gnewp: exceeded maximum (%d) input sources\n", GNP_MAX_INPUT_SOURCES);
                return -1;
            }
            size_t cnt = (size_t)(next_sep - cur);
            RCRE_Slice* items = (RCRE_Slice*)rcre_arena_alloc(arena, (cnt > 0 ? cnt : 1) * sizeof(RCRE_Slice), 8);
            if (!items) return -1;
            for (size_t k = 0; k < cnt; ++k) {
                items[k] = rcre_slice_from_cstr(argv[cur + (int)k]);
            }
            out_cfg->sources[out_cfg->num_sources].items = items;
            out_cfg->sources[out_cfg->num_sources].count = cnt;
            out_cfg->num_sources++;
        }
        cur = next_sep;
    }

    if (out_cfg->pipe_mode && out_cfg->num_sources > 0) {
        fprintf(stderr, "gnewp: warning: --pipe reads from stdin; ignoring ::: / :::: argument sources\n");
    }
    if (out_cfg->retries > 0 && (out_cfg->pipe_mode || out_cfg->worker_mode)) {
        fprintf(stderr,
                "gnewp: warning: --retries is ignored in %s mode (multi-record batches are not replayed)\n",
                out_cfg->worker_mode ? "--worker" : "--pipe");
    }
    if (out_cfg->worker_mode && (out_cfg->resume || out_cfg->resume_failed)) {
        fprintf(stderr,
                "gnewp: warning: --resume with --worker skips at worker-batch granularity; keep -j identical across runs\n");
    }

    /* If neither --pipe nor ::: was provided, read arguments from stdin */
    if (!out_cfg->pipe_mode && out_cfg->num_sources == 0) {
        if (isatty(STDIN_FILENO)) {
            fprintf(stderr, "gnewp: no input ::: arguments or stdin stream provided (try --help)\n");
            return -1;
        }
        if (load_items_from_file("-", out_cfg->null_delim, arena, &out_cfg->sources[0]) != 0) {
            return -1;
        }
        out_cfg->num_sources = 1;
    }

    return 0;
}
