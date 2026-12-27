/**
 * @file test_gnewp_extra.c
 * @brief Extended edge-case verification suite for GNew Parallel (v0.2.x)
 *
 * Covers the areas the core suite (test_gnewp.c) does not:
 *   1  template expansion corner cases (dotfiles, out-of-range, literals, quoting)
 *   2  shell-detection rule matrix (single source of truth in template.c)
 *   3  quoted multi-word splitter (v0.2.1 critical fix) — dry-run + byte-exact argv
 *   4  strict --halt grammar matrix + exit-status semantics (incl. GNU 101 cap)
 *   5  --worker handshake edges (count-drain, early exit, never-drain, warnings)
 *   6  --colsep edges (no sep, multi-char sep, 100 cols, trailing sep)
 *   7  --joblog edges (plain --resume, signals, bad path, tab-in-command roundtrip)
 *   8  --pipe edges (oversized records, multi-byte recend, CRLF files, NUL items)
 *   9  CLI error matrix + `--` separator + no-input no-op
 *   10 -k ordered parking (staggered, failure, spill)
 *   11 SIGTERM shutdown (job killed, no orphan wrapper)
 *   12 GPU mock round-robin / limit / VRAM gating
 */

#include "gnewp.h"
#include "test_framework.h"
#include "runutil.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* helper: does file contain substring */
static int file_contains(const char* path, const char* needle) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return 0;
    size_t cap = 4096, len = 0;
    char* b = (char*)malloc(cap);
    if (!b) { fclose(fp); return 0; }
    for (;;) {
        if (len + 1 >= cap) { cap *= 2; char* nb = (char*)realloc(b, cap); if (!nb) break; b = nb; }
        size_t n = fread(b + len, 1, cap - len, fp);
        len += n;
        if (n == 0) break;
    }
    fclose(fp);
    b[len] = '\0';   /* strstr needs NUL termination */
    int found = (len > 0 && (strstr(b, needle) != NULL));
    free(b);
    return found;
}

/* ========================================================================= */
/* 1. Template expansion corner cases (unit)                                 */
/* ========================================================================= */

static void test_template_expansion_matrix(void) {
    RCRE_Arena* arena = rcre_arena_create(65536);
    ASSERT_NOT_NULL(arena);

    RCRE_Slice args[3] = {
        rcre_slice_from_cstr(".bashrc"),
        rcre_slice_from_cstr("archive.tar.gz"),
        rcre_slice_from_cstr("dir/sub/file.txt")
    };
    GNP_JobContext ctx = { .seq = 7, .slot_id = 3, .gpu_id = 1, .args = args, .num_args = 3 };

    /* Dotfile: {.} and {/.} share GNU extension stripping; {/} keeps name; {//} is '.' */
    RCRE_Slice r;
    r = gnp_template_expand(rcre_slice_from_cstr("{1.}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, ""));
    r = gnp_template_expand(rcre_slice_from_cstr("{1/}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, ".bashrc"));
    r = gnp_template_expand(rcre_slice_from_cstr("{1/.}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, ""));
    r = gnp_template_expand(rcre_slice_from_cstr("{1//}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "."));

    RCRE_Slice nested_dot[2] = {
        rcre_slice_from_cstr("dir/.bashrc"),
        rcre_slice_from_cstr("dir.v1/noext")
    };
    GNP_JobContext nd_ctx = { .seq = 1, .slot_id = 1, .gpu_id = -1, .args = nested_dot, .num_args = 2 };
    r = gnp_template_expand(rcre_slice_from_cstr("{1.}|{1/.}|{2.}|{2/.}"), &nd_ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "dir/||dir.v1/noext|noext"));

    /* Multi-extension stem keeps everything but the last ext */
    r = gnp_template_expand(rcre_slice_from_cstr("{2.}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "archive.tar"));

    /* Basename of nested path + stem */
    r = gnp_template_expand(rcre_slice_from_cstr("{3/}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "file.txt"));
    r = gnp_template_expand(rcre_slice_from_cstr("{3/.}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "file"));

    /* Out-of-range positional expands to empty */
    r = gnp_template_expand(rcre_slice_from_cstr("[{9}]"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "[]"));

    /* Unnumbered {} joins multiple args with a single space */
    r = gnp_template_expand(rcre_slice_from_cstr("join={}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "join=.bashrc archive.tar.gz dir/sub/file.txt"));

    /* Special tokens */
    r = gnp_template_expand(rcre_slice_from_cstr("{#}/{%}/{gpu}"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "7/3/1"));

    /* Unrecognized brace content is preserved verbatim (JSON-style) */
    r = gnp_template_expand(rcre_slice_from_cstr("x {\"k\": 1} y"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "x {\"k\": 1} y"));

    /* Unclosed brace copies the remainder verbatim */
    r = gnp_template_expand(rcre_slice_from_cstr("x {oops"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "x {oops"));

    /* Lone close brace is literal */
    r = gnp_template_expand(rcre_slice_from_cstr("x}y"), &ctx, false, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "x}y"));

    /* Shell-escape path: safe barewords pass through unquoted */
    GNP_JobContext qctx = { .seq = 1, .slot_id = 1, .gpu_id = -1, .args = args, .num_args = 3 };
    r = gnp_template_expand(rcre_slice_from_cstr("cp {1} {2} {3}"), &qctx, true, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "cp .bashrc archive.tar.gz dir/sub/file.txt"));

    /* Unsafe arg (spaces + injection payload) is single-quoted for the shell */
    RCRE_Slice evil = rcre_slice_from_cstr("a b; rm -rf /");
    GNP_JobContext ectx = { .seq = 1, .slot_id = 1, .gpu_id = -1, .args = &evil, .num_args = 1 };
    r = gnp_template_expand(rcre_slice_from_cstr("ls {}"), &ectx, true, arena);
    ASSERT_TRUE(rcre_slice_eq_cstr(r, "ls 'a b; rm -rf /'"));

    rcre_arena_destroy(arena);
}

/* ========================================================================= */
/* 2. Shell-detection rule matrix (single source of truth)                   */
/* ========================================================================= */

static void test_shell_detection_matrix(void) {
    /* Raw-string entry point */
    ASSERT_FALSE(gnp_template_needs_shell(rcre_slice_from_cstr("echo hi there")));
    ASSERT_FALSE(gnp_template_needs_shell(rcre_slice_from_cstr("ls -la")));
    /* '#' after whitespace is a POSIX comment -> needs shell */
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("cmd #notcomment")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("read x")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("cd /tmp")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("if")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("!")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("A=1 cmd")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("cmd # comment")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("# leading comment")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("a|b")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("awk '{print $1}'")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("x > f")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("x \"q\"")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("x 'q'")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("x *glob")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("x;")));
    ASSERT_TRUE(gnp_template_needs_shell(rcre_slice_from_cstr("x & y")));

    /* Token-array entry point (real argv from the user's shell) */
    RCRE_Slice t1[2] = { rcre_slice_from_cstr("ls"), rcre_slice_from_cstr("-la") };
    ASSERT_FALSE(gnp_tokens_need_shell(t1, 2));
    RCRE_Slice t2[2] = { rcre_slice_from_cstr("read"), rcre_slice_from_cstr("x") };
    ASSERT_TRUE(gnp_tokens_need_shell(t2, 2));
    RCRE_Slice t3[3] = { rcre_slice_from_cstr("a"), rcre_slice_from_cstr("|"), rcre_slice_from_cstr("b") };
    ASSERT_TRUE(gnp_tokens_need_shell(t3, 3));
    RCRE_Slice t4[3] = { rcre_slice_from_cstr("a"), rcre_slice_from_cstr(">"), rcre_slice_from_cstr("f") };
    ASSERT_TRUE(gnp_tokens_need_shell(t4, 3));
    RCRE_Slice t5[2] = { rcre_slice_from_cstr("a"), rcre_slice_from_cstr("2>f") };
    ASSERT_TRUE(gnp_tokens_need_shell(t5, 2));
    RCRE_Slice t6[3] = { rcre_slice_from_cstr("a"), rcre_slice_from_cstr("&&"), rcre_slice_from_cstr("b") };
    ASSERT_TRUE(gnp_tokens_need_shell(t6, 3));
    RCRE_Slice t7[2] = { rcre_slice_from_cstr("a"), rcre_slice_from_cstr("b;") };
    ASSERT_TRUE(gnp_tokens_need_shell(t7, 2));
    RCRE_Slice t8[2] = { rcre_slice_from_cstr("OMP_NUM_THREADS=8"), rcre_slice_from_cstr("cmd") };
    ASSERT_TRUE(gnp_tokens_need_shell(t8, 2));

    /* Degenerate: single token delegates to the raw-string rule */
    RCRE_Slice ls_only = rcre_slice_from_cstr("ls");
    ASSERT_FALSE(gnp_tokens_need_shell(&ls_only, 1));
    RCRE_Slice read_only = rcre_slice_from_cstr("read");
    ASSERT_TRUE(gnp_tokens_need_shell(&read_only, 1));
    ASSERT_FALSE(gnp_tokens_need_shell(nullptr, 0));
}

/* ========================================================================= */
/* 3. Quoted multi-word splitter (v0.2.1 critical fix)                       */
/* ========================================================================= */

static void test_quoted_splitter_matrix(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;

    /* dry-run: 4-word template + auto-appended arg */
    snprintf(cmd, sizeof(cmd), "%s --dry-run -u 'echo A B C {}' ::: x", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("echo A B C x\n", out);
    free(out);

    /* dry-run: colon / dot / URL tokens must stay intact */
    snprintf(cmd, sizeof(cmd), "%s --dry-run -u 'echo a.b c:d -e {}' ::: y", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("echo a.b c:d -e y\n", out);
    free(out);

    snprintf(cmd, sizeof(cmd), "%s --dry-run -u 'curl URL:https://x.io/p {}' ::: q", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("curl URL:https://x.io/p q\n", out);
    free(out);

    /* REAL run: byte-exact argv delivery through the splitter */
    const char* marker = "/tmp/gnewp_qsplit_argv.txt";
    const char* script = "/tmp/gnewp_qsplit_probe.sh";
    unlink(marker);
    FILE* sp = fopen(script, "wb");
    ASSERT_NOT_NULL(sp);
    fprintf(sp, "#!/bin/sh\nfor a in \"$@\"; do printf '%%s\\n' \"$a\"; done\n");
    fclose(sp);
    (void)chmod(script, 0755);

    snprintf(cmd, sizeof(cmd), "%s -u '%s A:B A.B -c col {}' ::: X1 > %s",
             GNEWP_BIN_PATH, script, marker);
    out = run_cmd_capture(cmd, &status);
    free(out);
    ASSERT_INT_EQ(0, run_status_code(status));

    FILE* mf = fopen(marker, "rb");
    ASSERT_NOT_NULL(mf);
    char mbuf[256] = {0};
    size_t mn = fread(mbuf, 1, sizeof(mbuf) - 1, mf);
    (void)mn;
    fclose(mf);
    unlink(marker);
    unlink(script);
    ASSERT_STR_EQ("A:B\nA.B\n-c\ncol\nX1\n", mbuf);

    /* :::<file> -> the path is a LITERAL item, not read (GNU parity, both v0.2.x) */
    const char* emptyf = "/tmp/gnewp_empty_src.txt";
    (void)write_tmp_file(emptyf, "");
    snprintf(cmd, sizeof(cmd), "%s -u 'echo I:{}' ::: %s", GNEWP_BIN_PATH, emptyf);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("I:/tmp/gnewp_empty_src.txt\n", out);
    free(out);

    /* :::<non-empty-file> -> literal item, NOT file contents (GNU parity) */
    const char* srcf = "/tmp/gnewp_lit_src.txt";
    (void)write_tmp_file(srcf, "L1\nL2\n");
    snprintf(cmd, sizeof(cmd), "%s --dry-run -u 'echo I:{}' ::: %s", GNEWP_BIN_PATH, srcf);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("echo I:/tmp/gnewp_lit_src.txt\n", out);
    free(out);
    unlink(srcf);
    unlink(emptyf);

    /* Quoted path that IS an executable regular file must NOT be re-split */
    const char* exe = "/tmp/gnewp_qexec.sh";
    FILE* ep = fopen(exe, "wb");
    ASSERT_NOT_NULL(ep);
    fprintf(ep, "#!/bin/sh\necho got:$1 $2\n");
    fclose(ep);
    (void)chmod(exe, 0755);
    snprintf(cmd, sizeof(cmd), "%s -u '%s good' ::: a", GNEWP_BIN_PATH, exe);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("got:good a\n", out);
    free(out);
    unlink(exe);
}

/* ========================================================================= */
/* 4. Strict --halt grammar & exit-status semantics                          */
/* ========================================================================= */

static void test_halt_matrix(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;

    /* Valid values (dry-run keeps this cheap): all accepted, exit 0 */
    const char* valid[] = { "never", "0", "1", "soon,fail=1", "2", "now,fail=1", NULL };
    for (int i = 0; valid[i]; ++i) {
        snprintf(cmd, sizeof(cmd), "%s --halt %s --dry-run true ::: x", GNEWP_BIN_PATH, valid[i]);
        out = run_cmd_capture(cmd, &status);
        free(out);
        ASSERT_INT_EQ(0, run_status_code(status));
    }
    /* --halt=<value> equals form */
    snprintf(cmd, sizeof(cmd), "%s --halt=never --dry-run true ::: x", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    free(out);
    ASSERT_INT_EQ(0, run_status_code(status));

    /* Invalid values: rejected with exit 255 + diagnostic */
    const char* invalid[] = { "now", "soon", "now,fail=3", "bogus", "now,success", NULL };
    for (int i = 0; invalid[i]; ++i) {
        snprintf(cmd, sizeof(cmd),
                 "%s --halt %s true ::: x 2>&1 | grep -c 'invalid --halt'",
                 GNEWP_BIN_PATH, invalid[i]);
        out = run_cmd_capture(cmd, &status);
        ASSERT_NOT_NULL(out);
        ASSERT_STR_EQ("1\n", out);
        free(out);
        snprintf(cmd, sizeof(cmd), "%s --halt %s true ::: x >/dev/null 2>&1; echo $?",
                 GNEWP_BIN_PATH, invalid[i]);
        out = run_cmd_capture(cmd, &status);
        ASSERT_NOT_NULL(out);
        ASSERT_STR_EQ("255\n", out);
        free(out);
    }

    /* now,fail=1: the failing job's own status propagates */
    snprintf(cmd, sizeof(cmd), "%s -j 1 --halt now,fail=1 sh -c 'exit 9' ::: 1 >/dev/null 2>&1; echo rc=$?",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=9\n", out);
    free(out);

    /* One command, two branches: job 1 fails(9) fast, job 2 is the slow victim */
    const char* duo = "/tmp/gnewp_halt_duo.sh";
    const char* mstart = "/tmp/gnewp_halt_start.txt";
    const char* mend   = "/tmp/gnewp_halt_end.txt";
    unlink(mstart); unlink(mend);
    FILE* hp = fopen(duo, "wb");
    ASSERT_NOT_NULL(hp);
    fprintf(hp,
            "#!/bin/sh\n"
            "case \"$1\" in\n"
            "1) cnt=0; while [ ! -f %s ] && [ $cnt -lt 100 ]; do cnt=$((cnt+1)); sleep 0.01; done; exit 9;;\n"
            "2) echo s > %s; sleep 0.5; echo e > %s;;\n"
            "esac\n",
            mstart, mstart, mend);
    fclose(hp);
    (void)chmod(duo, 0755);

    /* now: the active slow job is SIGTERM'd ("s" written, "e" never) */
    unlink(mstart); unlink(mend);
    snprintf(cmd, sizeof(cmd),
             "%s -j 2 --halt now,fail=1 '%s {}' ::: 1 2 >/dev/null 2>&1",
             GNEWP_BIN_PATH, duo);
    out = run_cmd_capture(cmd, &status);
    free(out);
    ASSERT_TRUE(file_contains(mstart, "s"));
    ASSERT_FALSE(file_contains(mend, "e"));

    /* soon: dispatch stops, but the active slow job finishes ("e" written) */
    unlink(mstart); unlink(mend);
    snprintf(cmd, sizeof(cmd),
             "%s -j 2 --halt soon,fail=1 '%s {}' ::: 1 2 >/dev/null 2>&1; echo rc=$?",
             GNEWP_BIN_PATH, duo);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=9\n", out);
    free(out);
    ASSERT_TRUE(file_contains(mend, "e"));   /* slow job was allowed to finish */
    unlink(duo); unlink(mstart); unlink(mend);

    /* Exit-status semantics (GNU parity, verified against parallel 20261022):
       no --halt -> count of failed jobs, capped at 101; --halt -> job status */
    snprintf(cmd, sizeof(cmd), "%s 'exit {}' ::: 5 0 7 >/dev/null 2>&1; echo rc=$?", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=2\n", out);   /* two failures -> exit 2 (GNU: 2) */
    free(out);

    snprintf(cmd, sizeof(cmd), "%s 'exit {}' ::: 5 0 0 >/dev/null 2>&1; echo rc=$?", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=1\n", out);
    free(out);

    /* -j 1: deterministic order -> first failure (5) halts, rc = its status */
    snprintf(cmd, sizeof(cmd), "%s -j 1 --halt soon,fail=1 'exit {}' ::: 5 0 7 >/dev/null 2>&1; echo rc=$?",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=5\n", out);   /* the failing job's own status */
    free(out);

    /* GNU 101 cap on failure count without --halt */
    const char* s120 = "/tmp/gnewp_s120.txt";
    char b120[1024] = {0};
    for (int i = 0; i < 120; ++i) (void)snprintf(b120 + strlen(b120), sizeof(b120) - strlen(b120), "n%d\n", i);
    (void)write_tmp_file(s120, b120);
    snprintf(cmd, sizeof(cmd), "%s 'exit 7' :::: %s >/dev/null 2>&1; echo rc=$?", GNEWP_BIN_PATH, s120);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=101\n", out);
    free(out);
    unlink(s120);
}

/* ========================================================================= */
/* 5. --worker handshake edges                                               */
/* ========================================================================= */

static void test_worker_edges(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;

    const char* list10 = "/tmp/gnewp_we_10.txt";
    char buf[512] = {0};
    for (int i = 1; i <= 10; ++i) (void)snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "%d\n", i);
    ASSERT_INT_EQ(0, write_tmp_file(list10, buf));

    /* Count-drain worker: reads to EOF, reports count */
    const char* py = "/tmp/gnewp_we_py.py";
    FILE* wp = fopen(py, "wb");
    ASSERT_NOT_NULL(wp);
    fprintf(wp, "#!/usr/bin/env python3\nimport sys\nn = sum(1 for _ in sys.stdin)\nprint(f'worker-done {n}')\n");
    fclose(wp);
    (void)chmod(py, 0755);

    snprintf(cmd, sizeof(cmd), "%s -j 2 --worker '%s' :::: %s 2>/dev/null | "
             "awk '/worker-done/ {for(i=1;i<=NF;i++) if ($i ~ /^[0-9]+$/) n+=$i} END {print n+0}'",
             GNEWP_BIN_PATH, py, list10);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("10\n", out);   /* all 10 lines consumed exactly once across both workers */
    free(out);

    /* Worker exits(3) after the first line -> slot fails with status 3, loud message
       (single worker: deterministic rc=3 and exactly one consumed line) */
    const char* py3 = "/tmp/gnewp_we_py3.py";
    wp = fopen(py3, "wb");
    ASSERT_NOT_NULL(wp);
    fprintf(wp, "#!/usr/bin/env python3\nimport sys\nline = sys.stdin.readline()\nif line.strip(): print(f'got {line.strip()}')\nsys.exit(3)\n");
    fclose(wp);
    (void)chmod(py3, 0755);

    snprintf(cmd, sizeof(cmd), "%s -j 1 --worker '%s' :::: %s 2>&1; echo rc=$?",
             GNEWP_BIN_PATH, py3, list10);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "exited before draining stdin") != NULL);
    ASSERT_TRUE(strstr(out, "got ") != NULL);
    ASSERT_TRUE(strstr(out, "rc=1") != NULL);   /* contract violation -> 1 failed job -> exit 1 */
    free(out);

    /* Worker that never reads (sleeps, exits 0) -> must FAIL, not silently succeed */
    const char* pysleep = "/tmp/gnewp_we_pysleep.py";
    wp = fopen(pysleep, "wb");
    ASSERT_NOT_NULL(wp);
    fprintf(wp, "#!/usr/bin/env python3\nimport sys, time\ntime.sleep(1)\nsys.exit(0)\n");
    fclose(wp);
    (void)chmod(pysleep, 0755);
    snprintf(cmd, sizeof(cmd), "%s -j 1 --worker '%s' :::: %s 2>&1; echo rc=$?",
             GNEWP_BIN_PATH, pysleep, list10);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "exited before draining stdin") != NULL);
    ASSERT_TRUE(strstr(out, "still unread in kernel buffer") != NULL);   /* D-4 wording */
    ASSERT_TRUE(strstr(out, "rc=1") != NULL);
    free(out);

    /* Contract warnings (v0.2.1): --retries / --resume are no-ops with --worker */
    snprintf(cmd, sizeof(cmd), "%s --worker --retries 2 '%s' :::: %s 2>&1 | grep -c -- '--retries is ignored'",
             GNEWP_BIN_PATH, py, list10);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("1\n", out);
    free(out);

    snprintf(cmd, sizeof(cmd), "%s --worker --resume '%s' :::: %s 2>&1 | grep -c -- '--resume with --worker'",
             GNEWP_BIN_PATH, py, list10);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("1\n", out);
    free(out);

    unlink(py); unlink(py3); unlink(pysleep); unlink(list10);
}

/* ========================================================================= */
/* 6. --colsep edges                                                         */
/* ========================================================================= */

static void test_colsep_edges(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;
    const char* tab = "'\\t'";   /* quoted two-char '\t' reaches gnewp verbatim (shell-safe) */

    /* No separator char present -> single column = whole line */
    const char* f1 = "/tmp/gnewp_cs_1.tsv";
    (void)write_tmp_file(f1, "a|b|c\np|q|z\n");
    snprintf(cmd, sizeof(cmd), "%s --colsep %s -k 'echo [{1}]' :::: %s", GNEWP_BIN_PATH, tab, f1);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("[a|b|c]\n[p|q|z]\n", out);
    free(out);

    /* Pipe separator */
    snprintf(cmd, sizeof(cmd), "%s --colsep '|' -k 'echo [{1}][{2}][{3}]' :::: %s", GNEWP_BIN_PATH, f1);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("[a][b][c]\n[p][q][z]\n", out);
    free(out);

    /* Multi-character separator */
    const char* f2 = "/tmp/gnewp_cs_2.tsv";
    (void)write_tmp_file(f2, "k1::v1::w1\nk2::v2::w2\n");
    snprintf(cmd, sizeof(cmd), "%s --colsep '::' -u 'echo {2}' :::: %s", GNEWP_BIN_PATH, f2);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("v1\nv2\n", out);
    free(out);

    /* 100 columns; check first, 99th, 100th */
    const char* f3 = "/tmp/gnewp_cs_3.tsv";
    char wide[1024] = {0};
    for (int i = 1; i <= 100; ++i) {
        (void)snprintf(wide + strlen(wide), sizeof(wide) - strlen(wide), "%scol%d", i > 1 ? "\t" : "", i);
    }
    (void)strcat(wide, "\n");
    (void)write_tmp_file(f3, wide);
    snprintf(cmd, sizeof(cmd), "%s --colsep %s -u 'echo {1}/{99}/{100}' :::: %s", GNEWP_BIN_PATH, tab, f3);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("col1/col99/col100\n", out);
    free(out);

    /* Trailing separator -> final empty column is preserved */
    const char* f4 = "/tmp/gnewp_cs_4.tsv";
    (void)write_tmp_file(f4, "a\tb\t\n");
    snprintf(cmd, sizeof(cmd), "%s --colsep %s -u 'echo [{1}][{2}][{3}]' :::: %s", GNEWP_BIN_PATH, tab, f4);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("[a][b][]\n", out);
    free(out);

    /* dry-run display with colsep */
    snprintf(cmd, sizeof(cmd), "%s --colsep '|' --dry-run -u 'echo {3}' :::: %s", GNEWP_BIN_PATH, f1);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("echo c\necho z\n", out);
    free(out);

    unlink(f1); unlink(f2); unlink(f3); unlink(f4);
}

/* ========================================================================= */
/* 7. --joblog edges                                                         */
/* ========================================================================= */

static void test_joblog_edges(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;
    const char* jl = "/tmp/gnewp_jl_edge.log";
    const char* ex7 = "/tmp/gnewp_ex7.sh";
    FILE* ep = fopen(ex7, "wb");
    ASSERT_NOT_NULL(ep);
    fprintf(ep, "#!/bin/sh\ncase \"$1\" in bad) exit 7;; *) echo ok-$1;; esac\n");
    fclose(ep);
    (void)chmod(ex7, 0755);

    /* Seed: 3 jobs, middle one fails (7) */
    unlink(jl);
    snprintf(cmd, sizeof(cmd), "%s --joblog %s '%s {}' ::: g1 bad g2 >/dev/null 2>&1",
             GNEWP_BIN_PATH, jl, ex7);
    free(run_cmd_capture(cmd, &status));

    /* Plain --resume: ALL recorded seqs skip -> nothing re-runs, nothing appended */
    snprintf(cmd, sizeof(cmd), "wc -l < %s | tr -d ' '; %s --joblog %s --resume '%s {}' ::: g1 bad g2 2>/dev/null; wc -l < %s | tr -d ' '",
             jl, GNEWP_BIN_PATH, jl, ex7, jl);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("4\n4\n", out);   /* 4 log lines, empty output (all skipped), 4 lines after */
    free(out);

    /* --resume + one NEW item: only the new one runs */
    snprintf(cmd, sizeof(cmd), "%s --joblog %s --resume '%s {}' ::: g1 bad g2 new1 2>/dev/null",
             GNEWP_BIN_PATH, jl, ex7);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("ok-new1\n", out);
    free(out);

    /* Signal-killed job: log records it; --resume-failed re-runs it */
    unlink(jl);
    const char* kil = "/tmp/gnewp_jl_kill.sh";
    ep = fopen(kil, "wb");
    ASSERT_NOT_NULL(ep);
    fprintf(ep, "#!/bin/sh\necho k-$1\nkill -9 $$\n");
    fclose(ep);
    (void)chmod(kil, 0755);
    snprintf(cmd, sizeof(cmd), "%s --joblog %s '%s {}' ::: a >/dev/null 2>&1",
             GNEWP_BIN_PATH, jl, kil);
    free(run_cmd_capture(cmd, &status));
    /* Row must carry Exitval 137 (128+9) and Signal 9 (POSIX /bin/dash-safe awk check) */
    out = run_cmd_capture("awk -F'\\t' '$7 == 137 && $8 == 9 {c++} END {print c+0}' /tmp/gnewp_jl_edge.log", &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("1\n", out);
    free(out);
    snprintf(cmd, sizeof(cmd), "%s --joblog %s --resume-failed '%s {}' ::: a 2>/dev/null",
             GNEWP_BIN_PATH, jl, kil);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("k-a\n", out);   /* re-ran the signal-killed job */
    free(out);

    /* Unwritable joblog path -> clean error, non-zero exit */
    snprintf(cmd, sizeof(cmd), "%s --joblog /nonexistent_dir_xyz/jl.log true ::: x 2>&1",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "cannot open joblog") != NULL);
    ASSERT_TRUE(run_status_code(status) != 0);
    free(out);

    /* Tab inside a logged command must not break the TSV round-trip (file-based item) */
    unlink(jl);
    const char* tabitem = "/tmp/gnewp_tab_item.txt";
    (void)write_tmp_file(tabitem, "a\tb\n");
    snprintf(cmd, sizeof(cmd), "%s --joblog %s -u 'echo [{1}]' :::: %s >/dev/null 2>&1",
             GNEWP_BIN_PATH, jl, tabitem);
    free(run_cmd_capture(cmd, &status));
    /* On resume the logged (tabbed) command must still parse & skip: no re-run */
    snprintf(cmd, sizeof(cmd), "%s --joblog %s --resume -u 'echo [{1}]' :::: %s 2>/dev/null",
             GNEWP_BIN_PATH, jl, tabitem);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("", out);
    free(out);
    unlink(tabitem);

    unlink(jl); unlink(ex7); unlink(kil);
}

/* ========================================================================= */
/* 8. --pipe edges                                                           */
/* ========================================================================= */

static void test_pipe_edges(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;

    /* Oversized single record (10 MiB) through a 1 MiB block reader -> one chunk.
       GNU does the same (dynamically grows blocksize; both emit a single wc). */
    snprintf(cmd, sizeof(cmd),
             "python3 -c \"import sys; sys.stdout.write('x'*(10*1024*1024)); sys.stdout.write(chr(10))\" "
             "| %s --pipe --block 1M -j 2 -u 'wc -c' | tr -d ' '", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("10485761\n", out);
    free(out);

    /* Multi-byte --recend delimiter, input > 4 KiB so the reader cuts at boundaries.
       (NOTE: the reader clamps --block to a 4096-byte minimum; inputs smaller than
       that are emitted whole, matching GNU for realistic block sizes. See report: D-3.) */
    const char* rec = "/tmp/gnewp_rec_in.txt";
    {
        FILE* rf = fopen(rec, "wb");
        ASSERT_NOT_NULL(rf);
        for (int i = 0; i < 5; ++i) {
            for (int k = 0; k < 100; ++k) (void)fwrite("xxxxxxxxxxxxxxxxxxxx", 1, 20, rf); /* 2000 B payload */
            (void)fwrite("//END//", 1, 7, rf);                                           /* 7-byte recend   */
        }
        fclose(rf);   /* 10035 bytes total */
    }
    snprintf(cmd, sizeof(cmd),
             "cat %s | %s --pipe --recend '//END//' --block 4K -k -u 'wc -c' 2>/dev/null | tr -d ' ' | awk '{n+=$1; c++} END {print c, n}'",
             rec, GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    /* 5 records coalesce into 3 chunks (2007B records, 4 KiB target) — identical
       to GNU Parallel 20261022 for this input (verified: 4014/4014/2007 both) */
    ASSERT_STR_EQ("3 10035\n", out);
    free(out);
    unlink(rec);

    /* Small requested --block (< 4 KiB) must still be honored as the cut target (D-2 fix):
       20-byte input, 16-byte target -> GNU-identical 9/11 split (was: one 20-byte chunk) */
    const char* rec2 = "/tmp/gnewp_rec_small.txt";
    (void)write_tmp_file(rec2, "AA//END//BB//END//CC");
    snprintf(cmd, sizeof(cmd),
             "cat %s | %s --pipe --recend '//END//' --block 16 -k 'wc -c' 2>/dev/null | tr -d ' ' | paste -sd' ' -",
             rec2, GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("9 11\n", out);   /* GNU 20261022 emits the same 9 11 */
    free(out);
    unlink(rec2);

    /* --block=<size> equals form */
    const char* logs = "/tmp/gnewp_logs.txt";
    char lbuf[8192] = {0};
    for (int i = 0; i < 200; ++i) (void)snprintf(lbuf + strlen(lbuf), sizeof(lbuf) - strlen(lbuf), "ERROR line %d\n", i);
    (void)write_tmp_file(logs, lbuf);
    snprintf(cmd, sizeof(cmd), "cat %s | %s --pipe --block=16M -u grep -c ERROR", logs, GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("200\n", out);
    free(out);
    unlink(logs);

    /* CRLF input file: CR stripped from items (GNU parity); dry-run shows the command */
    const char* crlf = "/tmp/gnewp_crlf.txt";
    (void)write_tmp_file(crlf, "a\r\nb\r\n");
    snprintf(cmd, sizeof(cmd), "%s --dry-run -u 'echo [{1}]' :::: %s", GNEWP_BIN_PATH, crlf);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("echo [a]\necho [b]\n", out);
    free(out);
    unlink(crlf);

    /* NUL-delimited items from a file (explicit bytes: aa\0bb\0cc) */
    const char* nulf = "/tmp/gnewp_nul.txt";
    FILE* nf = fopen(nulf, "wb");
    ASSERT_NOT_NULL(nf);
    const char nulitems[] = { 'a', 'a', 0, 'b', 'b', 0, 'c', 'c' };
    (void)fwrite(nulitems, 1, sizeof(nulitems), nf);
    fclose(nf);
    snprintf(cmd, sizeof(cmd), "%s -0 --dry-run -u 'echo [{1}]' :::: %s", GNEWP_BIN_PATH, nulf);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("echo [aa]\necho [bb]\necho [cc]\n", out);
    free(out);
    unlink(nulf);

    /* --pipe with :::: sources: warns, and stdin data is still processed */
    const char* srcf = "/tmp/gnewp_pipe_src.txt";
    (void)write_tmp_file(srcf, "S1\nS2\n");
    const char* stdin2 = "/tmp/gnewp_stdin2.txt";
    (void)write_tmp_file(stdin2, "D1\nD2\n");
    snprintf(cmd, sizeof(cmd), "cat %s | %s --pipe -u 'wc -l' :::: %s 2>&1 | tr '\\n' ' '",
             stdin2, GNEWP_BIN_PATH, srcf);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "ignoring") != NULL);   /* warning about ignored sources */
    ASSERT_TRUE(strstr(out, "2") != NULL);          /* stdin data still processed    */
    free(out);
    unlink(srcf); unlink(stdin2);
}

/* ========================================================================= */
/* 9. CLI error matrix                                                       */
/* ========================================================================= */

static void assert_cli_rejected(const char* argv_tail, const char* needle) {
    char cmd[1024];
    int status = 0;
    snprintf(cmd, sizeof(cmd), "%s %s 2>&1 | grep -c -e '%s'", GNEWP_BIN_PATH, argv_tail, needle);
    char* out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("1\n", out);
    free(out);
    snprintf(cmd, sizeof(cmd), "%s %s >/dev/null 2>&1; echo $?", GNEWP_BIN_PATH, argv_tail);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("255\n", out);
    free(out);
}

static void test_cli_error_matrix(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;

    assert_cli_rejected("--block banana true ::: x", "invalid --block");
    assert_cli_rejected("-j -3 true ::: x", "invalid job count");
    assert_cli_rejected("--bogusflag true ::: x", "unrecognized option");
    /* Truly missing values (flag is the last token before :::) */
    assert_cli_rejected("--recend ::: x", "--recend requires");
    assert_cli_rejected("--joblog ::: x", "--joblog requires");
    assert_cli_rejected("--colsep ::: x", "--colsep requires");
    assert_cli_rejected("--retries ::: x", "--retries requires");
    assert_cli_rejected("--vram-per-job banana --gpus true ::: x", "invalid --vram-per-job");
    assert_cli_rejected("--gpus=banana true ::: x", "invalid --gpus value");
    assert_cli_rejected("--retries banana true ::: x", "invalid --retries count");
    assert_cli_rejected("--cores turbo true ::: x", "unknown --cores policy");
    assert_cli_rejected(":::: /nonexistent_gnewp_file_xyz", "cannot open input file");

    /* D-1: -k and -u together -> last one wins + explicit warning (not silent) */
    snprintf(cmd, sizeof(cmd), "%s -k -u --dry-run true ::: x 2>&1 | grep -c -e 'last one wins'",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("1\n", out);
    free(out);

    /* D-3: GNU's --use-cpus boolean accepted (mapped); --use-cpus=<val> rejected like GNU */
    snprintf(cmd, sizeof(cmd), "%s --use-cpus echo ::: ok 2>/dev/null",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("ok\n", out);
    free(out);
    snprintf(cmd, sizeof(cmd), "%s --use-cpus --dry-run true ::: x 2>&1 | grep -c -e 'mapped to --cores=perf'",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("1\n", out);
    free(out);
    snprintf(cmd, sizeof(cmd), "%s --use-cpus --dry-run true ::: x >/dev/null 2>&1; echo $?",
             GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("0\n", out);
    free(out);
    assert_cli_rejected("--use-cpus=2 true ::: x", "does not take an argument");

    /* `--` separator: everything after is the command template */
    snprintf(cmd, sizeof(cmd), "%s --dry-run -- ./mycmd {} ::: x", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("./mycmd x\n", out);
    free(out);

    /* No input sources at all -> zero jobs, exit 0, empty output (GNU parity) */
    snprintf(cmd, sizeof(cmd), "%s -u 'echo hi' </dev/null; echo rc=$?", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=0\n", out);
    free(out);

    /* -j 0 -> auto slot count, still runs */
    snprintf(cmd, sizeof(cmd), "%s -j 0 -u true ::: x; echo rc=$?", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("rc=0\n", out);
    free(out);

    /* --version prints the version and exits 0 */
    snprintf(cmd, sizeof(cmd), "%s --version | grep -c '0\\.2\\.'", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(strstr(out, "1") != NULL);
    free(out);
}

/* ========================================================================= */
/* 10. -k ordered parking                                                    */
/* ========================================================================= */

static void test_ordered_parking_e2e(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;

    /* 25 jobs with staggered completion; strict 1..25 order under -k */
    const char* stag = "/tmp/gnewp_stag.sh";
    FILE* sp = fopen(stag, "wb");
    ASSERT_NOT_NULL(sp);
    fprintf(sp, "#!/bin/sh\ni=$1\nd=$(( (25 - i) %% 5 ))\nsleep 0.$d\necho \"done-$i\"\n");
    fclose(sp);
    (void)chmod(stag, 0755);

    const char* s25 = "/tmp/gnewp_s25.txt";
    char sbuf[256] = {0};
    for (int i = 1; i <= 25; ++i) (void)snprintf(sbuf + strlen(sbuf), sizeof(sbuf) - strlen(sbuf), "%d\n", i);
    (void)write_tmp_file(s25, sbuf);

    snprintf(cmd, sizeof(cmd), "%s -j 5 -k '%s {}' :::: %s", GNEWP_BIN_PATH, stag, s25);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    char expect[1024] = {0};
    for (int i = 1; i <= 25; ++i) (void)snprintf(expect + strlen(expect), sizeof(expect) - strlen(expect), "done-%d\n", i);
    ASSERT_STR_EQ(expect, out);
    free(out);
    unlink(stag); unlink(s25);

    /* -k with a failing job mid-sequence: outputs still strict-ordered; exit = count(1) */
    const char* fmid = "/tmp/gnewp_fmid.sh";
    sp = fopen(fmid, "wb");
    ASSERT_NOT_NULL(sp);
    fprintf(sp, "#!/bin/sh\n[ \"$1\" = 3 ] && exit 7\necho out-$1\n");
    fclose(sp);
    (void)chmod(fmid, 0755);
    snprintf(cmd, sizeof(cmd), "%s -j 3 -k '%s {}' ::: 1 2 3 4 5 2>/dev/null; echo rc=$?", GNEWP_BIN_PATH, fmid);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("out-1\nout-2\nout-4\nout-5\nrc=1\n", out);
    free(out);
    unlink(fmid);

    /* -k with a 120 KiB output (forces spill parking) interleaved with fast jobs */
    const char* big = "/tmp/gnewp_big.sh";
    sp = fopen(big, "wb");
    ASSERT_NOT_NULL(sp);
    fprintf(sp, "#!/bin/sh\nif [ \"$1\" = 2 ]; then head -c 122880 /dev/zero | tr '\\0' 'B'; echo; else echo small-$1; fi\n");
    fclose(sp);
    (void)chmod(big, 0755);
    snprintf(cmd, sizeof(cmd), "%s -j 3 -k '%s {}' ::: 1 2 3 2>/dev/null", GNEWP_BIN_PATH, big);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    size_t expect_len = 8 + 122880 + 1 + 8;   /* small-1\n + B*122880 + \n + small-3\n */
    ASSERT_TRUE(strlen(out) == expect_len);
    ASSERT_TRUE(memcmp(out, "small-1\n", 8) == 0);
    ASSERT_TRUE(out[8] == 'B');
    ASSERT_TRUE(out[8 + 122880 - 1] == 'B');
    ASSERT_TRUE(strcmp(out + 8 + 122880, "\nsmall-3\n") == 0);
    free(out);
    unlink(big);
}

/* ========================================================================= */
/* 11. SIGTERM shutdown                                                      */
/* ========================================================================= */

static void test_signal_shutdown(void) {
    char cmd[2048];
    int status = 0;
    char* out = nullptr;

    const char* longjob = "/tmp/gnewp_long.sh";
    const char* marker  = "/tmp/gnewp_long_marker.txt";
    unlink(marker);
    FILE* lp = fopen(longjob, "wb");
    ASSERT_NOT_NULL(lp);
    fprintf(lp,
            "#!/bin/sh\necho start >> %s\n"
            "python3 -c 'import time; time.sleep(30)' gnewp_sigterm_grandchild\n"
            "echo end >> %s\n",
            marker, marker);
    fclose(lp);
    (void)chmod(longjob, 0755);

    /* Launch detached; capture the orchestrator pid (double quotes inside single) */
    snprintf(cmd, sizeof(cmd),
             "sh -c '%s -j 2 \"%s {}\" ::: a b >/dev/null 2>&1 & echo $!'",
             GNEWP_BIN_PATH, longjob);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    long gp = atol(out);
    free(out);
    ASSERT_TRUE(gp > 0);

    usleep(1500 * 1000);            /* let both children start */
    (void)kill((pid_t)gp, SIGTERM);

    /* Wait for gnewp to kill the process groups, reap children, and exit promptly (< 5s) */
    int polls = 0;
    for (; polls < 300; ++polls) {
        if (kill((pid_t)gp, 0) != 0) break;
        usleep(100 * 1000);
    }
    ASSERT_TRUE(polls < 50);

    /* Both job wrappers and their grandchildren must be gone; no "end" may be written */
    char probe[256];
    snprintf(probe, sizeof(probe), "pgrep -fl '[g]newp_long.sh' | wc -l | tr -d ' ' || true");
    out = run_cmd_capture(probe, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("0\n", out);
    free(out);

    snprintf(probe, sizeof(probe), "pgrep -fl '[g]newp_sigterm_grandchild' | wc -l | tr -d ' ' || true");
    out = run_cmd_capture(probe, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("0\n", out);
    free(out);

    ASSERT_TRUE(file_contains(marker, "start"));
    ASSERT_FALSE(file_contains(marker, "end"));

    unlink(longjob); unlink(marker);
}

/* ========================================================================= */
/* 12. GPU mock scheduling                                                   */
/* ========================================================================= */

static void test_gpu_mock_scheduling(void) {
    char cmd[2048];
    int status = 0;
    char* out = nullptr;

    const char* gprobe = "/tmp/gnewp_gprobe.sh";
    FILE* gp = fopen(gprobe, "wb");
    ASSERT_NOT_NULL(gp);
    fprintf(gp, "#!/bin/sh\necho \"dev=${CUDA_VISIBLE_DEVICES:-unset}\"\n");
    fclose(gp);
    (void)chmod(gprobe, 0755);

    /* 2-GPU round-robin: each device gets exactly half the jobs (order varies with
       slot completion; the balance is the invariant) */
    snprintf(cmd, sizeof(cmd),
             "GNEWP_MOCK_GPUS='2:8192,8192' %s -j 2 --gpus '%s {#}' ::: a b c d 2>/dev/null | "
             "awk '{c[$0]++} END {d=0; for (k in c) d++; print d, c[\"dev=0\"]+0, c[\"dev=1\"]+0}'",
             GNEWP_BIN_PATH, gprobe);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("2 2 2\n", out);   /* 2 distinct devices, 2 jobs each */
    free(out);

    /* --gpus=1 on a 2-GPU mock: everything pinned to device 0 */
    snprintf(cmd, sizeof(cmd),
             "GNEWP_MOCK_GPUS='2:8192,8192' %s -j 2 --gpus=1 -k '%s {#}' ::: a b",
             GNEWP_BIN_PATH, gprobe);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("dev=0\ndev=0\n", out);
    free(out);

    /* VRAM gating: 8 GiB GPU, 4 GiB/job, 4 x 1 s jobs, -j 4 -> 2 concurrent waves.
       (env prefix must apply to the whole timing block, hence sh -c) */
    const char* vjob = "/tmp/gnewp_vjob.sh";
    gp = fopen(vjob, "wb");
    ASSERT_NOT_NULL(gp);
    fprintf(gp, "#!/bin/sh\necho \"run-$1\"\nsleep 1\n");
    fclose(gp);
    (void)chmod(vjob, 0755);

    snprintf(cmd, sizeof(cmd),
             "GNEWP_MOCK_GPUS='1:8192' %s -j 4 --gpus --vram-per-job 4G \"%s {}\" ::: j1 j2 j3 j4 >/dev/null",
             GNEWP_BIN_PATH, vjob);
    double t0_ms = rcre_test_get_time_ms();
    out = run_cmd_capture(cmd, &status);
    double elapsed_ms = rcre_test_get_time_ms() - t0_ms;
    free(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_TRUE(elapsed_ms >= 1800.0); /* two 1 s waves */
    ASSERT_TRUE(elapsed_ms < 3900.0);  /* not fully serialized */

    /* All 4 jobs still complete under gating (-k => deterministic order) */
    snprintf(cmd, sizeof(cmd),
             "GNEWP_MOCK_GPUS='1:8192' %s -j 4 -k --gpus --vram-per-job 4G '%s {}' ::: j1 j2 j3 j4 2>/dev/null | tr '\\n' ' '",
             GNEWP_BIN_PATH, vjob);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("run-j1 run-j2 run-j3 run-j4 ", out);
    free(out);

    unlink(gprobe); unlink(vjob);
}

/* ========================================================================= */
/* 13. Resource Utilization & Efficiency Audit Matrix                        */
/* ========================================================================= */

static void test_audit_engine_matrix(void) {
    char cmd[512];
    int status = -1;

    /* 1. CLI --audit default table output */
    snprintf(cmd, sizeof(cmd), "%s --audit -j 2 echo task-{} ::: 1 2 2>&1", GNEWP_BIN_PATH);
    char* out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_TRUE(strstr(out, "Resource Efficiency Audit") != NULL);
    ASSERT_TRUE(strstr(out, "Execution Summary:") != NULL);
    ASSERT_TRUE(strstr(out, "CPU Efficiency:") != NULL);
    ASSERT_TRUE(strstr(out, "Memory Peak (RSS):") != NULL);
    ASSERT_TRUE(strstr(out, "Classification:") != NULL);
    ASSERT_TRUE(strstr(out, "Diagnostic Recommendation:") != NULL);
    free(out);

    /* 2. CLI --audit=json format */
    snprintf(cmd, sizeof(cmd), "%s --audit=json -j 2 echo task-{} ::: 1 2 2>&1", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_TRUE(strstr(out, "\"gnewp_version\": \"0.2.2\"") != NULL);
    ASSERT_TRUE(strstr(out, "\"cpu_efficiency_pct\":") != NULL);
    ASSERT_TRUE(strstr(out, "\"peak_rss_bytes\":") != NULL);
    ASSERT_TRUE(strstr(out, "\"classification\":") != NULL);
    ASSERT_TRUE(strstr(out, "\"recommendation\":") != NULL);
    free(out);

    /* 3. CLI --audit=csv format */
    snprintf(cmd, sizeof(cmd), "%s --audit=csv -j 2 echo task-{} ::: 1 2 2>&1", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    bool has_hdr = (strstr(out, "jobs_completed,jobs_failed,wall_time_sec") != NULL);
    bool has_cls = (strstr(out, "COMPUTE-BOUND") != NULL ||
                    strstr(out, "UNDERSUBSCRIBED") != NULL ||
                    strstr(out, "I/O-BOUND") != NULL ||
                    strstr(out, "OVERSUBSCRIBED") != NULL ||
                    strstr(out, "MEMORY CONSTRAINED") != NULL);
    free(out);
    ASSERT_INT_EQ(0, status);
    ASSERT_TRUE(has_hdr);
    ASSERT_TRUE(has_cls);

    /* 4. Invalid --audit format rejection */
    snprintf(cmd, sizeof(cmd), "%s --audit=bogus echo {} ::: 1 2>&1", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(status != 0);
    ASSERT_TRUE(strstr(out, "invalid --audit format 'bogus'") != NULL);
    free(out);

    /* 5. Pure C API unit tests for gnp_audit_compute decision heuristics */
    GNP_ResourceAudit a;
    memset(&a, 0, sizeof(a));
    a.slots = 4;
    a.wall_time_ns = 1000000000ULL; /* 1.0 sec */
    a.host_logical_cores = 16;
    a.jobs_completed = 4;

    /* A: Optimal compute-bound (3.8s total CPU over 4 slots * 1.0s = 95%) */
    a.total_user_ns = 3500000000ULL;
    a.total_sys_ns  =  300000000ULL;
    gnp_audit_compute(&a);
    ASSERT_INT_EQ(GNP_CLASS_COMPUTE_BOUND, a.classification);
    ASSERT_TRUE(a.cpu_efficiency_pct >= 94.0 && a.cpu_efficiency_pct <= 96.0);
    ASSERT_STR_EQ("COMPUTE-BOUND (Optimal CPU Saturation)", a.classification_str);

    /* B: Oversubscribed child processes (6.0s total CPU over 4 slots = 150%) */
    a.total_user_ns   = 5500000000ULL;
    a.total_sys_ns    =  500000000ULL;
    a.total_invol_csw = 5000;
    gnp_audit_compute(&a);
    ASSERT_INT_EQ(GNP_CLASS_OVERSUBSCRIBED, a.classification);
    ASSERT_STR_EQ("OVERSUBSCRIBED (CPU Core Contention)", a.classification_str);

    /* C: Memory constrained (major page fault swap thrashing) */
    a.total_user_ns = 1000000000ULL;
    a.total_sys_ns  =  100000000ULL;
    a.total_majflt  = 10000;
    gnp_audit_compute(&a);
    ASSERT_INT_EQ(GNP_CLASS_MEMORY_CONSTRAINED, a.classification);
    ASSERT_STR_EQ("MEMORY CONSTRAINED (Paging to disk)", a.classification_str);

    /* D: Undersubscribed (low CPU efficiency, unused cores) */
    a.total_majflt    = 0;
    a.total_user_ns   =  500000000ULL;
    a.total_sys_ns    =   50000000ULL;
    a.total_invol_csw = 10;
    gnp_audit_compute(&a);
    ASSERT_INT_EQ(GNP_CLASS_UNDERSUBSCRIBED, a.classification);
    ASSERT_STR_EQ("UNDERSUBSCRIBED (Unused CPU Capacity)", a.classification_str);
}

/* ========================================================================= */
/* 14. Roadmap Features: --probe, LPT worker balance, tips, sized pipe, copy */
/* ========================================================================= */

static void test_roadmap_features(void) {
    char cmd[1024];
    int status = 0;
    char* out = nullptr;

    /* 1. --probe output */
    snprintf(cmd, sizeof(cmd), "%s --probe", GNEWP_BIN_PATH);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_TRUE(strstr(out, "RCRE 2.7.0") != NULL);
    ASSERT_TRUE(strstr(out, "ABI") != NULL);
    ASSERT_TRUE(strstr(out, "SIMD HAL:") != NULL);
    ASSERT_TRUE(strstr(out, "Topology:") != NULL);
    ASSERT_TRUE(strstr(out, "Caches:") != NULL);
    ASSERT_TRUE(strstr(out, "Reactor:") != NULL);
    free(out);

    /* 2. Size-balanced --worker LPT partitioning (skewed even-indexed huge items) */
    const char* lpt_in = "/tmp/gnewp_lpt_in.txt";
    const char* lpt_py = "/tmp/gnewp_lpt_sum.py";
    FILE* lf = fopen(lpt_in, "wb");
    ASSERT_NOT_NULL(lf);
    size_t expected_total_bytes = 0;
    for (int i = 0; i < 20; ++i) {
        if (i == 0 || i == 2) {
            for (int k = 0; k < 2048; ++k) fputc('A' + (i % 2), lf);
            fputc('\n', lf);
            expected_total_bytes += 2049;
        } else {
            fprintf(lf, "x%02d\n", i);
            expected_total_bytes += 4;
        }
    }
    fclose(lf);

    FILE* pf = fopen(lpt_py, "wb");
    ASSERT_NOT_NULL(pf);
    fprintf(pf, "#!/usr/bin/env python3\nimport sys\ndata = sys.stdin.buffer.read()\nprint(len(data))\n");
    fclose(pf);
    (void)chmod(lpt_py, 0755);

    snprintf(cmd, sizeof(cmd), "%s -j 2 --worker '%s' :::: %s", GNEWP_BIN_PATH, lpt_py, lpt_in);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    unsigned long long b0 = 0, b1 = 0;
    ASSERT_INT_EQ(2, sscanf(out, "%llu\n%llu", &b0, &b1));
    ASSERT_TRUE(b0 + b1 == (unsigned long long)expected_total_bytes);
    ASSERT_TRUE(b0 >= 2048ULL && b1 >= 2048ULL);
    free(out);
    unlink(lpt_in);
    unlink(lpt_py);

    /* 3. Interpreter --worker advisory rules */
    const char* items25 = "/tmp/gnewp_tip_25.txt";
    const char* items10 = "/tmp/gnewp_tip_10.txt";
    const char* errf    = "/tmp/gnewp_tip_err.txt";
    const char* drain_py = "/tmp/gnewp_tip_drain.py";
    FILE* f25 = fopen(items25, "wb");
    ASSERT_NOT_NULL(f25);
    for (int i = 0; i < 25; ++i) fprintf(f25, "%d\n", i);
    fclose(f25);
    FILE* f10 = fopen(items10, "wb");
    ASSERT_NOT_NULL(f10);
    for (int i = 0; i < 10; ++i) fprintf(f10, "%d\n", i);
    fclose(f10);
    FILE* dp = fopen(drain_py, "wb");
    ASSERT_NOT_NULL(dp);
    fprintf(dp, "#!/usr/bin/env python3\nimport sys\nsys.stdin.read()\n");
    fclose(dp);
    (void)chmod(drain_py, 0755);

    /* 3a: 25 items -> exactly 1 tip */
    snprintf(cmd, sizeof(cmd), "%s -j 2 python3 -c 'pass' {} :::: %s 2>%s", GNEWP_BIN_PATH, items25, errf);
    out = run_cmd_capture(cmd, &status);
    free(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    snprintf(cmd, sizeof(cmd), "grep -c 'gnewp: tip:' %s || true", errf);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ("1\n", out);
    free(out);

    /* 3b: 10 items -> 0 tips */
    snprintf(cmd, sizeof(cmd), "%s -j 2 python3 -c 'pass' {} :::: %s 2>%s", GNEWP_BIN_PATH, items10, errf);
    out = run_cmd_capture(cmd, &status);
    free(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_INT_EQ(0, file_contains(errf, "gnewp: tip:"));

    /* 3c: 25 items with GNEWP_NO_TIPS=1 -> 0 tips */
    snprintf(cmd, sizeof(cmd), "GNEWP_NO_TIPS=1 %s -j 2 python3 -c 'pass' {} :::: %s 2>%s", GNEWP_BIN_PATH, items25, errf);
    out = run_cmd_capture(cmd, &status);
    free(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_INT_EQ(0, file_contains(errf, "gnewp: tip:"));

    /* 3d: 25 items with --worker -> 0 tips */
    snprintf(cmd, sizeof(cmd), "%s -j 2 --worker '%s' :::: %s 2>%s", GNEWP_BIN_PATH, drain_py, items25, errf);
    out = run_cmd_capture(cmd, &status);
    free(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_INT_EQ(0, file_contains(errf, "gnewp: tip:"));

    unlink(items25);
    unlink(items10);
    unlink(errf);
    unlink(drain_py);

    /* 4. gnp_pipe_open_sized + MADV_DONTNEED --pipe integrity test */
    GNP_Fd sr = GNP_FD_INVALID, sw = GNP_FD_INVALID;
    ASSERT_INT_EQ(0, gnp_pipe_open_sized(&sr, &sw, true, true, 256 * 1024));
    const char ping[] = "sized-pipe-ok";
    ASSERT_INT_EQ(0, gnp_fd_write_all(sw.raw, (const uint8_t*)ping, sizeof(ping) - 1));
    char rbuf[32] = {0};
    ssize_t rn = read(sr.raw, rbuf, sizeof(rbuf) - 1);
    ASSERT_INT_EQ((int)(sizeof(ping) - 1), (int)rn);
    ASSERT_STR_EQ(ping, rbuf);
    gnp_fd_close(&sr);
    gnp_fd_close(&sw);
    ASSERT_TRUE(!gnp_fd_valid(sr) && !gnp_fd_valid(sw));

    const char* pipe2m = "/tmp/gnewp_pipe_2m.txt";
    FILE* p2f = fopen(pipe2m, "wb");
    ASSERT_NOT_NULL(p2f);
    const size_t expected_lines = 131072; /* 16 B * 131072 = 2 MiB */
    for (size_t i = 0; i < expected_lines; ++i) {
        fprintf(p2f, "line_%010zu\n", i);
    }
    fclose(p2f);

    snprintf(cmd, sizeof(cmd), "%s -j 4 --pipe --block 256K wc -l < %s | awk '{s+=$1} END {print s+0}'",
             GNEWP_BIN_PATH, pipe2m);
    out = run_cmd_capture(cmd, &status);
    ASSERT_NOT_NULL(out);
    ASSERT_INT_EQ(0, run_status_code(status));
    ASSERT_STR_EQ("131072\n", out);
    free(out);
    unlink(pipe2m);

    /* 5. gnp_fd_copy_to spill -> file & spill -> pipe byte-exact verification */
    const size_t spill_sz = 200 * 1024;
    uint8_t* src_buf = (uint8_t*)malloc(spill_sz);
    uint8_t* chk_buf = (uint8_t*)malloc(spill_sz);
    uint8_t* scratch = (uint8_t*)malloc(65536);
    ASSERT_NOT_NULL(src_buf);
    ASSERT_NOT_NULL(chk_buf);
    ASSERT_NOT_NULL(scratch);
    for (size_t i = 0; i < spill_sz; ++i) {
        src_buf[i] = (uint8_t)((i * 31U + 7U) & 0xFFU);
    }

    GNP_Fd spill = GNP_FD_INVALID;
    ASSERT_INT_EQ(0, gnp_temp_spill_open(&spill));
    ASSERT_INT_EQ(0, gnp_fd_write_all(spill.raw, src_buf, spill_sz));

    /* 5a: spill -> regular file */
    const char* dst_path = "/tmp/gnewp_spill_dst.bin";
    int dst_fd = open(dst_path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    ASSERT_TRUE(dst_fd >= 0);
    ASSERT_INT_EQ(0, gnp_fd_copy_to(spill, dst_fd, scratch, 65536));
    ASSERT_TRUE(lseek(dst_fd, 0, SEEK_SET) == 0);
    size_t got = 0;
    while (got < spill_sz) {
        ssize_t n = read(dst_fd, chk_buf + got, spill_sz - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(dst_fd);
    unlink(dst_path);
    ASSERT_INT_EQ((int)spill_sz, (int)got);
    ASSERT_INT_EQ(0, memcmp(src_buf, chk_buf, spill_sz));

    /* 5b: spill -> pipe (exercises Linux splice() path + generic FIFO copy) */
    GNP_Fd pr = GNP_FD_INVALID, pw = GNP_FD_INVALID;
    ASSERT_INT_EQ(0, gnp_pipe_open(&pr, &pw, false, false));
    pid_t pid = fork();
    ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        gnp_fd_close(&pr);
        int crc = gnp_fd_copy_to(spill, pw.raw, scratch, 65536);
        gnp_fd_close(&pw);
        gnp_fd_close(&spill);
        _exit(crc == 0 ? 0 : 1);
    }
    gnp_fd_close(&pw);
    memset(chk_buf, 0, spill_sz);
    got = 0;
    while (got < spill_sz) {
        ssize_t n = read(pr.raw, chk_buf + got, spill_sz - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    uint8_t extra = 0;
    ssize_t eof_n = 0;
    do {
        eof_n = read(pr.raw, &extra, 1);
    } while (eof_n < 0 && errno == EINTR);
    gnp_fd_close(&pr);
    int wstatus = 0;
    (void)waitpid(pid, &wstatus, 0);
    bool mem_ok = (got == spill_sz && memcmp(src_buf, chk_buf, spill_sz) == 0);

    gnp_fd_close(&spill);
    free(src_buf);
    free(chk_buf);
    free(scratch);

    ASSERT_TRUE(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    ASSERT_INT_EQ((int)spill_sz, (int)got);
    ASSERT_INT_EQ(0, (int)eof_n);
    ASSERT_TRUE(mem_ok);
}

/* ========================================================================= */

int main(void) {
    rcre_hal_init();
    test_suite_begin("GNew Parallel — Extended Edge-Case Suite (v0.2.x)");
    TEST_RUN(test_template_expansion_matrix);
    TEST_RUN(test_shell_detection_matrix);
    TEST_RUN(test_quoted_splitter_matrix);
    TEST_RUN(test_halt_matrix);
    TEST_RUN(test_worker_edges);
    TEST_RUN(test_colsep_edges);
    TEST_RUN(test_joblog_edges);
    TEST_RUN(test_pipe_edges);
    TEST_RUN(test_cli_error_matrix);
    TEST_RUN(test_ordered_parking_e2e);
    TEST_RUN(test_signal_shutdown);
    TEST_RUN(test_gpu_mock_scheduling);
    TEST_RUN(test_audit_engine_matrix);
    TEST_RUN(test_roadmap_features);
    return test_suite_report();
}
