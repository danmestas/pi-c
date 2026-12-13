/* The rosetta tool: invokes the unified `rosetta` CLI (query, drift-spec, intent, edit,
 * pnvi-check, ci-gate, precompile, migrate, cfg, compat) directly through pic_platform.run_program
 * (fork/execvp, no shell interpolation) with --json output and pure-CPU defaults.
 *
 * Tier: bundled (tool seam). Clock: vendor. Record: one tool-result effect per call.
 * Default: off (enable with `--tools +rosetta` or `defaultTools`). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pic.h"
#include "platform.h"
#include "rosetta.h"
#include "toolreg.h"

#define ROSETTA_MAX_BYTES 51200u
#define ROSETTA_TIMEOUT_S 60
#define ROSETTA_ARGV_MAX 64

static const char rosetta_schema[] =
    "{\"name\":\"rosetta\",\"description\":\"Run the unified pure-CPU rosetta CLI with --json output. "
    "Actions: query (StructuralIndex symbol/callers/callees/clones/caps/motif), drift-spec "
    "(doc-vs-code drift), intent (subaction: list|inspect|infer|explain|calibrate; exit 3 ESCAPE_UNSOUND), "
    "edit (subaction: verify-getput|apply-insert|apply-wrap on .fhir+.fskn), pnvi-check "
    "(self-test|escape-audit; exit 3 ESCAPE_DETECTED), ci-gate (pnvi,cve,contracts,crypto,drift,cliff), "
    "precompile (0xFE:0x06 to c99/python/rust/go, --prompt card, --candidates/--pick Pass@K, --test; exit 3 B1-B5 pin refusal), migrate (standalone "
    "C-to-Safe-Go/Safe-Rust migration), cfg (0x0A OVERLAY_CFG #ifdef/portability and Z3 dead-branch "
    "analysis), compat (deterministic 25-language target compilability oracle).\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"action\":{\"type\":\"string\",\"enum\":[\"query\",\"drift-spec\",\"intent\",\"edit\","
    "\"pnvi-check\",\"ci-gate\",\"precompile\",\"migrate\",\"cfg\",\"compat\"]},"
    "\"subaction\":{\"type\":\"string\",\"description\":\"intent/edit/pnvi-check/cfg sub-action\"},"
    "\"repo\":{\"type\":\"string\"},"
    "\"fn\":{\"type\":\"string\"},"
    "\"callers\":{\"type\":\"boolean\"},"
    "\"callees\":{\"type\":\"boolean\"},"
    "\"clones\":{\"type\":\"boolean\"},"
    "\"motif\":{\"type\":\"string\"},"
    "\"caps\":{\"type\":\"string\"},"
    "\"stats\":{\"type\":\"boolean\"},"
    "\"limit\":{\"type\":\"integer\"},"
    "\"cache\":{\"type\":\"string\"},"
    "\"rebuild_cache\":{\"type\":\"boolean\"},"
    "\"src\":{\"type\":\"string\"},"
    "\"fhir\":{\"type\":\"string\"},"
    "\"fskn\":{\"type\":\"string\"},"
    "\"spec\":{\"type\":\"string\",\"description\":\"Spec text (drift-spec) or path/id (precompile)\"},"
    "\"top\":{\"type\":\"integer\"},"
    "\"threshold\":{\"type\":\"number\"},"
    "\"fail_on_alarm\":{\"type\":\"boolean\"},"
    "\"kernel\":{\"type\":\"string\"},"
    "\"select\":{\"type\":\"integer\",\"description\":\"Pareto choice 1..4 (intent inspect)\"},"
    "\"emit_overlay\":{\"type\":\"string\",\"description\":\"0x09/0x0A overlay path or empty for temp\"},"
    "\"path\":{\"type\":\"string\"},"
    "\"before\":{\"type\":\"string\"},"
    "\"after\":{\"type\":\"string\"},"
    "\"fail_on_cliff\":{\"type\":\"boolean\"},"
    "\"manifest\":{\"type\":\"string\"},"
    "\"emit_inline\":{\"type\":\"boolean\"},"
    "\"emit_source\":{\"type\":\"boolean\"},"
    "\"index\":{\"type\":\"integer\"},"
    "\"guard_var\":{\"type\":\"string\"},"
    "\"guard_op\":{\"type\":\"string\"},"
    "\"guard_val\":{\"type\":\"integer\"},"
    "\"stmt_json\":{\"type\":\"string\"},"
    "\"start\":{\"type\":\"integer\"},"
    "\"end\":{\"type\":\"integer\"},"
    "\"cond_var\":{\"type\":\"string\"},"
    "\"cond_op\":{\"type\":\"string\"},"
    "\"cond_val\":{\"type\":\"integer\"},"
    "\"cond_json\":{\"type\":\"string\"},"
    "\"out_c\":{\"type\":\"string\"},"
    "\"out_fskn\":{\"type\":\"string\"},"
    "\"escape_audit\":{\"type\":\"boolean\"},"
    "\"checks\":{\"type\":\"string\"},"
    "\"strict\":{\"type\":\"boolean\"},"
    "\"target\":{\"type\":\"string\",\"description\":\"Target language (precompile: c99|python|rust|go; migrate: go|rust; cfg/compat: language id)\"},"
    "\"lang\":{\"type\":\"string\",\"description\":\"Alias for target on precompile (c99|python|rust|go)\"},"
    "\"prompt\":{\"type\":\"boolean\",\"description\":\"Print concise zero-training 0xFE:0x06 grammar prompt card (precompile)\"},"
    "\"candidates\":{\"type\":\"string\",\"description\":\"Path to JSONL/JSON/multi-block 0xFE:0x06 candidate drafts (precompile)\"},"
    "\"pick\":{\"type\":\"boolean\",\"description\":\"Deterministically pick first verified passing candidate (precompile)\"},"
    "\"test\":{\"type\":\"string\",\"description\":\"Test driver file compiled and executed during precompile verify/pick\"},"
    "\"lockfile\":{\"type\":\"string\"},"
    "\"out\":{\"type\":\"string\",\"description\":\"Output file or directory (precompile, migrate, cfg, intent calibrate)\"},"
    "\"emit_fhir\":{\"type\":\"string\"},"
    "\"verify\":{\"type\":\"boolean\"},"
    "\"force_abstract\":{\"type\":\"boolean\"},"
    "\"pkg\":{\"type\":\"string\",\"description\":\"Output Go package or Rust crate name (migrate)\"},"
    "\"c_file\":{\"type\":\"string\",\"description\":\"Explicit library .c file to lift (migrate)\"},"
    "\"include\":{\"type\":\"string\",\"description\":\"Additional C header include directory (migrate)\"},"
    "\"test_c\":{\"type\":\"string\",\"description\":\"Upstream C unit test driver for --run-tests (migrate)\"},"
    "\"intent_opt\":{\"type\":\"boolean\",\"description\":\"Run Z3-certified 0x09 OVERLAY_REPR pass (migrate)\"},"
    "\"verify_fhir\":{\"type\":\"boolean\",\"description\":\"Verify lifted FHIR0001 leaves via libfhir (migrate)\"},"
    "\"run_tests\":{\"type\":\"boolean\",\"description\":\"Build and execute migrated package tests (migrate)\"}"
    "},\"required\":[\"action\"]}}";

static char *rosetta_json_err(sqlite3 *db, int *is_error, const char *code, int exit_code, const char *action,
                              const char *binary, const char *fmt, ...) {
    va_list ap;
    int n;
    char *msg = NULL, *out = NULL;
    sqlite3_stmt *q = NULL;
    *is_error = 1;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0 || !(msg = malloc((size_t)n + 1))) {
        return NULL;
    }
    va_start(ap, fmt);
    (void)vsnprintf(msg, (size_t)n + 1, fmt, ap);
    va_end(ap);
    if (db) {
        const char *sql =
            "SELECT json_object("
            "  'error', ?1,"
            "  'message', ?2,"
            "  'exit_code', CASE WHEN ?3 >= 0 THEN ?3 END,"
            "  'action', ?4,"
            "  'binary', ?5"
            ")";
        if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, code ? code : "rosetta_error", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, msg, -1, SQLITE_STATIC);
            sqlite3_bind_int(q, 3, exit_code);
            if (action && *action) {
                sqlite3_bind_text(q, 4, action, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 4);
            }
            if (binary && *binary) {
                sqlite3_bind_text(q, 5, binary, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 5);
            }
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_TEXT) {
                out = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
    }
    if (!out) {
        out = msg;
        msg = NULL;
    }
    free(msg);
    return out;
}

static char *rosetta_json_str(sqlite3 *db, const char *input, const char *path) {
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

static int rosetta_json_bool(sqlite3 *db, const char *input, const char *path) {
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

/* Returns 0 when absent or an integer; -1 when present with a non-integer value. */
static int rosetta_json_opt_int(sqlite3 *db, const char *input, const char *path, int *present, long *out) {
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
                *present = 1;
                *out = (long)sqlite3_column_int64(q, 0);
            } else if (t != SQLITE_NULL) {
                *present = 1;
                rc = -1;
            }
        }
    }
    sqlite3_finalize(q);
    return rc;
}

/* Returns 0 when absent or a finite number; -1 when present with another type or non-finite value. */
static int rosetta_json_opt_double(sqlite3 *db, const char *input, const char *path, int *present, double *out) {
    sqlite3_stmt *q = NULL;
    int rc = 0;
    *present = 0;
    *out = 0.0;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, input, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            int t = sqlite3_column_type(q, 0);
            if (t == SQLITE_FLOAT || t == SQLITE_INTEGER) {
                double v = sqlite3_column_double(q, 0);
                *present = 1;
                *out = v;
                if (!isfinite(v)) {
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

/* Parses emit_overlay, accepting either a string path (or "" for temp) or boolean true. */
static int rosetta_json_emit_overlay(sqlite3 *db, const char *input, int *want, char **path_out) {
    sqlite3_stmt *q = NULL;
    int rc = 0;
    *want = 0;
    *path_out = NULL;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, '$.emit_overlay')", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, input, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            int t = sqlite3_column_type(q, 0);
            if (t == SQLITE_TEXT) {
                const char *s = (const char *)sqlite3_column_text(q, 0);
                *want = 1;
                if (s && *s) {
                    *path_out = strdup(s);
                    if (!*path_out) {
                        rc = -1;
                    }
                }
            } else if (t == SQLITE_INTEGER) {
                *want = sqlite3_column_int(q, 0) != 0;
            } else if (t != SQLITE_NULL) {
                rc = -2;
            }
        }
    }
    sqlite3_finalize(q);
    return rc;
}

static int rosetta_json_valid(sqlite3 *db, const char *text) {
    sqlite3_stmt *q = NULL;
    int valid = 0;
    if (!db || !text || !*text) {
        return 0;
    }
    if (sqlite3_prepare_v2(db, "SELECT json_valid(?1)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, text, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_INTEGER) {
            valid = sqlite3_column_int(q, 0) != 0;
        }
    }
    sqlite3_finalize(q);
    return valid;
}

static char *rosetta_read_file(const char *path, size_t *out_len) {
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

static int rosetta_push_arg(const char **argv, int *argc, const char *arg) {
    if (*argc >= ROSETTA_ARGV_MAX - 1) {
        return -1;
    }
    argv[(*argc)++] = arg;
    return 0;
}

static int rosetta_push_kv(const char **argv, int *argc, const char *flag, const char *val) {
    if (!val || !*val) {
        return 0;
    }
    if (*argc >= ROSETTA_ARGV_MAX - 2) {
        return -1;
    }
    argv[(*argc)++] = flag;
    argv[(*argc)++] = val;
    return 0;
}

static char *rosetta_run(void *state, const char *workspace, const char *tool, const pic_tool_args *args,
                         const pic_tool_hooks *hooks, int *is_error) {
    const pic_platform *plat = pic_platform_get();
    const char *input = (hooks && hooks->input) ? hooks->input : "{}";
    const char *rosetta_bin = getenv("PIC_ROSETTA_BIN");
    sqlite3 *db = NULL;
    char *action = NULL, *subaction = NULL;
    char *repo = NULL, *fn = NULL, *motif = NULL, *caps = NULL, *cache = NULL;
    char *src = NULL, *fhir = NULL, *fskn = NULL, *spec = NULL;
    char *kernel = NULL, *emit_overlay_path = NULL, *path = NULL, *before = NULL, *after = NULL;
    char *manifest = NULL, *guard_var = NULL, *guard_op = NULL, *stmt_json = NULL;
    char *cond_var = NULL, *cond_op = NULL, *cond_json = NULL, *out_c = NULL, *out_fskn = NULL;
    char *checks = NULL, *target = NULL, *lang = NULL, *candidates = NULL, *test_file = NULL;
    char *lockfile = NULL, *out_path = NULL, *emit_fhir = NULL;
    char *pkg = NULL, *c_file = NULL, *include_dir = NULL, *test_c = NULL;
    int callers = 0, callees = 0, clones = 0, stats = 0, rebuild_cache = 0;
    int fail_on_alarm = 0, fail_on_cliff = 0, emit_inline = 0, emit_source = 0;
    int escape_audit = 0, strict = 0, verify = 0, force_abstract = 0, want_emit_overlay = 0;
    int prompt_flag = 0, pick_flag = 0;
    int intent_opt = 0, verify_fhir = 0, run_tests = 0;
    int has_limit = 0, has_top = 0, has_threshold = 0, has_select = 0;
    int has_index = 0, has_guard_val = 0, has_start = 0, has_end = 0, has_cond_val = 0;
    long limit_val = 0, top_val = 0, select_val = 0;
    long index_val = 0, guard_val = 0, start_val = 0, end_val = 0, cond_val = 0;
    double threshold_val = 0.0;
    char limit_buf[32], top_buf[32], threshold_buf[48], select_buf[32];
    char index_buf[32], guard_val_buf[32], start_buf[32], end_buf[32], cond_val_buf[32];
    char tmp_tpl[PATH_MAX];
    const char *argv[ROSETTA_ARGV_MAX];
    int argc = 0, fd = -1, status = 0, eo_rc = 0;
    char *out = NULL, *res = NULL;
    size_t out_len = 0;

    (void)state;
    (void)tool;
    *is_error = 0;
    if (!hooks || !hooks->started || hooks->started(hooks->ctx, NULL, 0) != 0) {
        return NULL;
    }
    if (!rosetta_bin || !*rosetta_bin) {
        rosetta_bin = "rosetta";
    }
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        if (db) {
            sqlite3_close(db);
            db = NULL;
        }
        return rosetta_json_err(NULL, is_error, "oom", -1, NULL, NULL, "rosetta: out of memory");
    }
    if (args && args->bad_input) {
        res = rosetta_json_err(db, is_error, "invalid_input", -1, NULL, NULL, "rosetta: %s", args->bad_input);
        goto done;
    }

    action = rosetta_json_str(db, input, "$.action");
    subaction = rosetta_json_str(db, input, "$.subaction");
    repo = rosetta_json_str(db, input, "$.repo");
    fn = rosetta_json_str(db, input, "$.fn");
    motif = rosetta_json_str(db, input, "$.motif");
    caps = rosetta_json_str(db, input, "$.caps");
    cache = rosetta_json_str(db, input, "$.cache");
    src = rosetta_json_str(db, input, "$.src");
    fhir = rosetta_json_str(db, input, "$.fhir");
    fskn = rosetta_json_str(db, input, "$.fskn");
    spec = rosetta_json_str(db, input, "$.spec");
    kernel = rosetta_json_str(db, input, "$.kernel");
    path = rosetta_json_str(db, input, "$.path");
    before = rosetta_json_str(db, input, "$.before");
    after = rosetta_json_str(db, input, "$.after");
    manifest = rosetta_json_str(db, input, "$.manifest");
    guard_var = rosetta_json_str(db, input, "$.guard_var");
    guard_op = rosetta_json_str(db, input, "$.guard_op");
    stmt_json = rosetta_json_str(db, input, "$.stmt_json");
    cond_var = rosetta_json_str(db, input, "$.cond_var");
    cond_op = rosetta_json_str(db, input, "$.cond_op");
    cond_json = rosetta_json_str(db, input, "$.cond_json");
    out_c = rosetta_json_str(db, input, "$.out_c");
    out_fskn = rosetta_json_str(db, input, "$.out_fskn");
    checks = rosetta_json_str(db, input, "$.checks");
    target = rosetta_json_str(db, input, "$.target");
    lang = rosetta_json_str(db, input, "$.lang");
    candidates = rosetta_json_str(db, input, "$.candidates");
    test_file = rosetta_json_str(db, input, "$.test");
    lockfile = rosetta_json_str(db, input, "$.lockfile");
    out_path = rosetta_json_str(db, input, "$.out");
    emit_fhir = rosetta_json_str(db, input, "$.emit_fhir");
    pkg = rosetta_json_str(db, input, "$.pkg");
    c_file = rosetta_json_str(db, input, "$.c_file");
    include_dir = rosetta_json_str(db, input, "$.include");
    test_c = rosetta_json_str(db, input, "$.test_c");

    callers = rosetta_json_bool(db, input, "$.callers");
    callees = rosetta_json_bool(db, input, "$.callees");
    clones = rosetta_json_bool(db, input, "$.clones");
    stats = rosetta_json_bool(db, input, "$.stats");
    rebuild_cache = rosetta_json_bool(db, input, "$.rebuild_cache");
    fail_on_alarm = rosetta_json_bool(db, input, "$.fail_on_alarm");
    fail_on_cliff = rosetta_json_bool(db, input, "$.fail_on_cliff");
    emit_inline = rosetta_json_bool(db, input, "$.emit_inline");
    emit_source = rosetta_json_bool(db, input, "$.emit_source");
    escape_audit = rosetta_json_bool(db, input, "$.escape_audit");
    strict = rosetta_json_bool(db, input, "$.strict");
    verify = rosetta_json_bool(db, input, "$.verify");
    force_abstract = rosetta_json_bool(db, input, "$.force_abstract");
    prompt_flag = rosetta_json_bool(db, input, "$.prompt");
    pick_flag = rosetta_json_bool(db, input, "$.pick");
    intent_opt = rosetta_json_bool(db, input, "$.intent_opt");
    verify_fhir = rosetta_json_bool(db, input, "$.verify_fhir");
    run_tests = rosetta_json_bool(db, input, "$.run_tests");

    if (!action || (strcmp(action, "query") != 0 && strcmp(action, "drift-spec") != 0 &&
                    strcmp(action, "intent") != 0 && strcmp(action, "edit") != 0 &&
                    strcmp(action, "pnvi-check") != 0 && strcmp(action, "ci-gate") != 0 &&
                    strcmp(action, "precompile") != 0 && strcmp(action, "migrate") != 0 &&
                    strcmp(action, "cfg") != 0 && strcmp(action, "compat") != 0)) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: action must be one of query, drift-spec, intent, edit, "
                               "pnvi-check, ci-gate, precompile, migrate, cfg, or compat");
        goto done;
    }

    if (rosetta_json_opt_int(db, input, "$.limit", &has_limit, &limit_val) != 0 || (has_limit && limit_val < 1)) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: limit must be a positive integer");
        goto done;
    }
    if (rosetta_json_opt_int(db, input, "$.top", &has_top, &top_val) != 0 || (has_top && top_val < 1)) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: top must be a positive integer");
        goto done;
    }
    if (rosetta_json_opt_double(db, input, "$.threshold", &has_threshold, &threshold_val) != 0 ||
        (has_threshold && threshold_val <= 0.0)) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: threshold must be a positive number");
        goto done;
    }
    if (rosetta_json_opt_int(db, input, "$.select", &has_select, &select_val) != 0 ||
        (has_select && (select_val < 1 || select_val > 4))) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: select must be an integer in 1..4");
        goto done;
    }
    if (rosetta_json_opt_int(db, input, "$.index", &has_index, &index_val) != 0 || (has_index && index_val < 0)) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: index must be a non-negative integer");
        goto done;
    }
    if (rosetta_json_opt_int(db, input, "$.guard_val", &has_guard_val, &guard_val) != 0) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: guard_val must be an integer");
        goto done;
    }
    if (rosetta_json_opt_int(db, input, "$.start", &has_start, &start_val) != 0 || (has_start && start_val < 0)) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: start must be a non-negative integer");
        goto done;
    }
    if (rosetta_json_opt_int(db, input, "$.end", &has_end, &end_val) != 0 || (has_end && end_val < 0)) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: end must be a non-negative integer");
        goto done;
    }
    if (rosetta_json_opt_int(db, input, "$.cond_val", &has_cond_val, &cond_val) != 0) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: cond_val must be an integer");
        goto done;
    }
    eo_rc = rosetta_json_emit_overlay(db, input, &want_emit_overlay, &emit_overlay_path);
    if (eo_rc == -1) {
        res = rosetta_json_err(db, is_error, "oom", -1, action, NULL, "rosetta: out of memory");
        goto done;
    }
    if (eo_rc == -2) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: emit_overlay must be a string path or boolean");
        goto done;
    }

    if (!plat || !plat->run_program) {
        res = rosetta_json_err(db, is_error, "platform_unsupported", -1, action, NULL,
                               "rosetta: this platform cannot run external programs");
        goto done;
    }

    (void)rosetta_push_arg(argv, &argc, rosetta_bin);
    (void)rosetta_push_arg(argv, &argc, action);

    if (strcmp(action, "query") == 0) {
        if ((!fn || !*fn) && (!motif || !*motif) && (!caps || !*caps) && !stats && !rebuild_cache) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: query needs at least one of fn, motif, caps, stats, or rebuild_cache");
            goto done;
        }
        (void)rosetta_push_kv(argv, &argc, "--repo", repo);
        (void)rosetta_push_kv(argv, &argc, "--fn", fn);
        if (callers) {
            (void)rosetta_push_arg(argv, &argc, "--callers");
        }
        if (callees) {
            (void)rosetta_push_arg(argv, &argc, "--callees");
        }
        if (clones) {
            (void)rosetta_push_arg(argv, &argc, "--clones");
        }
        (void)rosetta_push_kv(argv, &argc, "--motif", motif);
        (void)rosetta_push_kv(argv, &argc, "--caps", caps);
        if (stats) {
            (void)rosetta_push_arg(argv, &argc, "--stats");
        }
        if (has_limit) {
            (void)snprintf(limit_buf, sizeof limit_buf, "%ld", limit_val);
            (void)rosetta_push_kv(argv, &argc, "--limit", limit_buf);
        }
        (void)rosetta_push_kv(argv, &argc, "--cache", cache);
        if (rebuild_cache) {
            (void)rosetta_push_arg(argv, &argc, "--rebuild-cache");
        }
    } else if (strcmp(action, "drift-spec") == 0) {
        (void)rosetta_push_kv(argv, &argc, "--repo", repo);
        (void)rosetta_push_kv(argv, &argc, "--src", src);
        (void)rosetta_push_kv(argv, &argc, "--fhir", fhir);
        (void)rosetta_push_kv(argv, &argc, "--spec", spec);
        if (has_top) {
            (void)snprintf(top_buf, sizeof top_buf, "%ld", top_val);
            (void)rosetta_push_kv(argv, &argc, "--top", top_buf);
        }
        if (has_threshold) {
            (void)snprintf(threshold_buf, sizeof threshold_buf, "%.6g", threshold_val);
            (void)rosetta_push_kv(argv, &argc, "--threshold", threshold_buf);
        }
        if (fail_on_alarm) {
            (void)rosetta_push_arg(argv, &argc, "--fail-on-alarm");
        }
    } else if (strcmp(action, "intent") == 0) {
        if (!subaction || (strcmp(subaction, "list") != 0 && strcmp(subaction, "inspect") != 0 &&
                           strcmp(subaction, "infer") != 0 && strcmp(subaction, "explain") != 0 &&
                           strcmp(subaction, "calibrate") != 0)) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: intent subaction must be one of list, inspect, infer, "
                                   "explain, or calibrate");
            goto done;
        }
        (void)rosetta_push_arg(argv, &argc, subaction);
        if (strcmp(subaction, "inspect") == 0) {
            if (!kernel || !*kernel) {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: intent inspect needs kernel");
                goto done;
            }
            if (kernel[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: intent inspect kernel cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, kernel);
            if (has_select) {
                (void)snprintf(select_buf, sizeof select_buf, "%ld", select_val);
                (void)rosetta_push_kv(argv, &argc, "--select", select_buf);
            }
            if (want_emit_overlay) {
                if (emit_overlay_path && emit_overlay_path[0] == '-') {
                    res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                           "rosetta: intent emit_overlay path cannot start with '-'");
                    goto done;
                }
                (void)rosetta_push_arg(argv, &argc, "--emit-overlay");
                if (emit_overlay_path && *emit_overlay_path) {
                    (void)rosetta_push_arg(argv, &argc, emit_overlay_path);
                }
            }
        } else if (strcmp(subaction, "infer") == 0) {
            const char *infer_path = (path && *path) ? path : src;
            if (!infer_path || !*infer_path) {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: intent infer needs path");
                goto done;
            }
            if (infer_path[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: intent infer path cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, infer_path);
        } else if (strcmp(subaction, "explain") == 0) {
            if (!before || !*before || !after || !*after) {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: intent explain needs both before and after paths");
                goto done;
            }
            if (before[0] == '-' || after[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: intent explain paths cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, before);
            (void)rosetta_push_arg(argv, &argc, after);
            if (fail_on_cliff) {
                (void)rosetta_push_arg(argv, &argc, "--fail-on-cliff");
            }
        } else if (strcmp(subaction, "calibrate") == 0) {
            (void)rosetta_push_kv(argv, &argc, "--out", out_path);
        }
    } else if (strcmp(action, "edit") == 0) {
        if (!subaction || (strcmp(subaction, "verify-getput") != 0 && strcmp(subaction, "apply-insert") != 0 &&
                           strcmp(subaction, "apply-wrap") != 0)) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: edit subaction must be one of verify-getput, apply-insert, or apply-wrap");
            goto done;
        }
        if (!fhir || !*fhir || !fskn || !*fskn) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: edit needs both fhir and fskn paths");
            goto done;
        }
        (void)rosetta_push_arg(argv, &argc, subaction);
        (void)rosetta_push_kv(argv, &argc, "--fhir", fhir);
        (void)rosetta_push_kv(argv, &argc, "--fskn", fskn);
        (void)rosetta_push_kv(argv, &argc, "--manifest", manifest);
        if (emit_inline) {
            (void)rosetta_push_arg(argv, &argc, "--emit-inline");
        }
        if (strcmp(subaction, "apply-insert") == 0) {
            if (has_index) {
                (void)snprintf(index_buf, sizeof index_buf, "%ld", index_val);
                (void)rosetta_push_kv(argv, &argc, "--index", index_buf);
            }
            (void)rosetta_push_kv(argv, &argc, "--guard-var", guard_var);
            (void)rosetta_push_kv(argv, &argc, "--guard-op", guard_op);
            if (has_guard_val) {
                (void)snprintf(guard_val_buf, sizeof guard_val_buf, "%ld", guard_val);
                (void)rosetta_push_kv(argv, &argc, "--guard-val", guard_val_buf);
            }
            (void)rosetta_push_kv(argv, &argc, "--stmt-json", stmt_json);
            (void)rosetta_push_kv(argv, &argc, "--out-c", out_c);
            (void)rosetta_push_kv(argv, &argc, "--out-fskn", out_fskn);
            if (emit_source) {
                (void)rosetta_push_arg(argv, &argc, "--emit-source");
            }
        } else if (strcmp(subaction, "apply-wrap") == 0) {
            if (has_start) {
                (void)snprintf(start_buf, sizeof start_buf, "%ld", start_val);
                (void)rosetta_push_kv(argv, &argc, "--start", start_buf);
            }
            if (has_end) {
                (void)snprintf(end_buf, sizeof end_buf, "%ld", end_val);
                (void)rosetta_push_kv(argv, &argc, "--end", end_buf);
            }
            (void)rosetta_push_kv(argv, &argc, "--cond-var", cond_var);
            (void)rosetta_push_kv(argv, &argc, "--cond-op", cond_op);
            if (has_cond_val) {
                (void)snprintf(cond_val_buf, sizeof cond_val_buf, "%ld", cond_val);
                (void)rosetta_push_kv(argv, &argc, "--cond-val", cond_val_buf);
            }
            (void)rosetta_push_kv(argv, &argc, "--cond-json", cond_json);
            (void)rosetta_push_kv(argv, &argc, "--out-c", out_c);
            (void)rosetta_push_kv(argv, &argc, "--out-fskn", out_fskn);
            if (emit_source) {
                (void)rosetta_push_arg(argv, &argc, "--emit-source");
            }
        }
    } else if (strcmp(action, "pnvi-check") == 0) {
        int do_escape = escape_audit || (kernel && *kernel) || (subaction && strcmp(subaction, "escape-audit") == 0);
        if (subaction && *subaction && strcmp(subaction, "self-test") != 0 && strcmp(subaction, "escape-audit") != 0) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: pnvi-check subaction must be self-test or escape-audit");
            goto done;
        }
        if (do_escape) {
            (void)rosetta_push_arg(argv, &argc, "--escape-audit");
            (void)rosetta_push_kv(argv, &argc, "--kernel", kernel);
        } else {
            (void)rosetta_push_arg(argv, &argc, "self-test");
        }
    } else if (strcmp(action, "ci-gate") == 0) {
        (void)rosetta_push_kv(argv, &argc, "--checks", checks);
        (void)rosetta_push_kv(argv, &argc, "--repo", repo);
        (void)rosetta_push_kv(argv, &argc, "--before", before);
        (void)rosetta_push_kv(argv, &argc, "--after", after);
        if (strict) {
            (void)rosetta_push_arg(argv, &argc, "--strict");
        }
    } else if (strcmp(action, "precompile") == 0) {
        const char *spec_arg = (spec && *spec) ? spec : (fhir && *fhir) ? fhir : path;
        const char *eff_target = (target && *target) ? target : lang;
        if (eff_target && *eff_target && strcmp(eff_target, "c99") != 0 && strcmp(eff_target, "python") != 0 &&
            strcmp(eff_target, "rust") != 0 && strcmp(eff_target, "go") != 0) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: precompile target must be one of c99, python, rust, or go");
            goto done;
        }
        if (test_file && test_file[0] == '-') {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: precompile test cannot start with '-'");
            goto done;
        }
        if (prompt_flag) {
            (void)rosetta_push_arg(argv, &argc, "--prompt");
            (void)rosetta_push_kv(argv, &argc, "--target", eff_target);
        } else if (candidates && *candidates) {
            if (candidates[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: precompile candidates cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_kv(argv, &argc, "--candidates", candidates);
            if (pick_flag) {
                (void)rosetta_push_arg(argv, &argc, "--pick");
            }
            (void)rosetta_push_kv(argv, &argc, "--target", eff_target);
            (void)rosetta_push_kv(argv, &argc, "--test", test_file);
            (void)rosetta_push_kv(argv, &argc, "--lockfile", lockfile);
            (void)rosetta_push_kv(argv, &argc, "--out", out_path);
            (void)rosetta_push_kv(argv, &argc, "--emit-fhir", emit_fhir);
            if (verify) {
                (void)rosetta_push_arg(argv, &argc, "--verify");
            }
            if (force_abstract) {
                (void)rosetta_push_arg(argv, &argc, "--force-abstract");
            }
        } else {
            if (pick_flag) {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: precompile pick requires candidates");
                goto done;
            }
            if (!spec_arg || !*spec_arg) {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: precompile needs spec, candidates, or prompt");
                goto done;
            }
            if (spec_arg[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: precompile spec cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, spec_arg);
            (void)rosetta_push_kv(argv, &argc, "--target", eff_target);
            (void)rosetta_push_kv(argv, &argc, "--test", test_file);
            (void)rosetta_push_kv(argv, &argc, "--lockfile", lockfile);
            (void)rosetta_push_kv(argv, &argc, "--out", out_path);
            (void)rosetta_push_kv(argv, &argc, "--emit-fhir", emit_fhir);
            if (verify) {
                (void)rosetta_push_arg(argv, &argc, "--verify");
            }
            if (force_abstract) {
                (void)rosetta_push_arg(argv, &argc, "--force-abstract");
            }
        }
    } else if (strcmp(action, "migrate") == 0) {
        if ((!path || !*path) && (!src || !*src) && (!repo || !*repo)) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: migrate needs path, src, or repo");
            goto done;
        }
        if (path && path[0] == '-') {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: migrate path cannot start with '-'");
            goto done;
        }
        if (target && *target && strcmp(target, "go") != 0 && strcmp(target, "rust") != 0) {
            res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                   "rosetta: migrate target must be go or rust");
            goto done;
        }
        if (path && *path) {
            (void)rosetta_push_arg(argv, &argc, path);
        }
        (void)rosetta_push_kv(argv, &argc, "--src", src);
        (void)rosetta_push_kv(argv, &argc, "--repo", repo);
        (void)rosetta_push_kv(argv, &argc, "--target", target);
        (void)rosetta_push_kv(argv, &argc, "--out", out_path);
        (void)rosetta_push_kv(argv, &argc, "--pkg", pkg);
        (void)rosetta_push_kv(argv, &argc, "--c-file", c_file);
        (void)rosetta_push_kv(argv, &argc, "--include", include_dir);
        (void)rosetta_push_kv(argv, &argc, "--test-c", test_c);
        if (intent_opt) {
            (void)rosetta_push_arg(argv, &argc, "--intent-opt");
        }
        if (verify_fhir) {
            (void)rosetta_push_arg(argv, &argc, "--verify-fhir");
        }
        if (run_tests) {
            (void)rosetta_push_arg(argv, &argc, "--run-tests");
        }
    } else if (strcmp(action, "cfg") == 0) {
        if (subaction && *subaction) {
            if (strcmp(subaction, "audit") != 0 && strcmp(subaction, "emit") != 0 &&
                strcmp(subaction, "verify") != 0 && strcmp(subaction, "v2-proofs") != 0) {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: cfg subaction must be one of audit, emit, verify, or v2-proofs");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, subaction);
        }
        if (path && *path) {
            if (path[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: cfg path cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, path);
        }
        (void)rosetta_push_kv(argv, &argc, "--src", src);
        (void)rosetta_push_kv(argv, &argc, "--repo", repo);
        (void)rosetta_push_kv(argv, &argc, "--fhir", fhir);
        (void)rosetta_push_kv(argv, &argc, "--target", target);
        (void)rosetta_push_kv(argv, &argc, "--out", out_path);
        if (want_emit_overlay) {
            if (emit_overlay_path && emit_overlay_path[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: cfg emit_overlay path cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, "--emit-overlay");
            if (emit_overlay_path && *emit_overlay_path) {
                (void)rosetta_push_arg(argv, &argc, emit_overlay_path);
            }
        }
        if (verify) {
            (void)rosetta_push_arg(argv, &argc, "--verify");
        }
        if (strict) {
            (void)rosetta_push_arg(argv, &argc, "--strict");
        }
    } else if (strcmp(action, "compat") == 0) {
        if (path && *path) {
            if (path[0] == '-') {
                res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                                       "rosetta: compat path cannot start with '-'");
                goto done;
            }
            (void)rosetta_push_arg(argv, &argc, path);
        }
        (void)rosetta_push_kv(argv, &argc, "--src", src);
        (void)rosetta_push_kv(argv, &argc, "--fhir", fhir);
        (void)rosetta_push_kv(argv, &argc, "--repo", repo);
        (void)rosetta_push_kv(argv, &argc, "--fn", fn);
        (void)rosetta_push_kv(argv, &argc, "--target", target);
        if (strict) {
            (void)rosetta_push_arg(argv, &argc, "--strict");
        }
    }

    if (rosetta_push_arg(argv, &argc, "--json") != 0) {
        res = rosetta_json_err(db, is_error, "invalid_arguments", -1, action, NULL,
                               "rosetta: too many command arguments");
        goto done;
    }
    argv[argc] = NULL;

    {
        const char *td = getenv("TMPDIR");
        if (!td || !*td) {
            td = "/tmp";
        }
        (void)snprintf(tmp_tpl, sizeof tmp_tpl, "%s/pic-rosetta.XXXXXX", td);
        fd = mkstemp(tmp_tpl);
        if (fd < 0) {
            res = rosetta_json_err(db, is_error, "io_error", -1, action, NULL,
                                   "rosetta: cannot create temp output file: %s", strerror(errno));
            goto done;
        }
        close(fd);
    }

    if (plat->run_program(argv, workspace, tmp_tpl, 0, ROSETTA_TIMEOUT_S, &status) != 0) {
        (void)unlink(tmp_tpl);
        res = rosetta_json_err(db, is_error, "rosetta_not_found", -1, action, rosetta_bin,
                               "failed to launch '%s'; install the unified rosetta CLI on PATH or set PIC_ROSETTA_BIN",
                               rosetta_bin);
        goto done;
    }

    out = rosetta_read_file(tmp_tpl, &out_len);
    (void)unlink(tmp_tpl);
    if (!out) {
        res = rosetta_json_err(db, is_error, "oom", -1, action, NULL, "rosetta: out of memory reading output");
        goto done;
    }

    if (status != 0) {
        *is_error = 1;
        if (status == 127 && out_len == 0) {
            free(out);
            res = rosetta_json_err(db, is_error, "rosetta_not_found", 127, action, rosetta_bin,
                                   "failed to run '%s' (not found or not executable); install the unified rosetta CLI "
                                   "on PATH or set PIC_ROSETTA_BIN",
                                   rosetta_bin);
            goto done;
        }
        if (status == 124) {
            free(out);
            res = rosetta_json_err(db, is_error, "rosetta_timeout", 124, action, rosetta_bin,
                                   "rosetta %s timed out after %d seconds", action, ROSETTA_TIMEOUT_S);
            goto done;
        }
        if (out_len == 0) {
            free(out);
            res = rosetta_json_err(db, is_error, status == 3 ? "soundness_block" : "rosetta_failed", status, action,
                                   rosetta_bin, "rosetta %s exited with status %d", action, status);
            goto done;
        }
        if (!rosetta_json_valid(db, out)) {
            const char *err_code = (status == 3) ? "soundness_block" : "rosetta_failed";
            res = rosetta_json_err(db, is_error, err_code, status, action, rosetta_bin, "%s", out);
            free(out);
            goto done;
        }
    } else if (out_len == 0) {
        free(out);
        res = strdup("{}");
        if (!res) {
            res = rosetta_json_err(db, is_error, "oom", -1, action, NULL, "rosetta: out of memory");
        }
        goto done;
    }

    if (out_len > ROSETTA_MAX_BYTES) {
        char notice[192];
        if (hooks && hooks->output && hooks->output_name && (hooks->output->data = strdup(out))) {
            hooks->output->len = out_len;
            (void)snprintf(notice, sizeof notice,
                           "\n\n[Truncated to %u of %zu bytes. Full output: %s (read it with the read tool)]",
                           ROSETTA_MAX_BYTES, out_len, hooks->output_name);
        } else {
            (void)snprintf(notice, sizeof notice, "\n\n[Truncated to %u of %zu bytes. Pass a smaller limit.]",
                           ROSETTA_MAX_BYTES, out_len);
        }
        res = malloc(ROSETTA_MAX_BYTES + strlen(notice) + 1);
        if (res) {
            memcpy(res, out, ROSETTA_MAX_BYTES);
            strcpy(res + ROSETTA_MAX_BYTES, notice);
        }
        free(out);
    } else {
        res = out;
    }

done:
    if (db) {
        sqlite3_close(db);
    }
    free(action);
    free(subaction);
    free(repo);
    free(fn);
    free(motif);
    free(caps);
    free(cache);
    free(src);
    free(fhir);
    free(fskn);
    free(spec);
    free(kernel);
    free(emit_overlay_path);
    free(path);
    free(before);
    free(after);
    free(manifest);
    free(guard_var);
    free(guard_op);
    free(stmt_json);
    free(cond_var);
    free(cond_op);
    free(cond_json);
    free(out_c);
    free(out_fskn);
    free(checks);
    free(target);
    free(lang);
    free(candidates);
    free(test_file);
    free(lockfile);
    free(out_path);
    free(emit_fhir);
    free(pkg);
    free(c_file);
    free(include_dir);
    free(test_c);
    return res;
}

/* Off by default so workspaces without rosetta pay zero prompt tokens; not read-only because
 * edit, intent --emit-overlay/calibrate, precompile --out/--emit-fhir, migrate, and cfg can write
 * files. */
const pic_tool_def pic_rosetta_tool = {"rosetta", rosetta_schema, 0, 0, PIC_TIER_BUNDLED, 0, NULL, rosetta_run, NULL, 0};
