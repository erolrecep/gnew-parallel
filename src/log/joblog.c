/**
 * @file joblog.c
 * @brief GNU Parallel-Compatible TSV Joblog & Zero-Copy Resume State Engine
 */

#include "gnewp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JOBLOG_INITIAL_BITSET_SEQS 65536

struct GNP_JobLog {
    FILE*     fp;
    uint64_t* skip_bits;    /* Bitset of 1-based Seq numbers to skip on resume */
    size_t    max_seq_cap;
};

static bool jl_mark_skip(GNP_JobLog* jl, uint64_t seq) {
    if (seq == 0) return true;
    if (seq >= jl->max_seq_cap) {
        size_t next_cap = jl->max_seq_cap * 2;
        while (next_cap <= seq) next_cap *= 2;
        size_t old_words = (jl->max_seq_cap + 63) / 64;
        size_t new_words = (next_cap + 63) / 64;
        uint64_t* grown = (uint64_t*)realloc(jl->skip_bits, new_words * sizeof(uint64_t));
        if (!grown) return false;
        memset(grown + old_words, 0, (new_words - old_words) * sizeof(uint64_t));
        jl->skip_bits   = grown;
        jl->max_seq_cap = next_cap;
    }
    jl->skip_bits[seq / 64] |= (1ULL << (seq % 64));
    return true;
}

static void jl_parse_existing(GNP_JobLog* jl, const char* path, bool resume_only_succeeded) {
    FILE* in = fopen(path, "rb");
    if (!in) return;

    if (fseek(in, 0, SEEK_END) != 0) {
        fclose(in);
        return;
    }
    long sz = ftell(in);
    if (sz <= 0) {
        fclose(in);
        return;
    }
    rewind(in);

    uint8_t* raw = (uint8_t*)malloc((size_t)sz);
    if (!raw) {
        fclose(in);
        return;
    }
    size_t nread = fread(raw, 1, (size_t)sz, in);
    fclose(in);

    RCRE_Slice rem = rcre_slice_from_parts(raw, nread);
    bool first_line = true;
    while (rem.len > 0) {
        RCRE_SlicePair lp = rcre_slice_split_once_byte(rem, '\n');
        RCRE_Slice line = rcre_slice_trim_ascii(lp.head);
        rem = lp.tail;
        if (line.len == 0) continue;
        if (first_line) {
            first_line = false;
            if (rcre_slice_starts_with(line, rcre_slice_from_cstr("Seq\t"))) {
                continue;
            }
        }
        /* Columns: Seq(0) Host(1) Starttime(2) JobRuntime(3) Send(4) Receive(5) Exitval(6) Signal(7) Command(8) */
        RCRE_Slice cols[9];
        size_t nc = gnp_colsep_split(line, rcre_slice_from_cstr("\t"), cols, 9);
        if (nc >= 8) {
            uint64_t seq = 0;
            int64_t exit_val = -1;
            int64_t sig_val  = 0;
            if (rcre_slice_parse_u64(rcre_slice_trim_ascii(cols[0]), &seq) &&
                rcre_slice_parse_i64(rcre_slice_trim_ascii(cols[6]), &exit_val) &&
                rcre_slice_parse_i64(rcre_slice_trim_ascii(cols[7]), &sig_val)) {
                if (!resume_only_succeeded || (exit_val == 0 && sig_val == 0)) {
                    (void)jl_mark_skip(jl, seq);
                }
            }
        }
    }

    free(raw);
}

GNP_JobLog* gnp_joblog_open(const char* path,
                            bool resume,
                            bool resume_failed,
                            RCRE_Arena* arena) {
    if (!path || path[0] == '\0' || !arena) return nullptr;

    GNP_JobLog* jl = (GNP_JobLog*)rcre_arena_alloc(arena, sizeof(GNP_JobLog), 8);
    if (!jl) return nullptr;
    memset(jl, 0, sizeof(*jl));

    bool do_resume = resume || resume_failed;
    if (do_resume) {
        size_t words = (JOBLOG_INITIAL_BITSET_SEQS + 63) / 64;
        jl->skip_bits = (uint64_t*)calloc(words, sizeof(uint64_t));
        if (!jl->skip_bits) return nullptr;
        jl->max_seq_cap = JOBLOG_INITIAL_BITSET_SEQS;
        /* --resume skips ANY recorded seq; --resume-failed skips ONLY exit==0 && sig==0 (re-runs failures!) */
        jl_parse_existing(jl, path, resume_failed);
    }

    bool existed = false;
    if (do_resume) {
        FILE* probe = fopen(path, "rb");
        if (probe) {
            if (fseek(probe, 0, SEEK_END) == 0 && ftell(probe) > 0) existed = true;
            fclose(probe);
        }
    }

    jl->fp = fopen(path, do_resume ? "ab" : "wb");
    if (!jl->fp) {
        free(jl->skip_bits);
        jl->skip_bits = nullptr;
        return nullptr;
    }

    if (!existed) {
        fprintf(jl->fp, "Seq\tHost\tStarttime\tJobRuntime\tSend\tReceive\tExitval\tSignal\tCommand\n");
        fflush(jl->fp);
    }
    return jl;
}

bool gnp_joblog_should_skip(const GNP_JobLog* jl, uint64_t seq) {
    if (!jl || !jl->skip_bits || seq == 0 || seq >= jl->max_seq_cap) {
        return false;
    }
    return (jl->skip_bits[seq / 64] & (1ULL << (seq % 64))) != 0;
}

int gnp_joblog_record(GNP_JobLog* jl,
                      uint64_t seq,
                      double start_epoch_sec,
                      double runtime_sec,
                      size_t bytes_sent,
                      size_t bytes_recv,
                      int exit_code,
                      int term_signal,
                      RCRE_Slice cmd_display) {
    if (!jl || !jl->fp) return 0;

    fprintf(jl->fp, "%llu\t:\t%.3f\t%.3f\t%zu\t%zu\t%d\t%d\t",
            (unsigned long long)seq,
            start_epoch_sec,
            runtime_sec,
            bytes_sent,
            bytes_recv,
            exit_code,
            term_signal);

    /* Sanitize newlines/tabs in logged command so TSV stays strictly valid */
    for (size_t i = 0; i < cmd_display.len; ++i) {
        uint8_t c = cmd_display.data[i];
        if (c == '\n' || c == '\r' || c == '\t') {
            fputc(' ', jl->fp);
        } else {
            fputc((int)c, jl->fp);
        }
    }
    fputc('\n', jl->fp);
    fflush(jl->fp);
    return 0;
}

void gnp_joblog_close(GNP_JobLog* jl) {
    if (!jl) return;
    if (jl->fp) {
        fclose(jl->fp);
        jl->fp = nullptr;
    }
    if (jl->skip_bits) {
        free(jl->skip_bits);
        jl->skip_bits = nullptr;
    }
}
