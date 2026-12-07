/* The alpha tool: runs `zit alpha <action> --json` and native `zit diff --semantic` /
 * `zit blame --semantic` directly through pic_platform.run_program (no shell interpolation) so a
 * model can locate renamed/reformatted structural clones in microseconds and inspect noise-free
 * semantic diffs, per-line blame, and commit history without reading whole files.
 *
 * Tier: bundled (tool seam). Clock: os. Record: one replay-safe read-only effect per call.
 * Default: off (enable with `--tools +alpha` or `defaultTools`). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alpha.h"
#include "pic.h"
#include "platform.h"
#include "toolreg.h"

#define ALPHA_MAX_BYTES 51200u
#define ALPHA_TIMEOUT_S 30

static const char alpha_schema[] =
    "{\"name\":\"alpha\",\"description\":\"Run zit alpha and native semantic zit diff/blame over a "
    "zit repository (standard or Layout A MAST). Actions: 'index' builds .zit-cache/alpha (JSON); "
    "'locate' finds clones by alpha_hash prefix, file/leaf path, or clones=true (JSON); 'diff' runs "
    "'zit diff --semantic' suppressing pure format/comment/rename noise (working tree by default, or "
    "rev_a..rev_b, version, or branch; optional path and brief=true); 'blame' runs 'zit blame "
    "--semantic' for noise-free per-line provenance of path (optional version/limit), or with both "
    "rev_a and rev_b runs 'zit alpha blame --json' to classify changes as UNTOUCHED, NOISE, "
    "LITERAL/CALLEE, or STRUCTURAL_LOGIC; 'log' walks path history newest-first with semantic classes "
    "(JSON; set no_noise=true to skip pure format/comment/rename commits).\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"action\":{\"type\":\"string\",\"enum\":[\"index\",\"locate\",\"blame\",\"log\",\"diff\"],\"description\":\"Subcommand "
    "to run\"},"
    "\"target\":{\"type\":\"string\",\"description\":\"alpha_hash prefix or file/leaf path (for locate)\"},"
    "\"path\":{\"type\":\"string\",\"description\":\"File or directory path (required for blame/log; optional filter for diff)\"},"
    "\"rev_a\":{\"type\":\"string\",\"description\":\"Base check-in selector (for diff --from or pairwise alpha blame)\"},"
    "\"rev_b\":{\"type\":\"string\",\"description\":\"Target check-in selector (for diff --to or pairwise alpha blame)\"},"
    "\"version\":{\"type\":\"string\",\"description\":\"Optional check-in selector (for index, locate, blame, or diff --checkin)\"},"
    "\"branch\":{\"type\":\"string\",\"description\":\"Optional branch selector (for diff --branch)\"},"
    "\"under\":{\"type\":\"string\",\"description\":\"Restrict indexing to paths under this prefix\"},"
    "\"repo\":{\"type\":\"string\",\"description\":\"Optional repository directory or .zit path (-R)\"},"
    "\"lang\":{\"type\":\"string\",\"enum\":[\"zig\",\"c\"],\"description\":\"Override inferred language for pairwise blame or log\"},"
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

static int alpha_json_bool(sqlite3 *db, const char *input, const char *path) {
    sqlite3_stmt *q = NULL;
    int val = 0;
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

static char *alpha_run(void *state, const char *workspace, const char *tool, const pic_tool_args *args,
                       const pic_tool_hooks *hooks, int *is_error) {
    const pic_platform *plat = pic_platform_get();
    const char *input = (hooks && hooks->input) ? hooks->input : "{}";
    const char *zit_bin = getenv("PIC_ZIT_BIN");
    sqlite3 *db = NULL;
    char *action = NULL, *target = NULL, *path = NULL, *rev_a = NULL, *rev_b = NULL;
    char *version = NULL, *branch = NULL, *under = NULL, *repo = NULL, *lang = NULL;
    char under_flag[PATH_MAX + 16], lang_flag[32], limit_flag[32];
    char tmp_tpl[PATH_MAX];
    const char *argv[24];
    int argc = 0, fd = -1, status = 0;
    int clones = 0, no_noise = 0, brief = 0;
    int is_diff = 0, is_blame = 0, is_semantic = 0;
    int has_rev_a = 0, has_rev_b = 0, has_ver = 0, has_branch = 0;
    long limit = 0;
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
    limit = alpha_json_int(db, input, "$.limit", 0);
    sqlite3_close(db);

    if (!action || (strcmp(action, "index") != 0 && strcmp(action, "locate") != 0 &&
                    strcmp(action, "blame") != 0 && strcmp(action, "log") != 0 &&
                    strcmp(action, "diff") != 0)) {
        res = alpha_fmt(is_error, "alpha: action must be one of index, locate, blame, log, or diff");
        goto done;
    }
    is_diff = strcmp(action, "diff") == 0;
    is_blame = strcmp(action, "blame") == 0;
    has_rev_a = rev_a && *rev_a;
    has_rev_b = rev_b && *rev_b;
    has_ver = version && *version;
    has_branch = branch && *branch;

    if (strcmp(action, "locate") == 0 && !clones && (!target || !*target)) {
        res = alpha_fmt(is_error, "alpha: locate needs target or clones=true");
        goto done;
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
        argv[argc++] = action;
        argv[argc++] = "--json";
        if (under && *under) {
            (void)snprintf(under_flag, sizeof under_flag, "--under=%s", under);
            argv[argc++] = under_flag;
        }
        if (lang && *lang) {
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
        if (out_len == 0) {
            free(out);
            if (is_semantic) {
                res = alpha_fmt(is_error, "alpha: '%s %s --semantic' exited with status %d", zit_bin, action, status);
            } else {
                res = alpha_fmt(is_error, "alpha: '%s alpha %s' exited with status %d", zit_bin, action, status);
            }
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
