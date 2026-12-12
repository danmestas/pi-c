/* The alpha tool: runs `zit alpha <action> --json` and native `zit diff --semantic` /
 * `zit blame --semantic` directly through pic_platform.run_program (no shell interpolation) so a
 * model can locate renamed/reformatted structural clones in microseconds, slice only matched
 * declarations with compact read-only file-header closures, and inspect noise-free semantic diffs,
 * per-line blame, and commit history without reading whole files.
 *
 * Tier: bundled (tool seam). Clock: os. Record: one replay-safe read-only effect per call.
 * Default: off (enable with `--tools +alpha` or `defaultTools`). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "alpha.h"
#include "pic.h"
#include "platform.h"
#include "toolreg.h"

#define ALPHA_MAX_BYTES 51200u
#define ALPHA_HEADER_MAX_BYTES 4096u
#define ALPHA_TIMEOUT_S 30

static const char alpha_schema[] =
    "{\"name\":\"alpha\",\"description\":\"Run zit alpha and native semantic zit diff/blame over a "
    "zit repository (standard or Layout A MAST). Actions: 'index' builds .zit-cache/alpha (JSON); "
    "'locate' finds clones by alpha_hash prefix, file/leaf path, or clones=true (JSON); 'slice' "
    "locates every structurally equivalent declaration for a target (target, path, hash, or symbol; "
    "optional line and include_headers, default true) and returns only the matched declaration line "
    "ranges from disk plus a compact read-only file-header closure per touched file; 'diff' runs "
    "'zit diff --semantic' suppressing pure format/comment/rename noise (working tree by default, or "
    "rev_a..rev_b, version, or branch; optional path and brief=true); 'blame' runs 'zit blame "
    "--semantic' for noise-free per-line provenance of path (optional version/limit), or with both "
    "rev_a and rev_b runs 'zit alpha blame --json' to classify changes as UNTOUCHED, NOISE, "
    "LITERAL/CALLEE, or STRUCTURAL_LOGIC; 'log' walks path history newest-first with semantic classes "
    "(JSON; set no_noise=true to skip pure format/comment/rename commits).\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"action\":{\"type\":\"string\",\"enum\":[\"index\",\"locate\",\"slice\",\"blame\",\"log\",\"diff\"],\"description\":\"Subcommand "
    "to run\"},"
    "\"target\":{\"type\":\"string\",\"description\":\"alpha_hash prefix or file/leaf path (for locate or slice)\"},"
    "\"path\":{\"type\":\"string\",\"description\":\"File or directory path (required for blame/log; optional filter for diff; or target file for slice)\"},"
    "\"hash\":{\"type\":\"string\",\"description\":\"alpha_hash prefix (alias for target in slice)\"},"
    "\"symbol\":{\"type\":\"string\",\"description\":\"Symbol or leaf path (alias for target in slice)\"},"
    "\"line\":{\"type\":\"integer\",\"description\":\"1-based target line number inside path (optional for slice)\"},"
    "\"include_headers\":{\"type\":\"boolean\",\"description\":\"Include compact read-only file-header closure per touched file (for slice; default true)\"},"
    "\"rev_a\":{\"type\":\"string\",\"description\":\"Base check-in selector (for diff --from or pairwise alpha blame)\"},"
    "\"rev_b\":{\"type\":\"string\",\"description\":\"Target check-in selector (for diff --to or pairwise alpha blame)\"},"
    "\"version\":{\"type\":\"string\",\"description\":\"Optional check-in selector (for index, locate, slice, blame, or diff --checkin)\"},"
    "\"branch\":{\"type\":\"string\",\"description\":\"Optional branch selector (for diff --branch)\"},"
    "\"under\":{\"type\":\"string\",\"description\":\"Restrict indexing or slicing to paths under this prefix\"},"
    "\"repo\":{\"type\":\"string\",\"description\":\"Optional repository directory or .zit path (-R)\"},"
    "\"lang\":{\"type\":\"string\",\"enum\":[\"zig\",\"c\"],\"description\":\"Override inferred language for pairwise blame, log, or slice headers\"},"
    "\"clones\":{\"type\":\"boolean\",\"description\":\"List top clone groups instead of one target (for locate)\"},"
    "\"no_noise\":{\"type\":\"boolean\",\"description\":\"Omit NOISE commits (for log)\"},"
    "\"brief\":{\"type\":\"boolean\",\"description\":\"Name-status output only, skipping noise-only files (for diff)\"},"
    "\"limit\":{\"type\":\"integer\",\"description\":\"Maximum matches, clone groups, log entries, or blame versions\"}"
    "},\"required\":[\"action\"]}}";

static char *alpha_fmt(int *is_error, const char *fmt, ...) {
    va_list ap;
    int n;
    char *out;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0 || !(out = malloc((size_t)n + 1))) {
        return NULL;
    }
    va_start(ap, fmt);
    (void)vsnprintf(out, (size_t)n + 1, fmt, ap);
    va_end(ap);
    *is_error = 1;
    return out;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int oom;
} alpha_buf;

static void ab_free(alpha_buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static int ab_reserve(alpha_buf *b, size_t extra) {
    size_t need, cap;
    char *p;
    if (b->oom) {
        return -1;
    }
    if (extra > SIZE_MAX - b->len - 1) {
        b->oom = 1;
        return -1;
    }
    need = b->len + extra + 1;
    if (need <= b->cap) {
        return 0;
    }
    cap = b->cap ? b->cap : 256u;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    p = realloc(b->data, cap);
    if (!p) {
        b->oom = 1;
        return -1;
    }
    b->data = p;
    b->cap = cap;
    return 0;
}

static void ab_append(alpha_buf *b, const char *s, size_t n) {
    if (n == 0 || ab_reserve(b, n) != 0) {
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void ab_adds(alpha_buf *b, const char *s) {
    ab_append(b, s, strlen(s));
}

static void ab_addc(alpha_buf *b, char c) {
    ab_append(b, &c, 1);
}

static void ab_addf(alpha_buf *b, const char *fmt, ...) {
    va_list ap;
    int n;
    if (b->oom) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0 || ab_reserve(b, (size_t)n) != 0) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

static char *alpha_json_str(sqlite3 *db, const char *input, const char *path) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, input, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_TEXT) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

static int alpha_json_bool_def(sqlite3 *db, const char *input, const char *path, int fallback) {
    sqlite3_stmt *q = NULL;
    int val = fallback;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, input, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_INTEGER) {
            val = sqlite3_column_int(q, 0) != 0;
        }
    }
    sqlite3_finalize(q);
    return val;
}

static int alpha_json_bool(sqlite3 *db, const char *input, const char *path) {
    return alpha_json_bool_def(db, input, path, 0);
}

static long alpha_json_int(sqlite3 *db, const char *input, const char *path, long fallback) {
    sqlite3_stmt *q = NULL;
    long val = fallback;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, input, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_INTEGER) {
            val = (long)sqlite3_column_int64(q, 0);
        }
    }
    sqlite3_finalize(q);
    return val;
}

/* Returns 0 when absent or a positive integer; -1 when present with a non-positive or non-int value. */
static int alpha_json_opt_pos_int(sqlite3 *db, const char *input, const char *path, int *present, long *out) {
    sqlite3_stmt *q = NULL;
    int rc = 0;
    *present = 0;
    *out = 0;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, input, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            int t = sqlite3_column_type(q, 0);
            if (t == SQLITE_INTEGER) {
                long v = (long)sqlite3_column_int64(q, 0);
                *present = 1;
                *out = v;
                if (v < 1) {
                    rc = -1;
                }
            } else if (t != SQLITE_NULL) {
                *present = 1;
                rc = -1;
            }
        }
    }
    sqlite3_finalize(q);
    return rc;
}

static char *alpha_read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    size_t cap = 4096, len = 0;
    char *buf;
    if (!f) {
        return NULL;
    }
    buf = malloc(cap);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    for (;;) {
        size_t n = fread(buf + len, 1, cap - len - 1, f);
        len += n;
        if (n == 0) {
            break;
        }
        if (cap - len <= 1) {
            size_t next = cap * 2;
            char *p;
            if (next > (4u << 20)) {
                break;
            }
            p = realloc(buf, next);
            if (!p) {
                free(buf);
                fclose(f);
                return NULL;
            }
            buf = p;
            cap = next;
        }
    }
    fclose(f);
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static int alpha_semantic_unsupported(const char *out) {
    if (!out || !strstr(out, "--semantic")) {
        return 0;
    }
    return strstr(out, "unknown option") != NULL || strstr(out, "unrecognized option") != NULL ||
           strstr(out, "invalid option") != NULL;
}

/* ---- Safe repo-relative path validation ------------------------------------------------------- */

static int alpha_relpath_safe(const char *rel) {
    const char *p = rel;
    if (!rel || !*rel || rel[0] == '/') {
        return 0;
    }
    while (*p) {
        const char *seg = p;
        size_t slen = 0;
        while (*p && *p != '/') {
            if (*p == '\\') {
                return 0;
            }
            p++;
            slen++;
        }
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            return 0;
        }
        if (*p == '/') {
            p++;
        }
    }
    return 1;
}

/* Resolves `rel` under `root` and verifies the canonical target is a regular file strictly inside
 * `root` (blocking both lexical `..` segments and symlinks escaping `root`).
 * Returns 0 on success (*out_real is malloc'd), -1 on unsafe/escaping path, -2 on missing/unreadable. */
static int alpha_safe_repo_path(const char *root, const char *rel, char **out_real) {
    char *root_real = NULL, *cand = NULL, *file_real = NULL;
    size_t rlen, clen;
    struct stat st;
    *out_real = NULL;
    if (!alpha_relpath_safe(rel)) {
        return -1;
    }
    root_real = realpath(root && *root ? root : ".", NULL);
    if (!root_real) {
        return -2;
    }
    rlen = strlen(root_real);
    clen = rlen + 1 + strlen(rel) + 1;
    cand = malloc(clen);
    if (!cand) {
        free(root_real);
        return -2;
    }
    (void)snprintf(cand, clen, "%s/%s", root_real, rel);
    file_real = realpath(cand, NULL);
    free(cand);
    if (!file_real) {
        free(root_real);
        return -2;
    }
    if (rlen == 1 && root_real[0] == '/') {
        if (file_real[0] != '/') {
            free(root_real);
            free(file_real);
            return -1;
        }
    } else if (strncmp(file_real, root_real, rlen) != 0 || file_real[rlen] != '/') {
        free(root_real);
        free(file_real);
        return -1;
    }
    free(root_real);
    if (stat(file_real, &st) != 0 || !S_ISREG(st.st_mode)) {
        free(file_real);
        return -2;
    }
    *out_real = file_real;
    return 0;
}

/* ---- Read-only file-header closure extraction (C/H and Zig) ---------------------------------- */

typedef enum {
    ALPHA_LANG_NONE = 0,
    ALPHA_LANG_C = 1,
    ALPHA_LANG_ZIG = 2
} alpha_lang_e;

static alpha_lang_e alpha_detect_lang(const char *path, const char *override) {
    const char *dot;
    if (override && *override) {
        if (strcmp(override, "zig") == 0) {
            return ALPHA_LANG_ZIG;
        }
        if (strcmp(override, "c") == 0) {
            return ALPHA_LANG_C;
        }
    }
    if (!path) {
        return ALPHA_LANG_NONE;
    }
    dot = strrchr(path, '.');
    if (!dot) {
        return ALPHA_LANG_NONE;
    }
    if (strcmp(dot, ".zig") == 0) {
        return ALPHA_LANG_ZIG;
    }
    if (strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0 || strcmp(dot, ".cc") == 0 ||
        strcmp(dot, ".cpp") == 0 || strcmp(dot, ".cxx") == 0 || strcmp(dot, ".hh") == 0 ||
        strcmp(dot, ".hpp") == 0 || strcmp(dot, ".m") == 0 || strcmp(dot, ".mm") == 0 ||
        strcmp(dot, ".inc") == 0) {
        return ALPHA_LANG_C;
    }
    return ALPHA_LANG_NONE;
}

/* Appends one trimmed header item while keeping the per-file closure <= ALPHA_HEADER_MAX_BYTES.
 * Returns 1 to keep scanning, 0 once capped. */
static int alpha_hdr_append_item(alpha_buf *out, const char *s, size_t n, int *truncated) {
    static const char trunc_note[] = "... [header truncated at 4096 bytes]\n";
    while (n > 0 && (s[0] == '\n' || s[0] == '\r')) {
        s++;
        n--;
    }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        n--;
    }
    if (n == 0) {
        return 1;
    }
    if (out->len + n + 1 > ALPHA_HEADER_MAX_BYTES) {
        if (!*truncated) {
            *truncated = 1;
            ab_adds(out, trunc_note);
        }
        return 0;
    }
    ab_append(out, s, n);
    ab_addc(out, '\n');
    return 1;
}

static size_t c_skip_ws_comments(const char *s, size_t len, size_t pos) {
    while (pos < len) {
        if (isspace((unsigned char)s[pos])) {
            pos++;
        } else if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '/') {
            pos += 2;
            while (pos < len && s[pos] != '\n') {
                pos++;
            }
        } else if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '*') {
            pos += 2;
            while (pos + 1 < len && !(s[pos] == '*' && s[pos + 1] == '/')) {
                pos++;
            }
            pos = (pos + 1 < len) ? pos + 2 : len;
        } else {
            break;
        }
    }
    return pos;
}

static size_t c_skip_string(const char *s, size_t len, size_t pos) {
    char quote = s[pos++];
    while (pos < len) {
        if (s[pos] == '\\' && pos + 1 < len) {
            pos += 2;
        } else if (s[pos] == quote) {
            return pos + 1;
        } else {
            pos++;
        }
    }
    return len;
}

static size_t c_skip_pp_line(const char *s, size_t len, size_t pos) {
    while (pos < len) {
        if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '*') {
            pos += 2;
            while (pos + 1 < len && !(s[pos] == '*' && s[pos + 1] == '/')) {
                pos++;
            }
            pos = (pos + 1 < len) ? pos + 2 : len;
        } else if (s[pos] == '\\') {
            if (pos + 1 < len && s[pos + 1] == '\n') {
                pos += 2;
            } else if (pos + 2 < len && s[pos + 1] == '\r' && s[pos + 2] == '\n') {
                pos += 3;
            } else {
                pos++;
            }
        } else if (s[pos] == '\n') {
            return pos + 1;
        } else {
            pos++;
        }
    }
    return len;
}

static int c_words_have(char words[][16], int nwords, const char *w) {
    int i;
    for (i = 0; i < nwords; i++) {
        if (strcmp(words[i], w) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Extracts C/H top-level #include, #define, typedef, struct/enum/union declarations, and
 * static const / extern / const globals while cleanly skipping all function bodies. */
static void alpha_extract_c_headers(const char *s, size_t len, alpha_buf *out) {
    size_t pos = 0;
    int truncated = 0;
    while (pos < len && !truncated && !out->oom) {
        size_t prev = pos;
        pos = c_skip_ws_comments(s, len, pos);
        if (pos >= len) {
            break;
        }
        if (s[pos] == '#') {
            size_t pp_start = pos, kw_start, kw_len, pp_end;
            pos++;
            while (pos < len && (s[pos] == ' ' || s[pos] == '\t')) {
                pos++;
            }
            kw_start = pos;
            while (pos < len && (isalnum((unsigned char)s[pos]) || s[pos] == '_')) {
                pos++;
            }
            kw_len = pos - kw_start;
            pp_end = c_skip_pp_line(s, len, pos);
            if ((kw_len == 7 && memcmp(s + kw_start, "include", 7) == 0) ||
                (kw_len == 6 && memcmp(s + kw_start, "define", 6) == 0)) {
                if (!alpha_hdr_append_item(out, s + pp_start, pp_end - pp_start, &truncated)) {
                    break;
                }
            }
            pos = pp_end;
            continue;
        }
        if (s[pos] == ';') {
            pos++;
            continue;
        }
        {
            size_t decl_start = pos;
            int brace_depth = 0, paren_depth = 0, nwords = 0;
            int seen_eq_top = 0, seen_paren_before_eq = 0, seen_brace = 0, is_func = 0, ended_semi = 0;
            char words[4][16];
            char last_sig = 0;
            while (pos < len) {
                size_t step_prev = pos;
                pos = c_skip_ws_comments(s, len, pos);
                if (pos >= len) {
                    break;
                }
                if (s[pos] == '#') {
                    pos = c_skip_pp_line(s, len, pos);
                    continue;
                }
                if (s[pos] == '"' || s[pos] == '\'') {
                    pos = c_skip_string(s, len, pos);
                    last_sig = 's';
                    continue;
                }
                if (isalpha((unsigned char)s[pos]) || s[pos] == '_') {
                    size_t wstart = pos, wlen;
                    while (pos < len && (isalnum((unsigned char)s[pos]) || s[pos] == '_')) {
                        pos++;
                    }
                    wlen = pos - wstart;
                    if (brace_depth == 0 && paren_depth == 0 && !seen_eq_top && !seen_brace && nwords < 4) {
                        size_t copy = wlen < 15 ? wlen : 15;
                        memcpy(words[nwords], s + wstart, copy);
                        words[nwords][copy] = '\0';
                        nwords++;
                    }
                    last_sig = 'a';
                    continue;
                }
                if (s[pos] == '(') {
                    if (brace_depth == 0 && !seen_eq_top && !seen_brace) {
                        seen_paren_before_eq = 1;
                    }
                    paren_depth++;
                    last_sig = '(';
                    pos++;
                } else if (s[pos] == ')') {
                    if (paren_depth > 0) {
                        paren_depth--;
                    }
                    last_sig = ')';
                    pos++;
                } else if (s[pos] == '=') {
                    if (brace_depth == 0 && paren_depth == 0 && !seen_brace) {
                        seen_eq_top = 1;
                    }
                    last_sig = '=';
                    pos++;
                } else if (s[pos] == '{') {
                    if (brace_depth == 0) {
                        int is_typedef = nwords >= 1 && strcmp(words[0], "typedef") == 0;
                        if (!is_typedef && last_sig == ')' && !seen_eq_top) {
                            is_func = 1;
                        }
                        seen_brace = 1;
                    }
                    brace_depth++;
                    last_sig = '{';
                    pos++;
                } else if (s[pos] == '}') {
                    if (brace_depth > 0) {
                        brace_depth--;
                        if (brace_depth == 0 && is_func) {
                            pos++;
                            break;
                        }
                    }
                    last_sig = '}';
                    pos++;
                } else if (s[pos] == ';') {
                    if (brace_depth == 0) {
                        ended_semi = 1;
                        pos++;
                        break;
                    }
                    last_sig = ';';
                    pos++;
                } else {
                    last_sig = s[pos];
                    pos++;
                }
                if (pos == step_prev) {
                    pos++;
                }
            }
            if (!is_func && ended_semi && nwords > 0) {
                int is_typedef = strcmp(words[0], "typedef") == 0;
                int is_extern = c_words_have(words, nwords, "extern");
                int is_static = c_words_have(words, nwords, "static");
                int is_const = c_words_have(words, nwords, "const");
                int is_tag = strcmp(words[0], "struct") == 0 || strcmp(words[0], "enum") == 0 ||
                             strcmp(words[0], "union") == 0;
                int keep = is_typedef || is_extern || (is_tag && (seen_brace || !seen_paren_before_eq)) ||
                           (is_static && is_const && !seen_paren_before_eq) ||
                           (is_const && !seen_paren_before_eq);
                if (keep) {
                    if (!alpha_hdr_append_item(out, s + decl_start, pos - decl_start, &truncated)) {
                        break;
                    }
                }
            }
        }
        if (pos == prev) {
            pos++;
        }
    }
}

/* ---- Zig header closure extractor ------------------------------------------------------------ */

static size_t zig_skip_ws_comments(const char *s, size_t len, size_t pos) {
    while (pos < len) {
        if (isspace((unsigned char)s[pos])) {
            pos++;
        } else if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '/') {
            pos += 2;
            while (pos < len && s[pos] != '\n') {
                pos++;
            }
        } else {
            break;
        }
    }
    return pos;
}

static size_t zig_skip_string(const char *s, size_t len, size_t pos) {
    if (pos + 1 < len && s[pos] == '\\' && s[pos + 1] == '\\') {
        while (pos < len && s[pos] != '\n') {
            pos++;
        }
        return pos;
    }
    if (pos + 1 < len && s[pos] == '@' && s[pos + 1] == '"') {
        pos += 2;
        while (pos < len) {
            if (s[pos] == '\\' && pos + 1 < len) {
                pos += 2;
            } else if (s[pos] == '"') {
                return pos + 1;
            } else {
                pos++;
            }
        }
        return len;
    }
    return c_skip_string(s, len, pos);
}

static size_t zig_read_word(const char *s, size_t len, size_t pos, char *buf, size_t cap) {
    size_t start = pos, wlen, copy;
    if (pos < len && s[pos] == '@') {
        pos++;
    }
    while (pos < len && (isalnum((unsigned char)s[pos]) || s[pos] == '_')) {
        pos++;
    }
    wlen = pos - start;
    copy = wlen < cap - 1 ? wlen : cap - 1;
    memcpy(buf, s + start, copy);
    buf[copy] = '\0';
    return pos;
}

static size_t zig_skip_brace_block(const char *s, size_t len, size_t pos) {
    int depth = 0;
    while (pos < len) {
        if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '/') {
            pos += 2;
            while (pos < len && s[pos] != '\n') {
                pos++;
            }
        } else if (s[pos] == '"' || s[pos] == '\'' ||
                   (pos + 1 < len && ((s[pos] == '\\' && s[pos + 1] == '\\') || (s[pos] == '@' && s[pos + 1] == '"')))) {
            pos = zig_skip_string(s, len, pos);
        } else if (s[pos] == '{') {
            depth++;
            pos++;
        } else if (s[pos] == '}') {
            pos++;
            if (depth > 0) {
                depth--;
            }
            if (depth == 0) {
                return pos;
            }
        } else {
            pos++;
        }
    }
    return len;
}

typedef enum {
    ZIG_MEM_OTHER = 0,
    ZIG_MEM_DECL = 1,
    ZIG_MEM_IMPORT = 2,
    ZIG_MEM_FN = 3,
    ZIG_MEM_TEST = 4,
    ZIG_MEM_COMPTIME = 5
} zig_mem_e;

static zig_mem_e zig_classify_member(const char *s, size_t len, size_t pos) {
    char w[24];
    int steps;
    for (steps = 0; steps < 6; steps++) {
        size_t next;
        pos = zig_skip_ws_comments(s, len, pos);
        if (pos >= len) {
            return ZIG_MEM_OTHER;
        }
        if (!(isalpha((unsigned char)s[pos]) || s[pos] == '_' || s[pos] == '@')) {
            return ZIG_MEM_OTHER;
        }
        next = zig_read_word(s, len, pos, w, sizeof w);
        if (next == pos) {
            return ZIG_MEM_OTHER;
        }
        pos = next;
        if (strcmp(w, "pub") == 0 || strcmp(w, "export") == 0 || strcmp(w, "inline") == 0 ||
            strcmp(w, "noinline") == 0 || strcmp(w, "threadlocal") == 0 || strcmp(w, "allowzero") == 0) {
            continue;
        }
        if (strcmp(w, "extern") == 0) {
            size_t p2 = zig_skip_ws_comments(s, len, pos);
            if (p2 < len && s[p2] == '"') {
                pos = zig_skip_string(s, len, p2);
            }
            continue;
        }
        if (strcmp(w, "fn") == 0) {
            return ZIG_MEM_FN;
        }
        if (strcmp(w, "test") == 0) {
            return ZIG_MEM_TEST;
        }
        if (strcmp(w, "comptime") == 0) {
            return ZIG_MEM_COMPTIME;
        }
        if (strcmp(w, "const") == 0 || strcmp(w, "var") == 0) {
            return ZIG_MEM_DECL;
        }
        if (strcmp(w, "usingnamespace") == 0 || strcmp(w, "@import") == 0) {
            return ZIG_MEM_IMPORT;
        }
        return ZIG_MEM_OTHER;
    }
    return ZIG_MEM_OTHER;
}

static size_t zig_skip_fn_or_block(const char *s, size_t len, size_t pos) {
    int paren = 0;
    while (pos < len) {
        size_t prev = pos;
        if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '/') {
            pos += 2;
            while (pos < len && s[pos] != '\n') {
                pos++;
            }
        } else if (s[pos] == '"' || s[pos] == '\'' ||
                   (pos + 1 < len && ((s[pos] == '\\' && s[pos + 1] == '\\') || (s[pos] == '@' && s[pos + 1] == '"')))) {
            pos = zig_skip_string(s, len, pos);
        } else if (s[pos] == '(') {
            paren++;
            pos++;
        } else if (s[pos] == ')') {
            if (paren > 0) {
                paren--;
            }
            pos++;
        } else if (paren == 0 && s[pos] == '{') {
            return zig_skip_brace_block(s, len, pos);
        } else if (paren == 0 && s[pos] == ';') {
            return pos + 1;
        } else {
            pos++;
        }
        if (pos == prev) {
            pos++;
        }
    }
    return len;
}

static size_t zig_scan_decl_end(const char *s, size_t len, size_t pos) {
    int depth = 0;
    while (pos < len) {
        size_t prev = pos;
        if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '/') {
            pos += 2;
            while (pos < len && s[pos] != '\n') {
                pos++;
            }
        } else if (s[pos] == '"' || s[pos] == '\'' ||
                   (pos + 1 < len && ((s[pos] == '\\' && s[pos + 1] == '\\') || (s[pos] == '@' && s[pos + 1] == '"')))) {
            pos = zig_skip_string(s, len, pos);
        } else if (s[pos] == '{') {
            depth++;
            pos++;
        } else if (s[pos] == '}') {
            if (depth > 0) {
                depth--;
            }
            pos++;
        } else if (depth == 0 && s[pos] == ';') {
            return pos + 1;
        } else {
            pos++;
        }
        if (pos == prev) {
            pos++;
        }
    }
    return len;
}

static void zig_trim_trailing_hws(alpha_buf *dst) {
    while (dst->len > 0 && (dst->data[dst->len - 1] == ' ' || dst->data[dst->len - 1] == '\t')) {
        dst->len--;
        dst->data[dst->len] = '\0';
    }
}

/* Copies a Zig const/var declaration [start, end) while stripping fn/test/comptime methods from
 * any struct/enum/union container body so unrelated method bodies never leak into headers. */
static void zig_copy_decl_no_fns(const char *s, size_t start, size_t end, alpha_buf *dst, int depth);

static size_t zig_copy_container_body(const char *s, size_t pos, size_t end, alpha_buf *dst, int depth) {
    ab_addc(dst, '{');
    pos++; /* past '{' */
    while (pos < end && !dst->oom) {
        size_t ws_start = pos, next;
        zig_mem_e kind;
        while (pos < end && isspace((unsigned char)s[pos])) {
            pos++;
        }
        if (pos < end && s[pos] == '}') {
            /* Collapse extra blank lines before closing brace. */
            if (pos > ws_start) {
                int has_nl = memchr(s + ws_start, '\n', pos - ws_start) != NULL;
                if (has_nl) {
                    size_t last_nl = pos;
                    while (last_nl > ws_start && s[last_nl - 1] != '\n') {
                        last_nl--;
                    }
                    if (dst->len > 0 && dst->data[dst->len - 1] != '\n') {
                        ab_addc(dst, '\n');
                    }
                    ab_append(dst, s + last_nl, pos - last_nl);
                } else {
                    ab_append(dst, s + ws_start, pos - ws_start);
                }
            }
            ab_addc(dst, '}');
            return pos + 1;
        }
        if (pos >= end) {
            break;
        }
        if (pos + 1 < end && s[pos] == '/' && s[pos + 1] == '/') {
            while (pos < end && s[pos] != '\n') {
                pos++;
            }
            continue;
        }
        kind = zig_classify_member(s, end, pos);
        if (kind == ZIG_MEM_FN || kind == ZIG_MEM_TEST || kind == ZIG_MEM_COMPTIME) {
            zig_trim_trailing_hws(dst);
            pos = zig_skip_fn_or_block(s, end, pos);
            continue;
        }
        /* Keep whitespace/indentation before kept member (at most one newline). */
        if (pos > ws_start) {
            int has_nl = memchr(s + ws_start, '\n', pos - ws_start) != NULL;
            if (has_nl) {
                size_t last_nl = pos;
                while (last_nl > ws_start && s[last_nl - 1] != '\n') {
                    last_nl--;
                }
                if (dst->len > 0 && dst->data[dst->len - 1] != '\n') {
                    ab_addc(dst, '\n');
                }
                ab_append(dst, s + last_nl, pos - last_nl);
            } else {
                ab_append(dst, s + ws_start, pos - ws_start);
            }
        }
        if (kind == ZIG_MEM_DECL || kind == ZIG_MEM_IMPORT) {
            next = zig_scan_decl_end(s, end, pos);
            zig_copy_decl_no_fns(s, pos, next, dst, depth + 1);
            pos = next;
        } else {
            /* Field or enum/union variant: copy until ',' or '}' at relative depth 0. */
            size_t fstart = pos;
            int bd = 0, pd = 0;
            while (pos < end) {
                size_t step_prev = pos;
                if (pos + 1 < end && s[pos] == '/' && s[pos + 1] == '/') {
                    pos += 2;
                    while (pos < end && s[pos] != '\n') {
                        pos++;
                    }
                } else if (s[pos] == '"' || s[pos] == '\'' ||
                           (pos + 1 < end && ((s[pos] == '\\' && s[pos + 1] == '\\') || (s[pos] == '@' && s[pos + 1] == '"')))) {
                    pos = zig_skip_string(s, end, pos);
                } else if (s[pos] == '{') {
                    bd++;
                    pos++;
                } else if (s[pos] == '}') {
                    if (bd == 0) {
                        break;
                    }
                    bd--;
                    pos++;
                } else if (s[pos] == '(') {
                    pd++;
                    pos++;
                } else if (s[pos] == ')') {
                    if (pd > 0) {
                        pd--;
                    }
                    pos++;
                } else if (bd == 0 && pd == 0 && (s[pos] == ',' || s[pos] == ';')) {
                    pos++;
                    break;
                } else {
                    pos++;
                }
                if (pos == step_prev) {
                    pos++;
                }
            }
            ab_append(dst, s + fstart, pos - fstart);
        }
    }
    return pos;
}

static void zig_copy_decl_no_fns(const char *s, size_t start, size_t end, alpha_buf *dst, int depth) {
    size_t pos = start;
    int saw_container = 0;
    while (pos < end && !dst->oom) {
        size_t prev = pos;
        if (pos + 1 < end && s[pos] == '/' && s[pos + 1] == '/') {
            size_t cstart = pos;
            pos += 2;
            while (pos < end && s[pos] != '\n') {
                pos++;
            }
            ab_append(dst, s + cstart, pos - cstart);
        } else if (s[pos] == '"' || s[pos] == '\'' ||
                   (pos + 1 < end && ((s[pos] == '\\' && s[pos + 1] == '\\') || (s[pos] == '@' && s[pos + 1] == '"')))) {
            size_t sstart = pos;
            pos = zig_skip_string(s, end, pos);
            ab_append(dst, s + sstart, pos - sstart);
        } else if (isalpha((unsigned char)s[pos]) || s[pos] == '_' || s[pos] == '@') {
            char w[24];
            size_t wstart = pos;
            pos = zig_read_word(s, end, pos, w, sizeof w);
            if (strcmp(w, "struct") == 0 || strcmp(w, "enum") == 0 || strcmp(w, "union") == 0) {
                saw_container = 1;
            }
            ab_append(dst, s + wstart, pos - wstart);
        } else if (s[pos] == '{' && saw_container && depth < 8) {
            saw_container = 0;
            pos = zig_copy_container_body(s, pos, end, dst, depth);
        } else {
            if (s[pos] == ';' || s[pos] == '=') {
                saw_container = 0;
            }
            ab_addc(dst, s[pos]);
            pos++;
        }
        if (pos == prev) {
            pos++;
        }
    }
}

/* Extracts Zig top-level @import, const/var, pub const/pub var, and struct/enum/union
 * declarations while cleanly skipping all top-level functions and container methods. */
static void alpha_extract_zig_headers(const char *s, size_t len, alpha_buf *out) {
    size_t pos = 0;
    int truncated = 0;
    while (pos < len && !truncated && !out->oom) {
        size_t prev = pos;
        zig_mem_e kind;
        pos = zig_skip_ws_comments(s, len, pos);
        if (pos >= len) {
            break;
        }
        kind = zig_classify_member(s, len, pos);
        if (kind == ZIG_MEM_FN || kind == ZIG_MEM_TEST || kind == ZIG_MEM_COMPTIME) {
            pos = zig_skip_fn_or_block(s, len, pos);
        } else if (kind == ZIG_MEM_DECL || kind == ZIG_MEM_IMPORT) {
            size_t dstart = pos;
            size_t dend = zig_scan_decl_end(s, len, pos);
            alpha_buf cleaned = {0};
            zig_copy_decl_no_fns(s, dstart, dend, &cleaned, 0);
            if (cleaned.oom) {
                out->oom = 1;
            } else if (cleaned.data) {
                if (!alpha_hdr_append_item(out, cleaned.data, cleaned.len, &truncated)) {
                    ab_free(&cleaned);
                    break;
                }
            }
            ab_free(&cleaned);
            pos = dend;
        } else {
            /* Top-level file-as-struct field or unknown token: skip past ',' / ';' / '{...}'. */
            int bd = 0;
            while (pos < len) {
                size_t step_prev = pos;
                if (pos + 1 < len && s[pos] == '/' && s[pos + 1] == '/') {
                    pos += 2;
                    while (pos < len && s[pos] != '\n') {
                        pos++;
                    }
                } else if (s[pos] == '"' || s[pos] == '\'' ||
                           (pos + 1 < len && ((s[pos] == '\\' && s[pos + 1] == '\\') || (s[pos] == '@' && s[pos + 1] == '"')))) {
                    pos = zig_skip_string(s, len, pos);
                } else if (s[pos] == '{') {
                    bd++;
                    pos++;
                } else if (s[pos] == '}') {
                    if (bd > 0) {
                        bd--;
                    }
                    pos++;
                    if (bd == 0) {
                        break;
                    }
                } else if (bd == 0 && (s[pos] == ',' || s[pos] == ';')) {
                    pos++;
                    break;
                } else {
                    pos++;
                }
                if (pos == step_prev) {
                    pos++;
                }
            }
        }
        if (pos == prev) {
            pos++;
        }
    }
}

static void alpha_extract_headers(alpha_lang_e lang, const char *s, size_t len, alpha_buf *out) {
    if (lang == ALPHA_LANG_C) {
        alpha_extract_c_headers(s, len, out);
    } else if (lang == ALPHA_LANG_ZIG) {
        alpha_extract_zig_headers(s, len, out);
    }
}

/* ---- Sparse declaration slice formatter ------------------------------------------------------ */

typedef struct {
    char *path;
    long start_line;
    long end_line;
    char *kind;
    char *alpha_hash;
} alpha_site;

static void alpha_sites_free(alpha_site *sites, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        free(sites[i].path);
        free(sites[i].kind);
        free(sites[i].alpha_hash);
    }
    free(sites);
}

static uint64_t alpha_hash_str(const char *s) {
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t alpha_hash_range(long start_line, long end_line) {
    uint64_t h = (uint64_t)start_line * 0x9e3779b97f4a7c15ull ^ (uint64_t)end_line;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    return h ^ (h >> 31);
}

static size_t alpha_pow2_cap(size_t n) {
    size_t cap = 16u;
    if (n > SIZE_MAX / 4u) {
        return 0;
    }
    size_t need = n * 2u;
    while (cap < need) {
        cap *= 2u;
    }
    return cap;
}

/* Builds a 1-based line-offset table `offs[0..nlines]` for `data` in a single memchr pass so
 * multiple slices from the same file extract in O(1) instead of rescanning from byte 0. */
static int alpha_build_lines(const char *data, size_t len, size_t **offs_io, size_t *cap_io, size_t *nlines_out) {
    size_t *offs = *offs_io;
    size_t cap = *cap_io;
    size_t n = 0, pos = 0;
    if (cap < 2u) {
        size_t ncap = 64u;
        size_t *p = realloc(offs, ncap * sizeof *p);
        if (!p) {
            return -1;
        }
        offs = p;
        cap = ncap;
    }
    offs[0] = 0;
    while (pos < len) {
        const char *nl = memchr(data + pos, '\n', len - pos);
        size_t end = nl ? (size_t)(nl - data) + 1u : len;
        if (n + 2u > cap) {
            if (cap > SIZE_MAX / (2u * sizeof *offs)) {
                *offs_io = offs;
                *cap_io = cap;
                return -1;
            }
            size_t ncap = cap * 2u;
            size_t *p = realloc(offs, ncap * sizeof *p);
            if (!p) {
                *offs_io = offs;
                *cap_io = cap;
                return -1;
            }
            offs = p;
            cap = ncap;
        }
        offs[++n] = end;
        pos = end;
    }
    if (len == 0) {
        offs[1] = 0;
        n = 1;
    }
    *offs_io = offs;
    *cap_io = cap;
    *nlines_out = n;
    return 0;
}

/* Extracts 1-based inclusive line range [start_line, end_line] using `offs[0..nlines]`. Returns 0
 * on success, -1 if start_line is past EOF or invalid. */
static int alpha_extract_lines(const char *data, const size_t *offs, size_t nlines, long start_line, long end_line,
                               alpha_buf *out) {
    if (start_line < 1 || end_line < start_line || (size_t)start_line > nlines) {
        return -1;
    }
    size_t sidx = (size_t)(start_line - 1);
    size_t eidx = (size_t)end_line > nlines ? nlines : (size_t)end_line;
    size_t sel_start = offs[sidx];
    size_t sel_end = offs[eidx];
    ab_append(out, data + sel_start, sel_end - sel_start);
    if (sel_end == sel_start || data[sel_end - 1] != '\n') {
        ab_addc(out, '\n');
    }
    return 0;
}

static int alpha_is_dir(const char *p) {
    struct stat st;
    return p && *p && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Parses `zit alpha locate --json` output, reads only matched declaration line ranges from disk
 * (with optional read-only file-header closure per touched file), and returns the formatted slice. */
static char *alpha_format_slice(const char *locate_json, const char *slice_target, const char *query_path,
                                int has_line, long line_val, int include_headers, const char *base_root,
                                const char *lang_override, int *is_error) {
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    alpha_site *sites = NULL;
    size_t nsites = 0, cap = 0, i, j, nfiles = 0;
    const char **files = NULL;
    alpha_buf out = {0};
    char *res = NULL;
    int valid_json = 0;
    const char *first_hash = NULL;

    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        if (db) {
            sqlite3_close(db);
        }
        return alpha_fmt(is_error, "alpha: out of memory");
    }

    if (sqlite3_prepare_v2(db, "SELECT json_valid(?1)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, locate_json, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            valid_json = sqlite3_column_int(q, 0) != 0;
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (!valid_json) {
        sqlite3_close(db);
        return alpha_fmt(is_error, "alpha: slice expected JSON from zit alpha locate, got: %s",
                         locate_json && *locate_json ? locate_json : "(empty output)");
    }

    if (sqlite3_prepare_v2(
            db,
            "SELECT COALESCE(json_extract(value, '$.path'), json_extract(value, '$.file')), "
            "       json_extract(value, '$.start_line'), "
            "       json_extract(value, '$.end_line'), "
            "       json_extract(value, '$.kind'), "
            "       json_extract(value, '$.alpha_hash') "
            "FROM json_each(?1, '$.sites')",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, locate_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *sp = (const char *)sqlite3_column_text(q, 0);
            long sline = (long)sqlite3_column_int64(q, 1);
            long eline = (long)sqlite3_column_int64(q, 2);
            const char *skind = (const char *)sqlite3_column_text(q, 3);
            const char *shash = (const char *)sqlite3_column_text(q, 4);
            if (!sp || !*sp || sline < 1 || eline < sline) {
                continue;
            }
            if (nsites == cap) {
                size_t next = cap ? cap * 2 : 16u;
                alpha_site *p = realloc(sites, next * sizeof *sites);
                if (!p) {
                    sqlite3_finalize(q);
                    sqlite3_close(db);
                    alpha_sites_free(sites, nsites);
                    return alpha_fmt(is_error, "alpha: out of memory");
                }
                sites = p;
                cap = next;
            }
            sites[nsites].path = strdup(sp);
            sites[nsites].start_line = sline;
            sites[nsites].end_line = eline;
            sites[nsites].kind = skind ? strdup(skind) : NULL;
            sites[nsites].alpha_hash = shash ? strdup(shash) : NULL;
            if (!sites[nsites].path || (skind && !sites[nsites].kind) || (shash && !sites[nsites].alpha_hash)) {
                nsites++;
                sqlite3_finalize(q);
                sqlite3_close(db);
                alpha_sites_free(sites, nsites);
                return alpha_fmt(is_error, "alpha: out of memory");
            }
            nsites++;
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(db);

    if (nsites == 0) {
        alpha_sites_free(sites, nsites);
        return alpha_fmt(is_error, "alpha: slice found 0 matches for '%s'", slice_target);
    }

    /* If line was provided and locate returned multiple distinct alpha_hashes, narrow to the
     * declaration containing that line in query_path (or slice_target) and all its clones. */
    if (has_line && nsites > 1) {
        const char *match_path = (query_path && *query_path) ? query_path : slice_target;
        const char *want_hash = NULL;
        int multi_hash = 0;
        for (i = 1; i < nsites; i++) {
            if (sites[0].alpha_hash && sites[i].alpha_hash &&
                strcmp(sites[0].alpha_hash, sites[i].alpha_hash) != 0) {
                multi_hash = 1;
                break;
            }
        }
        if (multi_hash) {
            for (i = 0; i < nsites; i++) {
                if (sites[i].alpha_hash && strcmp(sites[i].path, match_path) == 0 &&
                    sites[i].start_line <= line_val && line_val <= sites[i].end_line) {
                    want_hash = sites[i].alpha_hash;
                    break;
                }
            }
            if (want_hash) {
                char *keep_hash = strdup(want_hash);
                if (!keep_hash) {
                    alpha_sites_free(sites, nsites);
                    return alpha_fmt(is_error, "alpha: out of memory");
                }
                size_t kept = 0;
                for (i = 0; i < nsites; i++) {
                    if (sites[i].alpha_hash && strcmp(sites[i].alpha_hash, keep_hash) == 0) {
                        sites[kept++] = sites[i];
                    } else {
                        free(sites[i].path);
                        free(sites[i].kind);
                        free(sites[i].alpha_hash);
                    }
                }
                free(keep_hash);
                nsites = kept;
            }
        }
    }

    /* Group sites by unique touched file in first-appearance order in O(nsites). */
    size_t fht_cap = alpha_pow2_cap(nsites);
    size_t *idx_buf = NULL, *fht = NULL, *rht = NULL, *line_offs = NULL;
    size_t rht_cap = 0, line_cap = 0;
    if (fht_cap == 0 || nsites > SIZE_MAX / (4u * sizeof *idx_buf) || fht_cap > SIZE_MAX / sizeof *fht) {
        alpha_sites_free(sites, nsites);
        return alpha_fmt(is_error, "alpha: out of memory");
    }
    files = malloc(nsites * sizeof *files);
    idx_buf = malloc(4u * nsites * sizeof *idx_buf);
    fht = malloc(fht_cap * sizeof *fht);
    if (!files || !idx_buf || !fht) {
        free(files);
        free(idx_buf);
        free(fht);
        alpha_sites_free(sites, nsites);
        return alpha_fmt(is_error, "alpha: out of memory");
    }
    size_t *file_head = idx_buf;
    size_t *file_tail = idx_buf + nsites;
    size_t *file_count = idx_buf + 2u * nsites;
    size_t *site_next = idx_buf + 3u * nsites;
    for (i = 0; i < fht_cap; i++) {
        fht[i] = SIZE_MAX;
    }
    for (i = 0; i < nsites; i++) {
        size_t mask = fht_cap - 1u;
        size_t slot = (size_t)alpha_hash_str(sites[i].path) & mask;
        size_t fidx = SIZE_MAX;
        while (fht[slot] != SIZE_MAX) {
            if (strcmp(files[fht[slot]], sites[i].path) == 0) {
                fidx = fht[slot];
                break;
            }
            slot = (slot + 1u) & mask;
        }
        if (fidx == SIZE_MAX) {
            fidx = nfiles++;
            files[fidx] = sites[i].path;
            file_head[fidx] = i;
            file_tail[fidx] = i;
            file_count[fidx] = 1u;
            fht[slot] = fidx;
        } else {
            site_next[file_tail[fidx]] = i;
            file_tail[fidx] = i;
            file_count[fidx]++;
        }
        site_next[i] = SIZE_MAX;
    }
    free(fht);
    fht = NULL;
    first_hash = sites[0].alpha_hash;

    if (first_hash && *first_hash) {
        ab_addf(&out, "alpha slice: %s (%zu %s across %zu %s, alpha_hash=%s)\n", slice_target, nsites,
                nsites == 1 ? "match" : "matches", nfiles, nfiles == 1 ? "file" : "files", first_hash);
    } else {
        ab_addf(&out, "alpha slice: %s (%zu %s across %zu %s)\n", slice_target, nsites,
                nsites == 1 ? "match" : "matches", nfiles, nfiles == 1 ? "file" : "files");
    }

    for (i = 0; i < nfiles && !out.oom; i++) {
        const char *fpath = files[i];
        char *real_path = NULL;
        char *fdata = NULL;
        size_t flen = 0, nlines = 0;
        int prc = alpha_safe_repo_path(base_root, fpath, &real_path);
        if (prc == -1) {
            res = alpha_fmt(is_error, "alpha: slice refused unsafe path '%s'", fpath);
            goto slice_fail;
        }
        if (prc != 0) {
            res = alpha_fmt(is_error, "alpha: slice cannot read '%s'", fpath);
            goto slice_fail;
        }
        fdata = alpha_read_file(real_path, &flen);
        free(real_path);
        if (!fdata) {
            res = alpha_fmt(is_error, "alpha: slice cannot read '%s': %s", fpath, strerror(errno));
            goto slice_fail;
        }

        if (include_headers) {
            alpha_lang_e lang = alpha_detect_lang(fpath, lang_override);
            if (lang != ALPHA_LANG_NONE) {
                alpha_buf hdr = {0};
                alpha_extract_headers(lang, fdata, flen, &hdr);
                if (hdr.oom) {
                    ab_free(&hdr);
                    free(fdata);
                    out.oom = 1;
                    break;
                }
                if (hdr.len > 0) {
                    ab_addf(&out, "\n[read-only header: %s]\n", fpath);
                    ab_append(&out, hdr.data, hdr.len);
                }
                ab_free(&hdr);
            }
        }

        if (alpha_build_lines(fdata, flen, &line_offs, &line_cap, &nlines) != 0) {
            free(fdata);
            out.oom = 1;
            break;
        }

        size_t use_rht = 0;
        if (file_count[i] > 1u) {
            use_rht = alpha_pow2_cap(file_count[i]);
            if (use_rht == 0 || use_rht > SIZE_MAX / sizeof *rht) {
                free(fdata);
                out.oom = 1;
                break;
            }
            if (use_rht > rht_cap) {
                size_t *p = realloc(rht, use_rht * sizeof *p);
                if (!p) {
                    free(fdata);
                    out.oom = 1;
                    break;
                }
                rht = p;
                rht_cap = use_rht;
            }
            for (size_t k = 0; k < use_rht; k++) {
                rht[k] = SIZE_MAX;
            }
        }

        for (j = file_head[i]; j != SIZE_MAX && !out.oom; j = site_next[j]) {
            if (use_rht) {
                size_t mask = use_rht - 1u;
                size_t slot = (size_t)alpha_hash_range(sites[j].start_line, sites[j].end_line) & mask;
                int dup = 0;
                while (rht[slot] != SIZE_MAX) {
                    size_t prev = rht[slot];
                    if (sites[prev].start_line == sites[j].start_line && sites[prev].end_line == sites[j].end_line) {
                        dup = 1;
                        break;
                    }
                    slot = (slot + 1u) & mask;
                }
                if (dup) {
                    continue;
                }
                rht[slot] = j;
            }
            if (sites[j].kind && *sites[j].kind) {
                ab_addf(&out, "\n=== %s:%ld-%ld (%s) ===\n", fpath, sites[j].start_line, sites[j].end_line,
                        sites[j].kind);
            } else {
                ab_addf(&out, "\n=== %s:%ld-%ld ===\n", fpath, sites[j].start_line, sites[j].end_line);
            }
            if (alpha_extract_lines(fdata, line_offs, nlines, sites[j].start_line, sites[j].end_line, &out) != 0) {
                ab_addf(&out, "[lines %ld-%ld out of range for %s]\n", sites[j].start_line, sites[j].end_line, fpath);
            }
        }
        free(fdata);
    }

    free(line_offs);
    free(rht);
    free(idx_buf);
    free(files);
    alpha_sites_free(sites, nsites);
    if (out.oom || !out.data) {
        ab_free(&out);
        return alpha_fmt(is_error, "alpha: out of memory");
    }
    return out.data;

slice_fail:
    ab_free(&out);
    free(line_offs);
    free(rht);
    free(idx_buf);
    free(files);
    alpha_sites_free(sites, nsites);
    return res;
}

static char *alpha_run(void *state, const char *workspace, const char *tool, const pic_tool_args *args,
                       const pic_tool_hooks *hooks, int *is_error) {
    const pic_platform *plat = pic_platform_get();
    const char *input = (hooks && hooks->input) ? hooks->input : "{}";
    const char *zit_bin = getenv("PIC_ZIT_BIN");
    sqlite3 *db = NULL;
    char *action = NULL, *target = NULL, *path = NULL, *hash = NULL, *symbol = NULL;
    char *rev_a = NULL, *rev_b = NULL;
    char *version = NULL, *branch = NULL, *under = NULL, *repo = NULL, *lang = NULL;
    const char *slice_target = NULL;
    char under_flag[PATH_MAX + 16], lang_flag[32], limit_flag[32];
    char tmp_tpl[PATH_MAX];
    const char *argv[24];
    int argc = 0, fd = -1, status = 0;
    int clones = 0, no_noise = 0, brief = 0, include_headers = 1;
    int is_diff = 0, is_blame = 0, is_slice = 0, is_semantic = 0;
    int has_rev_a = 0, has_rev_b = 0, has_ver = 0, has_branch = 0;
    int has_line = 0, bad_line = 0;
    long limit = 0, line_val = 0;
    char *out = NULL, *res = NULL;
    size_t out_len = 0;
    (void)state;
    (void)tool;
    *is_error = 0;
    if (!hooks || !hooks->started || hooks->started(hooks->ctx, NULL, 0) != 0) {
        return NULL;
    }
    if (args && args->bad_input) {
        return alpha_fmt(is_error, "alpha: %s", args->bad_input);
    }

    if (!zit_bin || !*zit_bin) {
        zit_bin = "zit";
    }
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        if (db) {
            sqlite3_close(db);
        }
        return alpha_fmt(is_error, "alpha: out of memory");
    }
    action = alpha_json_str(db, input, "$.action");
    target = alpha_json_str(db, input, "$.target");
    path = alpha_json_str(db, input, "$.path");
    hash = alpha_json_str(db, input, "$.hash");
    symbol = alpha_json_str(db, input, "$.symbol");
    rev_a = alpha_json_str(db, input, "$.rev_a");
    rev_b = alpha_json_str(db, input, "$.rev_b");
    version = alpha_json_str(db, input, "$.version");
    branch = alpha_json_str(db, input, "$.branch");
    under = alpha_json_str(db, input, "$.under");
    repo = alpha_json_str(db, input, "$.repo");
    lang = alpha_json_str(db, input, "$.lang");
    clones = alpha_json_bool(db, input, "$.clones");
    no_noise = alpha_json_bool(db, input, "$.no_noise");
    brief = alpha_json_bool(db, input, "$.brief");
    include_headers = alpha_json_bool_def(db, input, "$.include_headers", 1);
    limit = alpha_json_int(db, input, "$.limit", 0);
    bad_line = alpha_json_opt_pos_int(db, input, "$.line", &has_line, &line_val) != 0;
    sqlite3_close(db);

    if (!action || (strcmp(action, "index") != 0 && strcmp(action, "locate") != 0 &&
                    strcmp(action, "slice") != 0 && strcmp(action, "blame") != 0 &&
                    strcmp(action, "log") != 0 && strcmp(action, "diff") != 0)) {
        res = alpha_fmt(is_error, "alpha: action must be one of index, locate, slice, blame, log, or diff");
        goto done;
    }
    is_diff = strcmp(action, "diff") == 0;
    is_blame = strcmp(action, "blame") == 0;
    is_slice = strcmp(action, "slice") == 0;
    has_rev_a = rev_a && *rev_a;
    has_rev_b = rev_b && *rev_b;
    has_ver = version && *version;
    has_branch = branch && *branch;

    if (strcmp(action, "locate") == 0 && !clones && (!target || !*target)) {
        res = alpha_fmt(is_error, "alpha: locate needs target or clones=true");
        goto done;
    }
    if (is_slice) {
        if (bad_line) {
            res = alpha_fmt(is_error, "alpha: slice line must be a positive integer");
            goto done;
        }
        if (path && *path && !alpha_relpath_safe(path)) {
            res = alpha_fmt(is_error, "alpha: slice refused unsafe path '%s'", path);
            goto done;
        }
        if (target && *target) {
            slice_target = target;
        } else if (hash && *hash) {
            slice_target = hash;
        } else if (path && *path) {
            slice_target = path;
        } else if (symbol && *symbol) {
            slice_target = symbol;
        } else {
            res = alpha_fmt(is_error, "alpha: slice needs target, path, hash, or symbol");
            goto done;
        }
        if (!alpha_relpath_safe(slice_target)) {
            res = alpha_fmt(is_error, "alpha: slice refused unsafe path '%s'", slice_target);
            goto done;
        }
    }
    if (is_blame) {
        if (has_rev_a != has_rev_b) {
            res = alpha_fmt(is_error,
                            "alpha: blame needs both rev_a and rev_b for pairwise classification, or omit both for "
                            "per-line semantic blame");
            goto done;
        }
        if (!path || !*path) {
            res = alpha_fmt(is_error, "alpha: blame needs path");
            goto done;
        }
    }
    if (is_diff) {
        if (has_rev_a != has_rev_b) {
            res = alpha_fmt(is_error, "alpha: diff needs both rev_a and rev_b");
            goto done;
        }
        if ((has_rev_a ? 1 : 0) + (has_ver ? 1 : 0) + (has_branch ? 1 : 0) > 1) {
            res = alpha_fmt(is_error, "alpha: diff accepts at most one of rev_a/rev_b, version, or branch");
            goto done;
        }
        if (path && path[0] == '-') {
            res = alpha_fmt(is_error, "alpha: diff path cannot start with '-'");
            goto done;
        }
    }
    if (strcmp(action, "log") == 0 && (!path || !*path)) {
        res = alpha_fmt(is_error, "alpha: log needs path");
        goto done;
    }
    if (lang && strcmp(lang, "zig") != 0 && strcmp(lang, "c") != 0) {
        res = alpha_fmt(is_error, "alpha: lang must be zig or c");
        goto done;
    }
    if (!plat || !plat->run_program) {
        res = alpha_fmt(is_error, "alpha: this platform cannot run external programs");
        goto done;
    }

    if (is_diff) {
        is_semantic = 1;
        argv[argc++] = zit_bin;
        argv[argc++] = "diff";
        if (repo && *repo) {
            argv[argc++] = "-R";
            argv[argc++] = repo;
        }
        argv[argc++] = "--semantic";
        if (brief) {
            argv[argc++] = "--brief";
        }
        if (has_rev_a && has_rev_b) {
            argv[argc++] = "--from";
            argv[argc++] = rev_a;
            argv[argc++] = "--to";
            argv[argc++] = rev_b;
        } else if (has_ver) {
            argv[argc++] = "--checkin";
            argv[argc++] = version;
        } else if (has_branch) {
            argv[argc++] = "--branch";
            argv[argc++] = branch;
        }
        if (path && *path) {
            argv[argc++] = path;
        }
    } else if (is_blame && !has_rev_a) {
        is_semantic = 1;
        argv[argc++] = zit_bin;
        argv[argc++] = "blame";
        if (repo && *repo) {
            argv[argc++] = "-R";
            argv[argc++] = repo;
        }
        argv[argc++] = "--semantic";
        if (limit > 0) {
            (void)snprintf(limit_flag, sizeof limit_flag, "%ld", limit);
            argv[argc++] = "-n";
            argv[argc++] = limit_flag;
        }
        argv[argc++] = "--";
        argv[argc++] = path;
        if (has_ver) {
            argv[argc++] = version;
        }
    } else {
        argv[argc++] = zit_bin;
        argv[argc++] = "alpha";
        if (repo && *repo) {
            argv[argc++] = "-R";
            argv[argc++] = repo;
        }
        argv[argc++] = is_slice ? "locate" : action;
        argv[argc++] = "--json";
        if (under && *under) {
            (void)snprintf(under_flag, sizeof under_flag, "--under=%s", under);
            argv[argc++] = under_flag;
        }
        if (lang && *lang && !is_slice) {
            (void)snprintf(lang_flag, sizeof lang_flag, "--lang=%s", lang);
            argv[argc++] = lang_flag;
        }
        if (limit > 0) {
            (void)snprintf(limit_flag, sizeof limit_flag, "--limit=%ld", limit);
            argv[argc++] = limit_flag;
        }
        if (clones && strcmp(action, "locate") == 0) {
            argv[argc++] = "--clones";
        }
        if (no_noise && strcmp(action, "log") == 0) {
            argv[argc++] = "--no-noise";
        }
        argv[argc++] = "--";
        if (strcmp(action, "index") == 0) {
            if (has_ver) {
                argv[argc++] = version;
            }
        } else if (strcmp(action, "locate") == 0) {
            if (target && *target) {
                argv[argc++] = target;
            }
            if (has_ver) {
                argv[argc++] = version;
            }
        } else if (is_slice) {
            argv[argc++] = slice_target;
            if (has_ver) {
                argv[argc++] = version;
            }
        } else if (is_blame) {
            argv[argc++] = rev_a;
            argv[argc++] = rev_b;
            argv[argc++] = path;
        } else if (strcmp(action, "log") == 0) {
            argv[argc++] = path;
        }
    }
    argv[argc] = NULL;

    {
        const char *td = getenv("TMPDIR");
        if (!td || !*td) {
            td = "/tmp";
        }
        (void)snprintf(tmp_tpl, sizeof tmp_tpl, "%s/pic-alpha.XXXXXX", td);
        fd = mkstemp(tmp_tpl);
        if (fd < 0) {
            res = alpha_fmt(is_error, "alpha: cannot create temp output file: %s", strerror(errno));
            goto done;
        }
        close(fd);
    }

    if (plat->run_program(argv, workspace, tmp_tpl, 0, ALPHA_TIMEOUT_S, &status) != 0) {
        (void)unlink(tmp_tpl);
        res = alpha_fmt(is_error, "alpha: failed to run '%s'", zit_bin);
        goto done;
    }

    out = alpha_read_file(tmp_tpl, &out_len);
    (void)unlink(tmp_tpl);
    if (!out) {
        res = alpha_fmt(is_error, "alpha: out of memory reading output");
        goto done;
    }

    if (status != 0) {
        *is_error = 1;
        if (is_semantic && alpha_semantic_unsupported(out)) {
            free(out);
            res = alpha_fmt(is_error,
                            "alpha: '%s %s --semantic' is not supported by this zit binary; "
                            "upgrade zit or set PIC_ZIT_BIN to a build with --semantic support",
                            zit_bin, action);
            goto done;
        }
        if (is_slice && out_len > 0 &&
            (strstr(out, "\"matches\":0") || strstr(out, "\"matches\": 0"))) {
            free(out);
            res = alpha_fmt(is_error, "alpha: slice found 0 matches for '%s'", slice_target);
            goto done;
        }
        if (out_len == 0) {
            free(out);
            if (status == 127) {
                res = alpha_fmt(
                    is_error,
                    "alpha: failed to run '%s' (not found or not executable; install zit or set PIC_ZIT_BIN)",
                    zit_bin);
            } else if (is_semantic) {
                res = alpha_fmt(is_error, "alpha: '%s %s --semantic' exited with status %d", zit_bin, action, status);
            } else {
                res = alpha_fmt(is_error, "alpha: '%s alpha %s' exited with status %d", zit_bin,
                                is_slice ? "locate" : action, status);
            }
            goto done;
        }
    } else if (is_slice) {
        const char *base_root = alpha_is_dir(repo) ? repo : (workspace && *workspace ? workspace : ".");
        char *sliced = alpha_format_slice(out, slice_target, path, has_line, line_val, include_headers, base_root,
                                          lang, is_error);
        free(out);
        out = sliced;
        if (!out) {
            res = NULL;
            goto done;
        }
        out_len = strlen(out);
        if (*is_error) {
            res = out;
            goto done;
        }
    } else if (is_diff && out_len == 0) {
        free(out);
        res = strdup("(no semantic differences)");
        if (!res) {
            res = alpha_fmt(is_error, "alpha: out of memory");
        }
        goto done;
    }

    if (out_len > ALPHA_MAX_BYTES) {
        char notice[192];
        if (hooks && hooks->output && hooks->output_name && (hooks->output->data = strdup(out))) {
            hooks->output->len = out_len;
            (void)snprintf(notice, sizeof notice,
                           "\n\n[Truncated to %u of %zu bytes. Full output: %s (read it with the read tool)]",
                           ALPHA_MAX_BYTES, out_len, hooks->output_name);
        } else {
            (void)snprintf(notice, sizeof notice, "\n\n[Truncated to %u of %zu bytes. Pass a smaller limit.]",
                           ALPHA_MAX_BYTES, out_len);
        }
        res = malloc(ALPHA_MAX_BYTES + strlen(notice) + 1);
        if (res) {
            memcpy(res, out, ALPHA_MAX_BYTES);
            strcpy(res + ALPHA_MAX_BYTES, notice);
        }
        free(out);
    } else {
        res = out;
    }

done:
    free(action);
    free(target);
    free(path);
    free(hash);
    free(symbol);
    free(rev_a);
    free(rev_b);
    free(version);
    free(branch);
    free(under);
    free(repo);
    free(lang);
    return res;
}

/* Read-only and replay-safe; off by default so non-zit workspaces pay zero prompt tokens. */
const pic_tool_def pic_alpha_tool = {"alpha", alpha_schema, 1, 0, PIC_TIER_BUNDLED, 0, NULL, alpha_run, NULL, 1};
