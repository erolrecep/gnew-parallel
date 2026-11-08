/**
 * @file template.c
 * @brief Zero-Copy RCRE_Slice Command Template & Replacement Engine (Rule #1)
 *
 * Supports GNU Parallel replacement tokens:
 *   {}, {.}, {/}, {//}, {/.}
 *   {1}..{N}, {1.}, {1/}, {1//}, {1/.}
 *   {#} (1-based sequence ID), {%} (1-based job slot), {gpu} (assigned GPU index)
 */

#include "gnewp.h"
#include <string.h>

typedef enum {
    MOD_NONE        = 0,
    MOD_NO_EXT      = 1, /* {.}  */
    MOD_BASENAME    = 2, /* {/}  */
    MOD_DIRNAME     = 3, /* {//} */
    MOD_BASE_NO_EXT = 4  /* {/.} */
} TemplateMod;

/*
 * Unified shell-detection rules. A single keyword table and a single
 * metacharacter scan feed BOTH public entry points (raw-string and token-array)
 * so the two can never disagree about the same input.
 */
static bool shell_special_word(RCRE_Slice word) {
    static const char* const keywords[] = {
        /* POSIX shell builtins that require a shell to execute */
        "exit", "cd", "export", "unset", "umask", "ulimit", "eval", "exec",
        "set", "shift", "trap", "wait", "times", "return", "local", "readonly",
        "source", ".", ":", "alias", "unalias", "type", "command", "builtin", "read",
        /* Shell control keywords */
        "if", "for", "while", "until", "case", "!"
    };
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); ++i) {
        if (rcre_slice_eq_cstr(word, keywords[i])) {
            return true;
        }
    }
    /* Leading KEY=VALUE environment assignment (e.g. OMP_NUM_THREADS=1 cmd) */
    if (word.len > 1 && word.data[0] != '/' && word.data[0] != '.' && word.data[0] != '-') {
        if (rcre_slice_find_byte(word, '=') != RCRE_NPOS) {
            return true;
        }
    }
    return false;
}

/* Shell metacharacters (and word-initial '#') anywhere in a command string */
static bool shell_metachar_present(const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = data[i];
        if (c == '#' && (i == 0 || data[i - 1] == ' ' || data[i - 1] == '\t')) {
            return true; /* POSIX shell comment: # at start of word */
        }
        switch (c) {
            case '|': case '&': case ';': case '<': case '>':
            case '$': case '`': case '*': case '?': case '[':
            case '~': case '(': case ')': case '\n': case '\'':
            case '"': case '\\':
                return true;
            default:
                break;
        }
    }
    return false;
}

bool gnp_template_needs_shell(RCRE_Slice raw_cmd) {
    if (!raw_cmd.data || raw_cmd.len == 0) return false;
    if (shell_metachar_present(raw_cmd.data, raw_cmd.len)) {
        return true;
    }
    RCRE_Slice trimmed = rcre_slice_trim_ascii(raw_cmd);
    if (trimmed.len > 0) {
        size_t ws = 0;
        while (ws < trimmed.len && trimmed.data[ws] != ' ' && trimmed.data[ws] != '\t') {
            ws++;
        }
        return shell_special_word(rcre_slice_sub(trimmed, 0, ws));
    }
    return false;
}

bool gnp_tokens_need_shell(const RCRE_Slice* tokens, size_t num_tokens) {
    if (!tokens || num_tokens == 0) return false;
    if (num_tokens == 1) {
        return gnp_template_needs_shell(tokens[0]);
    }
    /* When num_tokens > 1, the caller's shell already tokenized argv[]!
       Only invoke /bin/sh if token[0] is a shell builtin/keyword or a token is a shell operator. */
    if (shell_special_word(tokens[0])) {
        return true;
    }
    for (size_t k = 0; k < num_tokens; ++k) {
        RCRE_Slice tk = tokens[k];
        if (tk.len == 0) continue;
        if (rcre_slice_eq_cstr(tk, "|") || rcre_slice_eq_cstr(tk, "||") ||
            rcre_slice_eq_cstr(tk, "&") || rcre_slice_eq_cstr(tk, "&&") ||
            rcre_slice_eq_cstr(tk, ";") || rcre_slice_eq_cstr(tk, "(") ||
            rcre_slice_eq_cstr(tk, ")") || tk.data[0] == '>' || tk.data[0] == '<' ||
            rcre_slice_starts_with(tk, rcre_slice_from_cstr("2>")) ||
            rcre_slice_starts_with(tk, rcre_slice_from_cstr("&>")) ||
            tk.data[tk.len - 1] == ';') {
            return true;
        }
    }
    return false;
}

static RCRE_Slice tmpl_strip_trailing_slashes(RCRE_Slice s) {
    while (s.len > 1 && s.data[s.len - 1] == '/') {
        s.len--;
    }
    return s;
}

/* Extension-strip helper shared by {.} and {/.} (dot must sit after the last '/') */
static RCRE_Slice tmpl_strip_extension(RCRE_Slice val) {
    size_t dot   = rcre_slice_rfind_byte(val, '.');
    size_t slash = rcre_slice_rfind_byte(val, '/');
    if (dot != RCRE_NPOS && (slash == RCRE_NPOS || dot > slash + 1)) {
        return rcre_slice_sub(val, 0, dot);
    }
    return val;
}

static RCRE_Slice tmpl_apply_mod(RCRE_Slice val, TemplateMod mod) {
    if (mod == MOD_NONE) {
        return val;
    }
    if (mod == MOD_NO_EXT) {
        return tmpl_strip_extension(val);
    }

    RCRE_Slice clean = tmpl_strip_trailing_slashes(val);
    if (mod == MOD_DIRNAME) {
        size_t slash = rcre_slice_rfind_byte(clean, '/');
        if (slash == RCRE_NPOS) {
            return rcre_slice_from_cstr(".");
        }
        if (slash == 0) {
            return rcre_slice_from_cstr("/");
        }
        return rcre_slice_sub(clean, 0, slash);
    }

    /* Basename or Basename without extension */
    RCRE_Slice base = clean;
    if (!(clean.len == 1 && clean.data[0] == '/')) {
        size_t slash = rcre_slice_rfind_byte(clean, '/');
        if (slash != RCRE_NPOS) {
            base = rcre_slice_sub(clean, slash + 1, clean.len);
        }
    }
    if (mod == MOD_BASENAME) {
        return base;
    }

    /* MOD_BASE_NO_EXT */
    size_t dot = rcre_slice_rfind_byte(base, '.');
    if (dot != RCRE_NPOS && dot > 0) {
        return rcre_slice_sub(base, 0, dot);
    }
    return base;
}

static bool is_shell_safe_bareword(RCRE_Slice val) {
    if (val.len == 0) return false;
    for (size_t i = 0; i < val.len; ++i) {
        uint8_t c = val.data[i];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '_' || c == '.' || c == '/' || c == ':' ||
                  c == '@' || c == '%' || c == '+' || c == ',' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static bool tmpl_append_escaped(RCRE_StrBuilder* sb, RCRE_Slice val, bool shell_escape) {
    if (!shell_escape || is_shell_safe_bareword(val)) {
        return rcre_sb_append_slice(sb, val);
    }
    /* Safe POSIX single-quote wrapping: 'foo'\''bar' */
    if (!rcre_sb_append_byte(sb, '\'')) return false;
    RCRE_Slice rem = val;
    while (rem.len > 0) {
        size_t q = rcre_slice_find_byte(rem, '\'');
        if (q == RCRE_NPOS) {
            if (!rcre_sb_append_slice(sb, rem)) return false;
            break;
        }
        if (!rcre_sb_append_slice(sb, rcre_slice_sub(rem, 0, q))) return false;
        if (!rcre_sb_append_cstr(sb, "'\\''")) return false;
        rem = rcre_slice_sub(rem, q + 1, rem.len);
    }
    return rcre_sb_append_byte(sb, '\'');
}

static bool tmpl_classify_inner(RCRE_Slice inner, bool* out_is_arg_ref, uint64_t* out_pos_idx, TemplateMod* out_mod) {
    *out_is_arg_ref = false;
    *out_pos_idx    = 0;
    *out_mod        = MOD_NONE;

    if (rcre_slice_eq_cstr(inner, "#") ||
        rcre_slice_eq_cstr(inner, "%") ||
        rcre_slice_eq_cstr(inner, "gpu")) {
        return true;
    }

    size_t idx_end = 0;
    while (idx_end < inner.len && inner.data[idx_end] >= '0' && inner.data[idx_end] <= '9') {
        idx_end++;
    }

    uint64_t pos_idx = 0;
    if (idx_end > 0) {
        if (!rcre_slice_parse_u64(rcre_slice_sub(inner, 0, idx_end), &pos_idx) || pos_idx == 0) {
            return false;
        }
    }

    RCRE_Slice suffix = rcre_slice_sub(inner, idx_end, inner.len);
    TemplateMod mod = MOD_NONE;
    if (suffix.len == 0) {
        mod = MOD_NONE;
    } else if (rcre_slice_eq_cstr(suffix, ".")) {
        mod = MOD_NO_EXT;
    } else if (rcre_slice_eq_cstr(suffix, "/")) {
        mod = MOD_BASENAME;
    } else if (rcre_slice_eq_cstr(suffix, "//")) {
        mod = MOD_DIRNAME;
    } else if (rcre_slice_eq_cstr(suffix, "/.")) {
        mod = MOD_BASE_NO_EXT;
    } else {
        return false;
    }

    *out_is_arg_ref = true;
    *out_pos_idx    = pos_idx;
    *out_mod        = mod;
    return true;
}

bool gnp_template_has_placeholder(RCRE_Slice tmpl, bool* out_has_arg_ref) {
    bool any_placeholder = false;
    bool any_arg_ref     = false;
    RCRE_Slice rem = tmpl;

    while (rem.len > 0) {
        size_t open = rcre_slice_find_byte(rem, '{');
        if (open == RCRE_NPOS) break;
        RCRE_Slice after_open = rcre_slice_sub(rem, open + 1, rem.len);
        size_t close = rcre_slice_find_byte(after_open, '}');
        if (close == RCRE_NPOS) break;

        RCRE_Slice inner = rcre_slice_sub(after_open, 0, close);
        bool is_arg = false;
        uint64_t pos_idx = 0;
        TemplateMod mod = MOD_NONE;
        if (tmpl_classify_inner(inner, &is_arg, &pos_idx, &mod)) {
            any_placeholder = true;
            if (is_arg) any_arg_ref = true;
        }
        rem = rcre_slice_sub(after_open, close + 1, after_open.len);
    }

    if (out_has_arg_ref) *out_has_arg_ref = any_arg_ref;
    return any_placeholder;
}

static bool tmpl_parse_placeholder(RCRE_Slice inner,
                                   const GNP_JobContext* ctx,
                                   bool shell_escape,
                                   RCRE_StrBuilder* sb,
                                   bool* out_matched) {
    *out_matched = false;

    if (rcre_slice_eq_cstr(inner, "#")) {
        *out_matched = true;
        return rcre_sb_append_u64(sb, ctx->seq);
    }
    if (rcre_slice_eq_cstr(inner, "%")) {
        *out_matched = true;
        return rcre_sb_append_u64(sb, (uint64_t)ctx->slot_id);
    }
    if (rcre_slice_eq_cstr(inner, "gpu")) {
        *out_matched = true;
        return rcre_sb_append_i64(sb, (int64_t)ctx->gpu_id);
    }

    bool is_arg = false;
    uint64_t pos_idx = 0;
    TemplateMod mod = MOD_NONE;
    if (!tmpl_classify_inner(inner, &is_arg, &pos_idx, &mod) || !is_arg) {
        return true; /* Leave unrecognized brace literal (e.g. awk '{print $1}') intact */
    }

    *out_matched = true;

    if (ctx->num_args == 0) {
        return true;
    }

    /* Unnumbered {} with multiple sources joins args with single space */
    if (pos_idx == 0 && ctx->num_args > 1 && mod == MOD_NONE) {
        for (size_t a = 0; a < ctx->num_args; ++a) {
            if (a > 0 && !rcre_sb_append_byte(sb, ' ')) return false;
            if (!tmpl_append_escaped(sb, ctx->args[a], shell_escape)) return false;
        }
        return true;
    }

    size_t target = (pos_idx == 0) ? 0 : (size_t)(pos_idx - 1);
    if (target >= ctx->num_args) {
        return tmpl_append_escaped(sb, rcre_slice_empty(), shell_escape);
    }

    RCRE_Slice transformed = tmpl_apply_mod(ctx->args[target], mod);
    return tmpl_append_escaped(sb, transformed, shell_escape);
}

RCRE_Slice gnp_template_expand(RCRE_Slice tmpl,
                               const GNP_JobContext* ctx,
                               bool shell_escape_args,
                               RCRE_Arena* scratch) {
    RCRE_StrBuilder sb = rcre_sb_init(scratch, tmpl.len + 64);
    RCRE_Slice rem = tmpl;

    while (rem.len > 0) {
        size_t open = rcre_slice_find_byte(rem, '{');
        if (open == RCRE_NPOS) {
            (void)rcre_sb_append_slice(&sb, rem);
            break;
        }
        if (open > 0) {
            (void)rcre_sb_append_slice(&sb, rcre_slice_sub(rem, 0, open));
        }
        RCRE_Slice after_open = rcre_slice_sub(rem, open + 1, rem.len);
        size_t close = rcre_slice_find_byte(after_open, '}');
        if (close == RCRE_NPOS) {
            /* Unclosed '{' -> copy remainder verbatim */
            (void)rcre_sb_append_slice(&sb, rcre_slice_sub(rem, open, rem.len));
            break;
        }

        RCRE_Slice inner = rcre_slice_sub(after_open, 0, close);
        bool matched = false;
        (void)tmpl_parse_placeholder(inner, ctx, shell_escape_args, &sb, &matched);
        if (!matched) {
            /* Preserve non-placeholder braces (e.g. awk '{print}' or JSON) verbatim! */
            (void)rcre_sb_append_slice(&sb, rcre_slice_sub(rem, open, open + 1 + close + 1));
        }
        rem = rcre_slice_sub(after_open, close + 1, after_open.len);
    }

    (void)rcre_sb_to_cstr(&sb); /* Ensure NUL terminator exists right behind slice */
    return rcre_sb_to_slice(&sb);
}

size_t gnp_colsep_split(RCRE_Slice line,
                        RCRE_Slice sep,
                        RCRE_Slice* out_cols,
                        size_t max_cols) {
    if (!out_cols || max_cols == 0) return 0;
    if (sep.len == 0) {
        out_cols[0] = line;
        return 1;
    }
    size_t n = 0;
    RCRE_Slice rem = line;
    while (n + 1 < max_cols) {
        RCRE_SlicePair p = rcre_slice_split_once(rem, sep);
        if (!p.found) break;
        out_cols[n++] = p.head;
        rem = p.tail;
    }
    out_cols[n++] = rem;
    return n;
}

RCRE_Slice* gnp_colsep_split_arena(RCRE_Slice line,
                                   RCRE_Slice sep,
                                   RCRE_Arena* arena,
                                   size_t* out_ncols) {
    if (!arena || !out_ncols) return nullptr;
    *out_ncols = 0;

    if (sep.len == 0) {
        RCRE_Slice* single = (RCRE_Slice*)rcre_arena_alloc(arena, sizeof(RCRE_Slice), 8);
        if (!single) return nullptr;
        single[0]  = line;
        *out_ncols = 1;
        return single;
    }

    /* Fast exact count for single-byte delimiters via SIMD count_byte */
    size_t cap = (sep.len == 1) ? (rcre_slice_count_byte(line, sep.data[0]) + 1) : 16;
    if (cap == 0) cap = 1;

    RCRE_Slice* cols = (RCRE_Slice*)rcre_arena_alloc(arena, cap * sizeof(RCRE_Slice), 8);
    if (!cols) return nullptr;

    size_t n = 0;
    RCRE_Slice rem = line;
    while (true) {
        RCRE_SlicePair p = rcre_slice_split_once(rem, sep);
        if (n >= cap) {
            size_t next_cap = cap * 2;
            RCRE_Slice* grown = (RCRE_Slice*)rcre_arena_alloc(arena, next_cap * sizeof(RCRE_Slice), 8);
            if (!grown) return nullptr;
            memcpy(grown, cols, n * sizeof(RCRE_Slice));
            cols = grown;
            cap  = next_cap;
        }
        if (!p.found) {
            cols[n++] = rem;
            break;
        }
        cols[n++] = p.head;
        rem = p.tail;
    }

    *out_ncols = n;
    return cols;
}
