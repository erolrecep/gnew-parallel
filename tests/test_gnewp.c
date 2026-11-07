/**
 * @file test_gnewp.c
 * @brief Comprehensive Unit & End-to-End Verification Suite for GNew Parallel
 */

#include "gnewp.h"
#include "test_framework.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef GNEWP_BIN_PATH
#define GNEWP_BIN_PATH "bin/gnewp"
#endif

static char* run_cmd_capture(const char* cmd, int* out_status) {
    FILE* fp = popen(cmd, "r");
    if (!fp) return nullptr;
    size_t cap = 4096, len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) { pclose(fp); return nullptr; }
    while (true) {
        if (len + 1 >= cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) { free(buf); pclose(fp); return nullptr; }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) break;
    }
    buf[len] = '\0';
    int rc = pclose(fp);
    if (out_status) *out_status = rc;
    return buf;
}

static void test_poisoned_fd_wrapper(void) {
    GNP_Fd r = GNP_FD_INVALID, w = GNP_FD_INVALID;
    ASSERT_FALSE(gnp_fd_valid(r));
    ASSERT_INT_EQ(0, gnp_pipe_open(&r, &w, true, false));
    ASSERT_TRUE(gnp_fd_valid(r));
    ASSERT_TRUE(gnp_fd_valid(w));

    gnp_fd_close(&w);
    ASSERT_FALSE(gnp_fd_valid(w));
    ASSERT_INT_EQ(-1, w.raw);

    /* Double-close must be a guaranteed safe no-op */
    gnp_fd_close(&w);
    gnp_fd_close(&r);
    gnp_fd_close(&r);
    ASSERT_FALSE(gnp_fd_valid(r));
}

static void test_template_modifiers_and_escaping(void) {
    RCRE_Arena* arena = rcre_arena_create(65536);
    ASSERT_NOT_NULL(arena);

    RCRE_Slice args[2] = {
        rcre_slice_from_cstr("/scratch/cohort.v1/patient_09.bam"),
        rcre_slice_from_cstr("chr17:43044295")
    };
    GNP_JobContext ctx = {
        .seq      = 77,
        .slot_id  = 3,
        .gpu_id   = 1,
        .args     = args,
        .num_args = 2
    };

    /* Direct mode (no shell quoting) */
    RCRE_Slice res = gnp_template_expand(
        rcre_slice_from_cstr("seq={#} slot={%} gpu={gpu} base={1/} stem={1/.} dir={1//} noext={1.} region={2}"),
        &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(
        res,
        "seq=77 slot=3 gpu=1 base=patient_09.bam stem=patient_09 dir=/scratch/cohort.v1 noext=/scratch/cohort.v1/patient_09 region=chr17:43044295"));

    /* Non-placeholder braces (awk / JSON) must survive untouched, and safe barewords need no extra quotes */
    RCRE_Slice awk_res = gnp_template_expand(
        rcre_slice_from_cstr("awk '{print $1}' {1/}"), &ctx, true, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(awk_res, "awk '{print $1}' patient_09.bam"));

    /* Adversarial single-quote shell injection defense */
    RCRE_Slice evil_arg = rcre_slice_from_cstr("file'; touch /tmp/pwned; '.txt");
    GNP_JobContext evil_ctx = { .seq = 1, .slot_id = 1, .gpu_id = -1, .args = &evil_arg, .num_args = 1 };
    RCRE_Slice safe_sh = gnp_template_expand(rcre_slice_from_cstr("cat {}"), &evil_ctx, true, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(safe_sh, "cat 'file'\\''" "; touch /tmp/pwned; '\\''.txt'"));

    rcre_arena_destroy(arena);
}

static void test_simd_record_splitter_modes(void) {
    /* 1. FASTQ 4-line atomic record splitting */
    const char* fastq =
        "@READ_1\nACGTACGT\n+\nIIIIIIII\n"   /* 28 bytes */
        "@READ_2\nGGGGCCCC\n+\nJJJJJJJJ\n"   /* 28 bytes (total 56) */
        "@READ_3\nTTTTAAAA\n+\nKKKKKKKK\n";  /* 28 bytes (total 84) */
    size_t len = strlen(fastq);

    /* Target block 40 bytes must NOT slice READ_2 in half -> cuts at 28 or 56! */
    size_t cut_fq = gnp_find_record_cut((const uint8_t*)fastq, len, 30, GNP_SPLIT_FASTQ, rcre_slice_from_cstr("\n"));
    ASSERT_UINT_EQ(56, cut_fq);

    /* 2. FASTA multi-line sequence record splitting on "\n>" */
    const char* fasta =
        ">seq1\nACGT\nTGCA\n"   /* 16 bytes */
        ">seq2\nGGGG\nCCCC\n"   /* 16 bytes (total 32) */
        ">seq3\nTTTT\n";
    size_t cut_fa = gnp_find_record_cut((const uint8_t*)fasta, strlen(fasta), 25, GNP_SPLIT_FASTA, rcre_slice_from_cstr("\n"));
    ASSERT_UINT_EQ(16, cut_fa);
    ASSERT_INT_EQ('>', fasta[cut_fa]);

    /* 3. Multi-byte custom --recend at exact forward scan start (empty head slice regression) */
    const char* custom_rec = "//END//payload";
    size_t cut_mb = gnp_find_record_cut((const uint8_t*)custom_rec, strlen(custom_rec), 2,
                                        GNP_SPLIT_DELIM, rcre_slice_from_cstr("//END//"));
    ASSERT_UINT_EQ(7, cut_mb);
}

static void test_nvml_vram_reservation_ledger(void) {
    RCRE_Arena* arena = rcre_arena_create(65536);
    ASSERT_NOT_NULL(arena);

    /* Simulate 2 GPUs: GPU 0 with 8 GiB, GPU 1 with 16 GiB; job requires 6 GiB */
    setenv("GNEWP_MOCK_GPUS", "2:8192,16384", 1);
    GNP_GpuManager* gm = gnp_gpu_init(0, 6144, arena);
    ASSERT_NOT_NULL(gm);
    ASSERT_UINT_EQ(2, gnp_gpu_count(gm));

    int32_t g1 = gnp_gpu_acquire(gm, 1000);
    int32_t g2 = gnp_gpu_acquire(gm, 1000);
    int32_t g3 = gnp_gpu_acquire(gm, 1000); /* GPU 0 has 2G left (<6G); GPU 1 has 10G left (>=6G)! */
    int32_t g4 = gnp_gpu_acquire(gm, 1000); /* Both GPUs < 6G free -> must block (-1)! */

    ASSERT_INT_EQ(0, g1);
    ASSERT_INT_EQ(1, g2);
    ASSERT_INT_EQ(1, g3);
    ASSERT_INT_EQ(-1, g4);

    gnp_gpu_release(gm, g1, 2000);
    int32_t g5 = gnp_gpu_acquire(gm, 2000);
    ASSERT_INT_EQ(0, g5);

    gnp_gpu_shutdown(gm);
    unsetenv("GNEWP_MOCK_GPUS");
    rcre_arena_destroy(arena);
}

static void test_e2e_keep_order_and_cartesian(void) {
    int status = -1;
    /* Job 1 sleeps slightly while Job 2 runs immediately; -k must still emit 1 before 2 */
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "%s -j 4 -k 'sh -c \"if [ {1} = A ]; then sleep 0.05; fi; echo {1}-{2}\"' ::: A B ::: 1 2",
             GNEWP_BIN_PATH);
    char* out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "A-1\nA-2\nB-1\nB-2\n"));
    free(out);
}

static void test_e2e_simd_pipe_and_large_spill(void) {
    /* 1. Pipe 2,000 FASTQ reads (8,000 lines) across 4 workers with small 4KB blocks */
    const char* fq_path = "/tmp/gnewp_test_reads.fastq";
    FILE* f = fopen(fq_path, "wb");
    ASSERT_NOT_NULL(f);
    for (int i = 0; i < 2000; ++i) {
        fprintf(f, "@SEQ_%04d\nACGTACGTACGTACGTACGTACGTACGTACGT\n+\nIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIII\n", i);
    }
    fclose(f);

    char cmd[512];
    int status = -1;
    snprintf(cmd, sizeof(cmd),
             "%s -j 4 --pipe --fastq --block 4K wc -l < %s | awk '{s+=$1} END {print s}'",
             GNEWP_BIN_PATH, fq_path);
    char* out = run_cmd_capture(cmd, &status);
    unlink(fq_path);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(8000, atoi(out));
    free(out);

    /* 2. Output > 64 KiB (100,000 bytes per job) triggers automatic unlinked spill-file path */
    snprintf(cmd, sizeof(cmd),
             "%s -j 2 -k 'awk -v c={} \"BEGIN { for (i=0; i<100000; i++) printf c }\"' ::: A B",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(200000, (int)strlen(out));
    ASSERT_INT_EQ('A', out[0]);
    ASSERT_INT_EQ('A', out[99999]);
    ASSERT_INT_EQ('B', out[100000]);
    ASSERT_INT_EQ('B', out[199999]);
    free(out);
}

static void test_e2e_joblog_resume_failed_and_profile(void) {
    const char* jl_path   = "/tmp/gnewp_test_resume.log";
    const char* prof_path = "/tmp/gnewp_test_trace.json";
    unlink(jl_path);
    unlink(prof_path);

    /* Run 1: item 2 fails (exit 1), items 1 and 3 succeed */
    char cmd1[512];
    int st1 = 0;
    snprintf(cmd1, sizeof(cmd1),
             "%s -j 2 -k --joblog %s --profile %s 'if [ {} -eq 2 ]; then exit 1; fi; echo ok-{}' ::: 1 2 3",
             GNEWP_BIN_PATH, jl_path, prof_path);
    char* out1 = run_cmd_capture(cmd1, &st1);
    ASSERT_NOT_NULL(out1);
    ASSERT_TRUE(st1 != 0);
    ASSERT_INT_EQ(0, strcmp(out1, "ok-1\nok-3\n"));
    free(out1);

    /* Verify Perfetto JSON trace was exported cleanly */
    FILE* pf = fopen(prof_path, "rb");
    ASSERT_NOT_NULL(pf);
    fseek(pf, 0, SEEK_END);
    ASSERT_TRUE(ftell(pf) > 20);
    fclose(pf);

    /* Run 2: --resume-failed must skip 1 & 3 and ONLY re-execute Seq 2! */
    char cmd2[512];
    int st2 = -1;
    snprintf(cmd2, sizeof(cmd2),
             "%s -j 2 -k --cores=eff --joblog %s --resume-failed echo recovered-{} ::: 1 2 3",
             GNEWP_BIN_PATH, jl_path);
    char* out2 = run_cmd_capture(cmd2, &st2);
    ASSERT_NOT_NULL(out2);
    ASSERT_INT_EQ(0, st2);
    ASSERT_INT_EQ(0, strcmp(out2, "recovered-2\n"));
    free(out2);

    unlink(jl_path);
    unlink(prof_path);
}

static void test_nvml_hold_window_and_overlap(void) {
    RCRE_Arena* arena = rcre_arena_create(65536);
    ASSERT_NOT_NULL(arena);

    /* 1 GPU with 8 GiB VRAM, 4 GiB per job, with realistic 1.5s NVML accounting lag enabled */
    setenv("GNEWP_MOCK_GPUS", "1:8192", 1);
    setenv("GNEWP_MOCK_NVML_LAG", "1", 1);

    GNP_GpuManager* gm = gnp_gpu_init(0, 4096, arena);
    ASSERT_NOT_NULL(gm);

    const uint64_t MS = 1000000ULL;
    /* Launch 2 jobs at t=100ms -> saturates 8 GiB until t=1600ms */
    int32_t g1 = gnp_gpu_acquire(gm, 100 * MS);
    int32_t g2 = gnp_gpu_acquire(gm, 100 * MS);
    ASSERT_INT_EQ(0, g1);
    ASSERT_INT_EQ(0, g2);
    ASSERT_INT_EQ(-1, gnp_gpu_acquire(gm, 100 * MS));

    /* Early release at t=200ms (< 1.5s) MUST NOT release the hold before t=1600ms */
    gnp_gpu_release(gm, g1, 200 * MS);
    ASSERT_INT_EQ(-1, gnp_gpu_acquire(gm, 300 * MS));
    ASSERT_INT_EQ(-1, gnp_gpu_acquire(gm, 1500 * MS));

    /* At t=1650ms (> 1.5s after 100ms), holds from t=100ms expire cleanly */
    int32_t g3 = gnp_gpu_acquire(gm, 1650 * MS);
    int32_t g4 = gnp_gpu_acquire(gm, 1650 * MS);
    ASSERT_INT_EQ(0, g3);
    ASSERT_INT_EQ(0, g4);

    /* Twin race: older job g2 (from t=100ms) finishes at t=1700ms; must NOT clobber g3/g4 holds! */
    gnp_gpu_release(gm, g2, 1700 * MS);
    ASSERT_INT_EQ(-1, gnp_gpu_acquire(gm, 1750 * MS));

    gnp_gpu_shutdown(gm);
    unsetenv("GNEWP_MOCK_NVML_LAG");
    unsetenv("GNEWP_MOCK_GPUS");
    rcre_arena_destroy(arena);
}

static void test_e2e_worker_early_exit_detection(void) {
    const char* in_path = "/tmp/gnewp_worker_items.txt";
    FILE* f = fopen(in_path, "wb");
    ASSERT_NOT_NULL(f);
    for (int i = 1; i <= 20; ++i) {
        fprintf(f, "%d\n", i);
    }
    fclose(f);

    char cmd[1024];
    int status = -1;

    /* 1. Legitimate worker that drains stdin to EOF succeeds and processes all 20 items */
    snprintf(cmd, sizeof(cmd),
             "%s -j 4 --worker 'python3 -c \"import sys\nfor x in sys.stdin:\n    print(int(x.strip())*2)\"' :::: %s | wc -l",
             GNEWP_BIN_PATH, in_path);
    char* out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(20, atoi(out));
    free(out);

    /* 2. Buggy 1-line Python worker (BufferedReader slurps <8KiB + sleeps + exits 0) MUST fail! */
    snprintf(cmd, sizeof(cmd),
             "%s -j 4 --worker 'python3 -c \"import sys, time; sys.stdin.readline(); time.sleep(0.05)\"' :::: %s 2>/dev/null",
             GNEWP_BIN_PATH, in_path);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(status != 0);
    free(out);

    /* 3. Worker that never reads stdin at all (/usr/bin/true) MUST fail even with 1 item per worker! */
    snprintf(cmd, sizeof(cmd),
             "%s -j 4 --worker true ::: a b c d 2>/dev/null",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(status != 0);
    free(out);

    unlink(in_path);
}

static void test_e2e_wide_colsep_24_columns(void) {
    const char* tsv_path = "/tmp/gnewp_wide24.tsv";
    FILE* f = fopen(tsv_path, "wb");
    ASSERT_NOT_NULL(f);
    for (int c = 1; c <= 24; ++c) {
        fprintf(f, "%scol%d", (c > 1) ? "\t" : "", c);
    }
    fprintf(f, "\n");
    fclose(f);

    char cmd[1024];
    int status = -1;
    /* Also exercises --retries with >16 saved_args columns */
    const char* flag_marker = "/tmp/gnewp_wide_retry.once";
    unlink(flag_marker);
    snprintf(cmd, sizeof(cmd),
             "%s --retries 1 --colsep '\\t' "
             "'if [ ! -f %s ]; then touch %s; exit 1; fi; echo {1}:{16}:{17}:{24}' :::: %s",
             GNEWP_BIN_PATH, flag_marker, flag_marker, tsv_path);
    char* out = run_cmd_capture(cmd, &status);
    unlink(tsv_path);
    unlink(flag_marker);

    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "col1:col16:col17:col24\n"));
    free(out);
}

static void test_e2e_halt_exit_code_and_brace_rules(void) {
    char cmd[1024];
    int status = 0;

    /* 1. --halt now,fail=1 propagates the failing job's exact exit code (5) */
    snprintf(cmd, sizeof(cmd),
             "%s --halt now,fail=1 'exit {}' ::: 5 2>/dev/null",
             GNEWP_BIN_PATH);
    char* out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_INT_EQ(5, WEXITSTATUS(status));
    free(out);

    /* 2. Without --halt, exit status is the count of failed jobs (2) */
    snprintf(cmd, sizeof(cmd),
             "%s 'exit {}' ::: 5 0 7 2>/dev/null",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_INT_EQ(2, WEXITSTATUS(status));
    free(out);

    /* 3. Literal awk braces '{print $1}' must still auto-append input file arguments */
    const char* f1 = "/tmp/gnewp_awk_1.txt";
    const char* f2 = "/tmp/gnewp_awk_2.txt";
    FILE* fp1 = fopen(f1, "wb"); ASSERT_NOT_NULL(fp1); fprintf(fp1, "alpha beta\n"); fclose(fp1);
    FILE* fp2 = fopen(f2, "wb"); ASSERT_NOT_NULL(fp2); fprintf(fp2, "gamma delta\n"); fclose(fp2);

    snprintf(cmd, sizeof(cmd),
             "%s -j 2 -k \"awk '{print \\$1}'\" ::: %s %s",
             GNEWP_BIN_PATH, f1, f2);
    out = run_cmd_capture(cmd, &status);
    unlink(f1);
    unlink(f2);

    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "alpha\ngamma\n"));
    free(out);

    /* 4. Multi-token argv with semicolons/quotes inside a single argument (python3 -c '...' {}) */
    snprintf(cmd, sizeof(cmd),
             "%s -k python3 -c 'import sys; print(int(sys.argv[1]) * 3)' {} ::: 4 7",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "12\n21\n"));
    free(out);
}

static void test_cli_quoted_multiword_and_strict_halt(void) {
    RCRE_Arena* arena = rcre_arena_create(1024 * 1024);
    ASSERT_NOT_NULL(arena);

    /* 1. Unit: gnp_cli_parse preserves full slices on single-quoted multi-word templates */
    GNP_Config cfg = {0};
    bool help_ver = false;
    const char* av1[] = {"gnewp", "-u", "echo ITEM:hello {}", ":::", "x1"};
    ASSERT_INT_EQ(0, gnp_cli_parse(5, av1, arena, &cfg, &help_ver));
    ASSERT_INT_EQ(3, (int)cfg.num_cmd_tokens);
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[0], "echo"));
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[1], "ITEM:hello"));
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[2], "{}"));

    const char* av2[] = {"gnewp", "-u", "./byteprobe  A:B\tA.B  -c  col  {}", ":::", "X1"};
    ASSERT_INT_EQ(0, gnp_cli_parse(5, av2, arena, &cfg, &help_ver));
    ASSERT_INT_EQ(6, (int)cfg.num_cmd_tokens);
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[0], "./byteprobe"));
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[1], "A:B"));
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[2], "A.B"));
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[3], "-c"));
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[4], "col"));
    ASSERT_TRUE(rcre_slice_eq_cstr(cfg.cmd_tokens[5], "{}"));

    /* 2. Unit: strict --halt validation rejects bare/unknown/unimplemented forms */
    const char* bad_halts[] = {"now", "soon", "now,fail", "now,success=1", "now,fail=20%", "bogus"};
    for (size_t k = 0; k < sizeof(bad_halts) / sizeof(bad_halts[0]); ++k) {
        const char* av_bad[] = {"gnewp", "--halt", bad_halts[k], "echo", ":::", "a"};
        ASSERT_TRUE(gnp_cli_parse(6, av_bad, arena, &cfg, &help_ver) != 0);
    }
    const char* av_ok_now[] = {"gnewp", "--halt", "now,fail=1", "echo", ":::", "a"};
    ASSERT_INT_EQ(0, gnp_cli_parse(6, av_ok_now, arena, &cfg, &help_ver));
    ASSERT_INT_EQ((int)GNP_HALT_NOW_FAIL, (int)cfg.halt_policy);

    const char* av_ok_soon[] = {"gnewp", "--halt=soon,fail=1", "echo", ":::", "a"};
    ASSERT_INT_EQ(0, gnp_cli_parse(5, av_ok_soon, arena, &cfg, &help_ver));
    ASSERT_INT_EQ((int)GNP_HALT_SOON_FAIL, (int)cfg.halt_policy);

    rcre_arena_destroy(arena);

    /* 3. E2E byteprobe: exact argv verification for quoted multi-word templates */
    const char* probe_py = "/tmp/gnewp_argv_probe.py";
    FILE* fp = fopen(probe_py, "wb");
    ASSERT_NOT_NULL(fp);
    fprintf(fp, "#!/usr/bin/env python3\nimport sys\nprint('|'.join(sys.argv[1:]))\n");
    fclose(fp);
    chmod(probe_py, 0755);

    char cmd[1024];
    int status = 0;
    snprintf(cmd, sizeof(cmd), "%s -u '%s A:B A.B -c col {}' ::: X1", GNEWP_BIN_PATH, probe_py);
    char* out = run_cmd_capture(cmd, &status);
    unlink(probe_py);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "A:B|A.B|-c|col|X1\n"));
    free(out);

    /* 4. E2E & --dry-run repros: ITEM:hello, URL:https://x.io/p, grep -c, empty file, # comment, ! negation, and exit 255 on --halt now */
    snprintf(cmd, sizeof(cmd), "%s -u 'echo ITEM:hello' ::: x1", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "ITEM:hello x1\n"));
    free(out);

    snprintf(cmd, sizeof(cmd), "%s --dry-run -u 'echo URL:https://x.io/p' ::: y", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "echo URL:https://x.io/p y\n"));
    free(out);

    const char* gf = "/tmp/gnewp_grep_f.txt";
    fp = fopen(gf, "wb"); ASSERT_NOT_NULL(fp); fprintf(fp, "x\no\nx\n"); fclose(fp);
    snprintf(cmd, sizeof(cmd), "%s -u 'grep -c x' ::: %s", GNEWP_BIN_PATH, gf);
    out = run_cmd_capture(cmd, &status);
    unlink(gf);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "2\n"));
    free(out);

    const char* ef = "/tmp/gnewp_empty_f.txt";
    fp = fopen(ef, "wb"); ASSERT_NOT_NULL(fp); fclose(fp);
    snprintf(cmd, sizeof(cmd), "%s -u 'echo {}' ::: %s", GNEWP_BIN_PATH, ef);
    out = run_cmd_capture(cmd, &status);
    unlink(ef);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    char expected_ef[128];
    snprintf(expected_ef, sizeof(expected_ef), "%s\n", ef);
    ASSERT_INT_EQ(0, strcmp(out, expected_ef));
    free(out);

    snprintf(cmd, sizeof(cmd), "%s -u 'echo {} # trailing shell comment' ::: ok", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_INT_EQ(0, strcmp(out, "ok\n"));
    free(out);

    snprintf(cmd, sizeof(cmd), "%s -u '! /usr/bin/false' ::: ok", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    free(out);

    snprintf(cmd, sizeof(cmd), "%s --halt now echo ::: a 2>/dev/null", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_INT_EQ(255, WEXITSTATUS(status));
    free(out);
}

int main(void) {
    rcre_hal_init();
    test_suite_begin("GNew Parallel (gnewp) — C23 + RCRE Core & Integration Suite");
    TEST_RUN(test_poisoned_fd_wrapper);
    TEST_RUN(test_template_modifiers_and_escaping);
    TEST_RUN(test_simd_record_splitter_modes);
    TEST_RUN(test_nvml_vram_reservation_ledger);
    TEST_RUN(test_nvml_hold_window_and_overlap);
    TEST_RUN(test_e2e_keep_order_and_cartesian);
    TEST_RUN(test_e2e_simd_pipe_and_large_spill);
    TEST_RUN(test_e2e_joblog_resume_failed_and_profile);
    TEST_RUN(test_e2e_worker_early_exit_detection);
    TEST_RUN(test_e2e_wide_colsep_24_columns);
    TEST_RUN(test_e2e_halt_exit_code_and_brace_rules);
    TEST_RUN(test_cli_quoted_multiword_and_strict_halt);
    return test_suite_report();
}
