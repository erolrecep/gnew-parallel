/**
 * @file runutil.h
 * @brief Shared helpers for gnewp test binaries (cmd capture, temp files)
 */

#ifndef GNEWP_RUNUTIL_H
#define GNEWP_RUNUTIL_H

#include "gnewp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef GNEWP_BIN_PATH
#define GNEWP_BIN_PATH "bin/gnewp"
#endif

/**
 * Runs a shell command line, captures all stdout, returns a heap string
 * (caller frees). *out_status receives the process exit status (pclose).
 */
static inline char* run_cmd_capture(const char* cmd, int* out_status) {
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

/** Exit status -> termination signal (0 if exited normally) */
static inline int run_status_signal(int status) {
    return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

/** Exit status -> exit code (0 if terminated by signal) */
static inline int run_status_code(int status) {
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + run_status_signal(status);
}

/** Writes a text file; returns 0 on success. */
static inline int write_tmp_file(const char* path, const char* content) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return -1;
    size_t n = strlen(content);
    size_t w = fwrite(content, 1, n, fp);
    fclose(fp);
    return (w == n) ? 0 : -1;
}

#endif /* GNEWP_RUNUTIL_H */
