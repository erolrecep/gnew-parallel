/**
 * @file fuzz_parsers.c
 * @brief Adversarial 25,000-Iteration Parser & SIMD Stream Splitter Fuzzer (Rule #4)
 *
 * Feeds random binary blobs, unmatched braces, embedded NULs, quotes, slashes,
 * and degenerate FASTA/FASTQ boundaries into template & splitter routines under
 * Clang AddressSanitizer + UndefinedBehaviorSanitizer.
 */

#include "gnewp.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t xorshift64(uint64_t* state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void fill_adversarial(uint8_t* dst, size_t len, uint64_t* rng) {
    static const uint8_t alphabet[] = {
        '{', '}', '.', '/', '\'', '"', '\\', '\0', '\n', '>', '+', '@',
        '0', '1', '2', '9', '#', '%', ' ', ':', '$', ';', 'A', 0xFF, 0x80
    };
    for (size_t i = 0; i < len; ++i) {
        uint64_t r = xorshift64(rng);
        if ((r & 3ULL) != 0) {
            dst[i] = alphabet[r % sizeof(alphabet)];
        } else {
            dst[i] = (uint8_t)(r & 0xFF);
        }
    }
}

int main(void) {
    rcre_hal_init();
    RCRE_Arena* arena = rcre_arena_create(2 * 1024 * 1024);
    if (!arena) return 1;

    uint64_t rng = 0xC23F00DBEEF12345ULL;
    uint8_t tmpl_buf[512];
    uint8_t arg0_buf[256];
    uint8_t arg1_buf[256];
    uint8_t stream_buf[4096];

    const size_t ITERS = 25000;
    for (size_t it = 0; it < ITERS; ++it) {
        RCRE_ArenaTemp scope = rcre_arena_temp_begin(arena);

        size_t tlen  = (size_t)(xorshift64(&rng) % sizeof(tmpl_buf));
        size_t a0len = (size_t)(xorshift64(&rng) % sizeof(arg0_buf));
        size_t a1len = (size_t)(xorshift64(&rng) % sizeof(arg1_buf));
        size_t slen  = (size_t)(xorshift64(&rng) % sizeof(stream_buf));

        fill_adversarial(tmpl_buf, tlen, &rng);
        fill_adversarial(arg0_buf, a0len, &rng);
        fill_adversarial(arg1_buf, a1len, &rng);
        fill_adversarial(stream_buf, slen, &rng);

        RCRE_Slice args[2] = {
            rcre_slice_from_parts(arg0_buf, a0len),
            rcre_slice_from_parts(arg1_buf, a1len)
        };
        GNP_JobContext ctx = {
            .seq      = it + 1,
            .slot_id  = (uint32_t)((it % 16) + 1),
            .gpu_id   = (int32_t)((it % 4) - 1),
            .args     = args,
            .num_args = (it % 3)
        };

        RCRE_Slice tmpl = rcre_slice_from_parts(tmpl_buf, tlen);
        (void)gnp_template_needs_shell(tmpl);
        bool has_arg_ref = false;
        bool has_any_ph  = gnp_template_has_placeholder(tmpl, &has_arg_ref);
        if (has_arg_ref) assert(has_any_ph);
        RCRE_Slice exp0 = gnp_template_expand(tmpl, &ctx, false, arena);
        RCRE_Slice exp1 = gnp_template_expand(tmpl, &ctx, true, arena);
        (void)exp0;
        (void)exp1;

        RCRE_Slice cols[16];
        size_t sep_len = (size_t)(xorshift64(&rng) % 5);
        RCRE_Slice sep = rcre_slice_sub(args[1], 0, sep_len);
        size_t ncols = gnp_colsep_split(args[0], sep, cols, 16);
        assert(ncols <= 16);

        size_t dyn_ncols = 0;
        RCRE_Slice* dyn_cols = gnp_colsep_split_arena(args[0], sep, arena, &dyn_ncols);
        assert(dyn_cols != nullptr && dyn_ncols >= 1);

        size_t blk = (size_t)(xorshift64(&rng) % (slen + 64)) + 1;
        GNP_SplitMode mode = (GNP_SplitMode)(it % 4);
        size_t cut = gnp_find_record_cut(stream_buf, slen, blk, mode, rcre_slice_sub(args[1], 0, (sep_len ? sep_len : 1)));
        assert(cut <= slen);

        /* Fuzz gnp_cli_parse single-quoted command splitter & assert lossless non-WS byte preservation */
        char cmd_cstr[514];
        size_t clen = 0;
        cmd_cstr[clen++] = 'c'; /* ensure command does not start with '-' option prefix */
        for (size_t k = 0; k < tlen; ++k) {
            cmd_cstr[clen++] = (tmpl_buf[k] == '\0') ? ' ' : (char)tmpl_buf[k];
        }
        cmd_cstr[clen] = '\0';
        const char* av_fuzz[] = {"gnewp", cmd_cstr, ":::", "item1"};
        GNP_Config fcfg = {0};
        bool fhelp = false;
        if (gnp_cli_parse(4, av_fuzz, arena, &fcfg, &fhelp) == 0 && !fhelp && fcfg.num_cmd_tokens > 1) {
            RCRE_Slice trimmed = rcre_slice_trim_ascii(fcfg.raw_cmd_template);
            size_t raw_non_ws = 0;
            for (size_t k = 0; k < trimmed.len; ++k) {
                uint8_t b = trimmed.data[k];
                if (b != ' ' && b != '\t') raw_non_ws++;
            }
            size_t tok_non_ws = 0;
            for (size_t t = 0; t < fcfg.num_cmd_tokens; ++t) {
                for (size_t k = 0; k < fcfg.cmd_tokens[t].len; ++k) {
                    uint8_t b = fcfg.cmd_tokens[t].data[k];
                    if (b != ' ' && b != '\t') tok_non_ws++;
                }
            }
            assert(raw_non_ws == tok_non_ws);
        }

        rcre_arena_temp_end(scope);
    }

    rcre_arena_destroy(arena);
    printf("  ✓ Completed %zu adversarial fuzz iterations (0 crashes, 0 leaks, 0 UB)\n", ITERS);
    return 0;
}
