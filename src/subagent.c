/* Universal subagent orchestration (subagent.h): protocol driver seam (ACP default, A2A-ready),
 * durable pic_subagent table, non-human operator terse prompt, live permission mediation
 * (parent LLM + human first-writer-wins via pic_ask), subharness->parent inbox steering, 5
 * parent-operator tools, and 5 immediate RPC commands. Zero POSIX fork/exec calls live here. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "acp.h"
#include "acp_wire.h"
#include "ask.h"
#include "events.h"
#include "hooks.h"
#include "image.h"
#include "inbox.h"
#include "input.h"
#include "net.h"
#include "perm.h"
#include "pic.h"
#include "platform.h"
#include "rpc.h"
#include "settings.h"
#include "sqlite3.h"
#include "subagent.h"
#include "toolreg.h"
#include "userdb.h"

#define SA_DRIVERS_MAX 16
#define SA_LIVE_MAX 64
#define SA_DESCENDANTS_MAX 64
#define SA_QUEUE_MAX 16
#define SA_EV_QUEUE_CAP 1024
#define SA_EVENT_DELTA_CAP 4096u
#define SA_TRANSCRIPT_CAP (512u << 10)
#define SA_TOOLS_SUMMARY_CAP 2048
#define SA_OUTPUT_DB_CAP (1u << 20) /* 1 MB full output kept in pic_subagent */
#define SA_ROLE_FILE_MAX (256u << 10)
#define SA_DEFAULT_TIMEOUT_MS 120000

const char pic_subagent_terse_prompt[] =
    "You are running as a subagent operated by a parent coding agent (not a human). Be direct and token-efficient: "
    "omit pleasantries, filler, and step-by-step narration. Report concrete findings, exact file:line references, "
    "commands run and exit codes, and end with an explicit status line (DONE, BLOCKED, or NEEDS_DECISION). Surface "
    "only genuine blockers or required permission decisions.";

static const char sa_table_sql[] =
    "CREATE TABLE IF NOT EXISTS pic_subagent("
    "  id TEXT PRIMARY KEY,"
    "  parent_session TEXT NOT NULL,"
    "  parent_effect INTEGER NOT NULL DEFAULT 0,"
    "  harness TEXT NOT NULL,"
    "  protocol TEXT NOT NULL DEFAULT 'acp',"
    "  agent_name TEXT,"
    "  title TEXT,"
    "  task TEXT NOT NULL,"
    "  role_name TEXT,"
    "  model TEXT,"
    "  context_mode TEXT NOT NULL,"
    "  permission_mode TEXT NOT NULL,"
    "  deliver_mode TEXT NOT NULL,"
    "  state TEXT NOT NULL CHECK(state IN ('running','requires_action','idle','done','stopped','failed')),"
    "  child_session_id TEXT,"
    "  output_text TEXT,"
    "  output_truncated INTEGER NOT NULL DEFAULT 0,"
    "  tool_summary TEXT,"
    "  descendants_json TEXT,"
    "  pending_perm_json TEXT,"
    "  pending_ask_id TEXT,"
    "  error TEXT,"
    "  turns INTEGER NOT NULL DEFAULT 0,"
    "  input_tokens INTEGER NOT NULL DEFAULT 0,"
    "  output_tokens INTEGER NOT NULL DEFAULT 0,"
    "  cost_usd REAL NOT NULL DEFAULT 0.0,"
    "  has_cost INTEGER NOT NULL DEFAULT 0,"
    "  created_ms INTEGER NOT NULL,"
    "  updated_ms INTEGER NOT NULL,"
    "  finished_ms INTEGER,"
    "  ctrl_seq INTEGER NOT NULL DEFAULT 0,"
    "  ctrl_action TEXT,"
    "  ctrl_message TEXT,"
    "  ctrl_interrupt INTEGER NOT NULL DEFAULT 1,"
    "  ctrl_ack_seq INTEGER NOT NULL DEFAULT 0,"
    "  kind TEXT NOT NULL DEFAULT '',"
    "  transport TEXT NOT NULL DEFAULT 'stdio',"
    "  active_tool TEXT,"
    "  tool_count INTEGER NOT NULL DEFAULT 0,"
    "  started_ms INTEGER NOT NULL DEFAULT 0,"
    "  context_used INTEGER NOT NULL DEFAULT 0,"
    "  context_size INTEGER NOT NULL DEFAULT 0,"
    "  transcript_json TEXT,"
    "  quota_json TEXT);"
    "CREATE INDEX IF NOT EXISTS pic_subagent_parent_idx ON pic_subagent(parent_session, created_ms);"
    "CREATE TABLE IF NOT EXISTS pic_subagent_ctrl("
    "  seq INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  subagent_id TEXT NOT NULL,"
    "  action TEXT NOT NULL,"
    "  message TEXT,"
    "  interrupt INTEGER NOT NULL DEFAULT 1,"
    "  created_ms INTEGER NOT NULL,"
    "  acked INTEGER NOT NULL DEFAULT 0);"
    "CREATE INDEX IF NOT EXISTS pic_subagent_ctrl_idx ON pic_subagent_ctrl(subagent_id, acked, seq);";

/* ---- small utilities ----------------------------------------------------------------------- */

static long long sa_now_ms(void) { return (long long)(pic_platform_get()->wall_ns() / 1000000); }

static void sa_errf(char *err, size_t errcap, const char *fmt, ...) {
    va_list ap;
    if (!err || !errcap) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(err, errcap, fmt, ap);
    va_end(ap);
}

static char *sa_fmt(int *is_error, int error, const char *fmt, ...) {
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
    if (is_error) {
        *is_error = error;
    }
    return out;
}

static int sa_make_pipe(int fds[2]) {
    if (pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(fds[i], F_GETFL, 0);
        (void)fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        if (fl >= 0) {
            (void)fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
        }
    }
    return 0;
}

static void sa_pipe_signal(int fd) {
    char b = 1;
    if (fd >= 0) {
        (void)!write(fd, &b, 1);
    }
}

static void sa_pipe_drain(int fd) {
    char buf[64];
    if (fd < 0) {
        return;
    }
    while (read(fd, buf, sizeof buf) > 0) {
    }
}

static int sa_fd_ready(int fd) {
    struct pollfd pfd;
    if (fd < 0) {
        return 0;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP)) != 0;
}

static char *sa_sql_text(sqlite3 *db, const char *sql, const char *a, const char *b, const char *c) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (!db || sqlite3_prepare_v2(db, sql, -1, &q, NULL) != SQLITE_OK) {
        return NULL;
    }
    if (sqlite3_bind_parameter_count(q) >= 1) {
        if (a) {
            sqlite3_bind_text(q, 1, a, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 1);
        }
    }
    if (sqlite3_bind_parameter_count(q) >= 2) {
        if (b) {
            sqlite3_bind_text(q, 2, b, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 2);
        }
    }
    if (sqlite3_bind_parameter_count(q) >= 3) {
        if (c) {
            sqlite3_bind_text(q, 3, c, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 3);
        }
    }
    if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
        out = strdup((const char *)sqlite3_column_text(q, 0));
    }
    sqlite3_finalize(q);
    return out;
}

static const struct {
    const char *name;
    const char *ddl;
} sa_mig_cols[] = {
    {"kind", "ALTER TABLE pic_subagent ADD COLUMN kind TEXT NOT NULL DEFAULT ''"},
    {"transport", "ALTER TABLE pic_subagent ADD COLUMN transport TEXT NOT NULL DEFAULT 'stdio'"},
    {"active_tool", "ALTER TABLE pic_subagent ADD COLUMN active_tool TEXT"},
    {"tool_count", "ALTER TABLE pic_subagent ADD COLUMN tool_count INTEGER NOT NULL DEFAULT 0"},
    {"started_ms", "ALTER TABLE pic_subagent ADD COLUMN started_ms INTEGER NOT NULL DEFAULT 0"},
    {"context_used", "ALTER TABLE pic_subagent ADD COLUMN context_used INTEGER NOT NULL DEFAULT 0"},
    {"context_size", "ALTER TABLE pic_subagent ADD COLUMN context_size INTEGER NOT NULL DEFAULT 0"},
    {"transcript_json", "ALTER TABLE pic_subagent ADD COLUMN transcript_json TEXT"},
    {"quota_json", "ALTER TABLE pic_subagent ADD COLUMN quota_json TEXT"},
};

#define SA_MIG_ALL_MASK ((1u << (sizeof sa_mig_cols / sizeof sa_mig_cols[0])) - 1u)

static int sa_inspect_table(sqlite3 *db, int *table_exists, unsigned *mask_out) {
    sqlite3_stmt *q = NULL;
    unsigned mask = 0;
    int nrows = 0;
    if (table_exists) {
        *table_exists = 0;
    }
    if (mask_out) {
        *mask_out = 0;
    }
    if (!db || sqlite3_prepare_v2(db, "PRAGMA table_info(pic_subagent)", -1, &q, NULL) != SQLITE_OK) {
        return -1;
    }
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *cname = (const char *)sqlite3_column_text(q, 1);
        nrows++;
        if (!cname) {
            continue;
        }
        for (size_t i = 0; i < sizeof sa_mig_cols / sizeof sa_mig_cols[0]; i++) {
            if (strcmp(cname, sa_mig_cols[i].name) == 0) {
                mask |= (1u << i);
            }
        }
    }
    sqlite3_finalize(q);
    if (table_exists) {
        *table_exists = nrows > 0 ? 1 : 0;
    }
    if (mask_out) {
        *mask_out = mask;
    }
    return 0;
}

static int sa_migrate_table(sqlite3 *db, int allow_write, int require_write, int *has_new_cols_out) {
    int exists = 0;
    unsigned mask = 0;
    if (has_new_cols_out) {
        *has_new_cols_out = 0;
    }
    if (!db || sa_inspect_table(db, &exists, &mask) != 0) {
        return -1;
    }
    if (!exists) {
        return 0;
    }
    if (mask == SA_MIG_ALL_MASK) {
        if (has_new_cols_out) {
            *has_new_cols_out = 1;
        }
        return 0;
    }
    if (!allow_write) {
        return 0;
    }
    {
        int brc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
        if (brc != SQLITE_OK) {
            int ec = sqlite3_errcode(db) & 0xff;
            if (!require_write && (ec == SQLITE_READONLY || ec == SQLITE_PERM || ec == SQLITE_CANTOPEN)) {
                return 0;
            }
            return -1;
        }
    }
    if (sa_inspect_table(db, &exists, &mask) != 0) {
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return -1;
    }
    for (size_t i = 0; i < sizeof sa_mig_cols / sizeof sa_mig_cols[0]; i++) {
        if (!(mask & (1u << i))) {
            if (sqlite3_exec(db, sa_mig_cols[i].ddl, NULL, NULL, NULL) != SQLITE_OK) {
                const char *msg = sqlite3_errmsg(db);
                int ec = sqlite3_errcode(db) & 0xff;
                if (msg && strstr(msg, "duplicate column name")) {
                    continue;
                }
                (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
                if (!require_write && (ec == SQLITE_READONLY || ec == SQLITE_PERM)) {
                    return 0;
                }
                return -1;
            }
        }
    }
    if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return require_write ? -1 : 0;
    }
    if (has_new_cols_out) {
        *has_new_cols_out = 1;
    }
    return 0;
}

static int sa_ensure_table(sqlite3 *db) {
    int has_new = 0;
    if (!db || sqlite3_exec(db, sa_table_sql, NULL, NULL, NULL) != SQLITE_OK) {
        return -1;
    }
    return sa_migrate_table(db, 1, 1, &has_new);
}

/* Opens DB_PATH narrowly on the calling thread, sets busy_timeout, and ensures pic_subagent exists.
 * When CREATE_IF_MISSING is nonzero and DB_PATH does not yet exist, initializes the journal via pic_open. */
static int sa_open_db_ex(const char *db_path, pic_store *s, int create_if_missing, char *err, size_t errcap) {
    int rc;
    if (!db_path || !*db_path) {
        sa_errf(err, errcap, "missing journal path");
        return -1;
    }
    if (create_if_missing && access(db_path, F_OK) != 0) {
        rc = pic_open(s, db_path);
    } else {
        rc = pic_open_narrow(s, db_path);
    }
    if (rc != 0) {
        sa_errf(err, errcap, "%s", s->err[0] ? s->err : "cannot open journal");
        pic_close(s);
        return -1;
    }
    (void)sqlite3_busy_timeout(s->db, 5000);
    if (sa_ensure_table(s->db) != 0) {
        sa_errf(err, errcap, "cannot prepare pic_subagent: %s", sqlite3_errmsg(s->db));
        pic_close(s);
        return -1;
    }
    return 0;
}

static int sa_open_db(const char *db_path, pic_store *s, char *err, size_t errcap) {
    return sa_open_db_ex(db_path, s, 0, err, errcap);
}

/* Read-only friendly open for list/inspect/resolve: never fails on a non-writable legacy journal
 * whose pic_subagent table lacks the newer columns (sets *HAS_NEW_COLS_OUT = 0 instead). */
static int sa_open_db_ro(const char *db_path, pic_store *s, int *table_exists_out, int *has_new_cols_out, char *err,
                         size_t errcap) {
    int writable = 0, exists = 0, has_new = 0;
    unsigned mask = 0;
    if (table_exists_out) {
        *table_exists_out = 0;
    }
    if (has_new_cols_out) {
        *has_new_cols_out = 0;
    }
    if (!db_path || !*db_path) {
        sa_errf(err, errcap, "missing journal path");
        return -1;
    }
    writable = (access(db_path, W_OK) == 0);
    if (writable) {
        if (pic_open_narrow(s, db_path) != 0) {
            sa_errf(err, errcap, "%s", s->err[0] ? s->err : "cannot open journal");
            pic_close(s);
            return -1;
        }
        (void)sqlite3_busy_timeout(s->db, 5000);
        if (sa_inspect_table(s->db, &exists, &mask) != 0) {
            sa_errf(err, errcap, "cannot inspect pic_subagent: %s", sqlite3_errmsg(s->db));
            pic_close(s);
            return -1;
        }
        if (exists) {
            if (mask == SA_MIG_ALL_MASK) {
                has_new = 1;
            } else {
                (void)sa_migrate_table(s->db, 1, 0, &has_new);
            }
        }
        if (table_exists_out) {
            *table_exists_out = exists;
        }
        if (has_new_cols_out) {
            *has_new_cols_out = has_new;
        }
        return 0;
    }
    {
        struct stat st;
        if (stat(db_path, &st) != 0) {
            sa_errf(err, errcap, "cannot stat journal: %s", strerror(errno));
            return -1;
        }
        if (st.st_uid != getuid()) {
            sa_errf(err, errcap, "journal is owned by another user");
            return -1;
        }
    }
    memset(s, 0, sizeof *s);
    s->lock_fd = -1;
    s->holder_h = -1;
    s->live_fd = -1;
    if (sqlite3_open_v2(db_path, &s->db, SQLITE_OPEN_READONLY, pic_platform_get()->vfs) != SQLITE_OK) {
        sa_errf(err, errcap, "cannot open journal: %s", s->db ? sqlite3_errmsg(s->db) : "no memory");
        pic_close(s);
        return -1;
    }
    (void)sqlite3_busy_timeout(s->db, 5000);
    if (sa_inspect_table(s->db, &exists, &mask) != 0) {
        sa_errf(err, errcap, "cannot inspect pic_subagent: %s", sqlite3_errmsg(s->db));
        pic_close(s);
        return -1;
    }
    if (table_exists_out) {
        *table_exists_out = exists;
    }
    if (has_new_cols_out) {
        *has_new_cols_out = (exists && mask == SA_MIG_ALL_MASK) ? 1 : 0;
    }
    return 0;
}

static const char *sa_kind_for(const char *harness) {
    return (harness && strcmp(harness, "pic") == 0) ? "subagent" : "subharness";
}

int pic_sub_id_valid(const char *id) {
    size_t n;
    int slashes = 0;
    if (!id || !*id) {
        return 0;
    }
    n = strlen(id);
    if (n > 64) {
        return 0;
    }
    if (!(islower((unsigned char)id[0]) || isdigit((unsigned char)id[0]))) {
        return 0;
    }
    if (id[n - 1] == '/') {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!(islower(c) || isdigit(c) || c == '.' || c == '_' || c == '/' || c == '-')) {
            return 0;
        }
        if (c == '.') {
            if (i + 1 < n && id[i + 1] == '.') {
                return 0;
            }
        } else if (c == '/') {
            slashes++;
            if (slashes > 1 || (i + 1 < n && id[i + 1] == '/')) {
                return 0;
            }
        }
    }
    return 1;
}

static int sa_check_id(const char *id) { return pic_sub_id_valid(id); }

static int sa_is_stopword(const char *w, size_t len) {
    static const char *const stops[] = {
        "a",   "an",  "and", "are", "at",   "be",  "by",  "can", "for", "from", "in",  "is",
        "it",  "me",  "my",  "of",  "on",   "or",  "our", "please", "that", "the", "this", "to",
        "with", "you",
    };
    for (size_t i = 0; i < sizeof stops / sizeof stops[0]; i++) {
        if (strlen(stops[i]) == len && memcmp(w, stops[i], len) == 0) {
            return 1;
        }
    }
    return 0;
}

static void sa_slugify_pass(const char *src, int drop_stops, int max_words, char *out, size_t cap, size_t max_len) {
    size_t n = 0, words = 0;
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (max_len >= cap) {
        max_len = cap - 1;
    }
    while (*p && n < max_len) {
        char tok[64];
        size_t tlen = 0;
        while (*p && !isalnum(*p)) {
            p++;
        }
        while (*p && isalnum(*p)) {
            if (tlen + 1 < sizeof tok) {
                tok[tlen++] = (char)tolower(*p);
            }
            p++;
        }
        tok[tlen] = '\0';
        if (tlen == 0) {
            break;
        }
        if (drop_stops && sa_is_stopword(tok, tlen)) {
            continue;
        }
        if (max_words > 0 && (int)words >= max_words) {
            break;
        }
        if (n > 0) {
            if (n + 1 >= max_len) {
                break;
            }
            out[n++] = '-';
        }
        {
            size_t avail = max_len - n;
            size_t copy = tlen < avail ? tlen : avail;
            memcpy(out + n, tok, copy);
            n += copy;
        }
        words++;
    }
    while (n > 0 && out[n - 1] == '-') {
        n--;
    }
    out[n] = '\0';
}

static void sa_slugify(const char *src, int drop_stops, int max_words, char *out, size_t cap, size_t max_len) {
    sa_slugify_pass(src, drop_stops, max_words, out, cap, max_len);
    if (drop_stops && out[0] == '\0') {
        sa_slugify_pass(src, 0, max_words, out, cap, max_len);
    }
}

static int sa_setting_enabled(void) {
    char *v = pic_settings_get("subagents.enabled");
    int off = v && (strcmp(v, "false") == 0 || strcmp(v, "off") == 0 || strcmp(v, "0") == 0);
    free(v);
    return !off;
}

static int sa_setting_terse(void) {
    char *v = pic_settings_get("subagents.terseMode");
    int off = v && (strcmp(v, "false") == 0 || strcmp(v, "off") == 0 || strcmp(v, "0") == 0);
    free(v);
    return !off;
}

static char *sa_setting_system_prompt(void) {
    char *v = pic_settings_get("subagents.systemPrompt");
    if (v && !*v) {
        free(v);
        return NULL;
    }
    return v;
}

static int sa_setting_max_depth(void) {
    long long v = pic_settings_long("subagents.maxDepth", PIC_SUBAGENT_MAX_DEPTH_DEF);
    if (v < 1) {
        v = 1;
    }
    if (v > 3) {
        v = 3;
    }
    return (int)v;
}

static int sa_setting_max_concurrent(void) {
    long long v = pic_settings_long("subagents.maxConcurrent", PIC_SUBAGENT_MAX_CONCURRENT_DEF);
    if (v < 1) {
        v = 1;
    }
    if (v > 16) {
        v = 16;
    }
    return (int)v;
}

static double sa_setting_max_spend(void) {
    char *v = pic_settings_get("subagents.maxSpend");
    double d = 0.0;
    if (v && *v) {
        char *end = NULL;
        double parsed = strtod(v, &end);
        if (end && !*end && isfinite(parsed) && parsed > 0.0) {
            d = parsed;
        }
    }
    free(v);
    return d;
}

static char *sa_sanitize_alloc(const char *src, int keep_nl) {
    size_t n;
    char *out;
    if (!src) {
        return NULL;
    }
    n = strlen(src);
    out = malloc(n + 1);
    if (!out) {
        return NULL;
    }
    if (keep_nl) {
        pic_acp_sanitize_multiline(src, out, n + 1, n);
    } else {
        pic_acp_sanitize(src, out, n + 1, n);
    }
    return out;
}

static int sa_current_depth(void) {
    const char *e = getenv("PIC_SUBAGENT_DEPTH");
    char *end = NULL;
    long v;
    if (!e || !*e) {
        return 0;
    }
    if (!isdigit((unsigned char)*e)) {
        return INT_MAX;
    }
    errno = 0;
    v = strtol(e, &end, 10);
    if (errno || !end || *end || v < 0 || v > 100) {
        return INT_MAX;
    }
    return (int)v;
}

/* ---- protocol driver seam ------------------------------------------------------------------ */

static void *sa_acp_open(const char *harness, const char *cwd, const char *const *env, const char *db_path,
                         int timeout_ms, char *err, size_t errcap) {
    return pic_acp_harness_open_env(harness, cwd, env, db_path, timeout_ms, err, errcap);
}

static int sa_acp_session_new(void *ac, const pic_acp_session_opts *opts, char *session_id_out, size_t cap,
                              char *err, size_t errcap) {
    return pic_acp_session_new((pic_acp_conn *)ac, opts, session_id_out, cap, err, errcap);
}

static int sa_acp_session_load(void *ac, const char *session_id, const pic_acp_session_opts *opts, char *err,
                               size_t errcap) {
    return pic_acp_session_load((pic_acp_conn *)ac, session_id, opts, err, errcap);
}

static int sa_acp_prompt(void *ac, const char *session_id, const char *prompt_text, const pic_acp_callbacks *cb,
                         int stop_fd, pic_acp_prompt_result *out_result, char *err, size_t errcap) {
    return pic_acp_prompt((pic_acp_conn *)ac, session_id, prompt_text, cb, stop_fd, out_result, err, errcap);
}

static int sa_acp_prompt_ex(void *ac, const char *session_id, const char *prompt_text, const pic_acp_image *images,
                            size_t nimages, const pic_acp_callbacks *cb, int stop_fd, pic_acp_prompt_result *out_result,
                            char *err, size_t errcap) {
    return pic_acp_prompt_ex((pic_acp_conn *)ac, session_id, prompt_text, images, nimages, cb, stop_fd, out_result, err,
                             errcap);
}

static int sa_acp_cancel(void *ac, const char *session_id, char *err, size_t errcap) {
    return pic_acp_cancel((pic_acp_conn *)ac, session_id, err, errcap);
}

static void sa_acp_close(void *ac) { pic_acp_close((pic_acp_conn *)ac); }

static int sa_acp_supports_sys(const void *ac) { return pic_acp_supports_system_prompt((const pic_acp_conn *)ac); }

static char *sa_acp_prepend(const void *ac, const char *pre, const char *prompt) {
    return pic_acp_prepend_preamble((const pic_acp_conn *)ac, pre, prompt);
}

static const char *sa_acp_aname(const void *ac) { return pic_acp_agent_name((const pic_acp_conn *)ac); }

static const char *sa_acp_aver(const void *ac) { return pic_acp_agent_version((const pic_acp_conn *)ac); }

static const char *sa_acp_active_model(const void *ac) { return pic_acp_active_model((const pic_acp_conn *)ac); }

static int sa_acp_configure(void *ac, const char *session_id, const char *model, const char *thinking,
                            const char *permission_mode, char *err, size_t errcap) {
    return pic_acp_configure((pic_acp_conn *)ac, session_id, model, thinking, permission_mode, err, errcap);
}

static const char *sa_acp_active_effort(const void *ac) { return pic_acp_active_effort((const pic_acp_conn *)ac); }

static const char *sa_acp_avail_models(const void *ac) { return pic_acp_available_models((const pic_acp_conn *)ac); }

static const char *sa_acp_avail_efforts(const void *ac) { return pic_acp_available_efforts((const pic_acp_conn *)ac); }

static const pic_sub_driver sa_default_acp_driver = {
    .name = "acp",
    .open = sa_acp_open,
    .session_new = sa_acp_session_new,
    .session_load = sa_acp_session_load,
    .prompt = sa_acp_prompt,
    .prompt_ex = sa_acp_prompt_ex,
    .cancel = sa_acp_cancel,
    .close = sa_acp_close,
    .supports_system_prompt = sa_acp_supports_sys,
    .prepend_preamble = sa_acp_prepend,
    .agent_name = sa_acp_aname,
    .agent_version = sa_acp_aver,
    .active_model = sa_acp_active_model,
    .configure = sa_acp_configure,
    .active_effort = sa_acp_active_effort,
    .available_models = sa_acp_avail_models,
    .available_efforts = sa_acp_avail_efforts,
    .transport = pic_acp_harness_transport,
};

static pthread_mutex_t sa_drv_mu = PTHREAD_MUTEX_INITIALIZER;
static const pic_sub_driver *sa_drivers[SA_DRIVERS_MAX];
static size_t sa_ndrivers;

int pic_sub_driver_register(const pic_sub_driver *drv) {
    if (!drv || !drv->name || !drv->name[0] || !drv->open || !drv->session_new || !drv->prompt || !drv->cancel ||
        !drv->close) {
        return -1;
    }
    pthread_mutex_lock(&sa_drv_mu);
    for (size_t i = 0; i < sa_ndrivers; i++) {
        if (strcmp(sa_drivers[i]->name, drv->name) == 0) {
            sa_drivers[i] = drv;
            pthread_mutex_unlock(&sa_drv_mu);
            return 0;
        }
    }
    if (sa_ndrivers >= SA_DRIVERS_MAX) {
        pthread_mutex_unlock(&sa_drv_mu);
        return -1;
    }
    sa_drivers[sa_ndrivers++] = drv;
    pthread_mutex_unlock(&sa_drv_mu);
    return 0;
}

const pic_sub_driver *pic_sub_driver_find(const char *name) {
    const char *want = (name && *name) ? name : "acp";
    const pic_sub_driver *found = NULL;
    pthread_mutex_lock(&sa_drv_mu);
    for (size_t i = 0; i < sa_ndrivers; i++) {
        if (strcmp(sa_drivers[i]->name, want) == 0) {
            found = sa_drivers[i];
            break;
        }
    }
    pthread_mutex_unlock(&sa_drv_mu);
    if (!found && strcmp(want, "acp") == 0) {
        found = &sa_default_acp_driver;
    }
    return found;
}

/* ---- agent .md role loader ----------------------------------------------------------------- */

int pic_sub_role_name_valid(const char *name) {
    size_t n;
    if (!name || !*name) {
        return 0;
    }
    n = strlen(name);
    if (n > 64) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(islower(c) || isdigit(c) || c == '-' || c == '_')) {
            return 0;
        }
    }
    return 1;
}

static char *sa_trim_dup(const char *s, size_t len) {
    char *out;
    while (len > 0 && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) {
        s++;
        len--;
    }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        len--;
    }
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        s++;
        len -= 2;
    }
    out = malloc(len + 1);
    if (out) {
        memcpy(out, s, len);
        out[len] = '\0';
    }
    return out;
}

static void sa_parse_role_md(const char *raw, pic_sub_role *out) {
    const char *body = raw;
    if (strncmp(raw, "---\n", 4) == 0 || strncmp(raw, "---\r\n", 5) == 0) {
        const char *p = raw + (raw[3] == '\r' ? 5 : 4);
        const char *end = NULL;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            size_t tlen = llen;
            if (tlen > 0 && p[tlen - 1] == '\r') {
                tlen--;
            }
            if (tlen == 3 && memcmp(p, "---", 3) == 0) {
                end = nl ? nl + 1 : p + llen;
                break;
            }
            {
                const char *colon = memchr(p, ':', tlen);
                if (colon && colon > p) {
                    size_t klen = (size_t)(colon - p);
                    const char *v = colon + 1;
                    size_t vlen = tlen - klen - 1;
                    while (klen > 0 && (p[klen - 1] == ' ' || p[klen - 1] == '\t')) {
                        klen--;
                    }
                    if (klen == 4 && memcmp(p, "name", 4) == 0) {
                        free(out->name);
                        out->name = sa_trim_dup(v, vlen);
                    } else if (klen == 11 && memcmp(p, "description", 11) == 0) {
                        free(out->description);
                        out->description = sa_trim_dup(v, vlen);
                    } else if (klen == 7 && memcmp(p, "harness", 7) == 0) {
                        free(out->harness);
                        out->harness = sa_trim_dup(v, vlen);
                    } else if (klen == 5 && memcmp(p, "model", 5) == 0) {
                        free(out->model);
                        out->model = sa_trim_dup(v, vlen);
                    } else if (klen == 8 && memcmp(p, "thinking", 8) == 0) {
                        free(out->thinking);
                        out->thinking = sa_trim_dup(v, vlen);
                    } else if (klen == 14 && memcmp(p, "permissionMode", 14) == 0) {
                        free(out->permission_mode);
                        out->permission_mode = sa_trim_dup(v, vlen);
                    } else if (klen == 8 && memcmp(p, "maxTurns", 8) == 0) {
                        char *s = sa_trim_dup(v, vlen);
                        if (s) {
                            char *ep = NULL;
                            long n;
                            errno = 0;
                            n = strtol(s, &ep, 10);
                            if (!errno && ep && !*ep && n > 0 && n <= 1000000) {
                                out->max_turns = n;
                            }
                            free(s);
                        }
                    } else if (klen == 8 && memcmp(p, "maxSpend", 8) == 0) {
                        char *s = sa_trim_dup(v, vlen);
                        if (s) {
                            char *ep = NULL;
                            double d = strtod(s, &ep);
                            if (ep && !*ep && isfinite(d) && d > 0.0) {
                                out->max_spend = d;
                            }
                            free(s);
                        }
                    }
                }
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        if (end) {
            body = end;
        }
    }
    while (*body == '\r' || *body == '\n' || *body == ' ' || *body == '\t') {
        body++;
    }
    if (*body) {
        size_t len = strlen(body);
        while (len > 0 && (body[len - 1] == '\r' || body[len - 1] == '\n' || body[len - 1] == ' ' ||
                           body[len - 1] == '\t')) {
            len--;
        }
        if (len > 0) {
            out->system_prompt = malloc(len + 1);
            if (out->system_prompt) {
                memcpy(out->system_prompt, body, len);
                out->system_prompt[len] = '\0';
            }
        }
    }
}

void pic_sub_role_free(pic_sub_role *r) {
    if (!r) {
        return;
    }
    free(r->name);
    free(r->description);
    free(r->harness);
    free(r->model);
    free(r->thinking);
    free(r->permission_mode);
    free(r->system_prompt);
    free(r->source_path);
    memset(r, 0, sizeof *r);
}

int pic_sub_role_load(const char *workspace, const char *name, pic_sub_role *out, char *err, size_t errcap) {
    char cands[3][PATH_MAX];
    size_t nc = 0;
    const char *home = getenv("HOME");
    memset(out, 0, sizeof *out);
    if (!pic_sub_role_name_valid(name)) {
        sa_errf(err, errcap, "invalid agent name '%s' (must match [a-z0-9_-]{1,64})", name ? name : "");
        return -1;
    }
    if (workspace && *workspace && pic_project_trusted(workspace)) {
        if (snprintf(cands[nc], sizeof cands[nc], "%s/.pic/agents/%s.md", workspace, name) < (int)sizeof cands[nc]) {
            nc++;
        }
        if (snprintf(cands[nc], sizeof cands[nc], "%s/.claude/agents/%s.md", workspace, name) < (int)sizeof cands[nc]) {
            nc++;
        }
    }
    if (home && *home) {
        if (snprintf(cands[nc], sizeof cands[nc], "%s/.pic/agents/%s.md", home, name) < (int)sizeof cands[nc]) {
            nc++;
        }
    }
    for (size_t i = 0; i < nc; i++) {
        size_t len = 0;
        char *raw = pic_input_read(cands[i], SA_ROLE_FILE_MAX, 0, &len, NULL);
        if (raw) {
            sa_parse_role_md(raw, out);
            free(raw);
            out->source_path = strdup(cands[i]);
            if (!out->name) {
                out->name = strdup(name);
            }
            return 0;
        }
    }
    sa_errf(err, errcap, "agent definition '%s' not found", name);
    return 1;
}

char *pic_sub_compose_prompt_ex(int terse, const char *global_prompt, const char *role_body, const char *inline_prompt,
                                const char *mode) {
    if (mode && strcmp(mode, "override") == 0) {
        if (inline_prompt && *inline_prompt) {
            return strdup(inline_prompt);
        }
        if (role_body && *role_body) {
            return strdup(role_body);
        }
        return NULL;
    }
    {
        const char *parts[4];
        size_t np = 0, total = 0;
        char *out, *dst;
        if (terse) {
            parts[np++] = pic_subagent_terse_prompt;
        }
        if (global_prompt && *global_prompt) {
            parts[np++] = global_prompt;
        }
        if (role_body && *role_body) {
            parts[np++] = role_body;
        }
        if (inline_prompt && *inline_prompt) {
            parts[np++] = inline_prompt;
        }
        if (np == 0) {
            return NULL;
        }
        for (size_t i = 0; i < np; i++) {
            total += strlen(parts[i]) + (i > 0 ? 2 : 0);
        }
        out = malloc(total + 1);
        if (!out) {
            return NULL;
        }
        dst = out;
        for (size_t i = 0; i < np; i++) {
            size_t len = strlen(parts[i]);
            if (i > 0) {
                *dst++ = '\n';
                *dst++ = '\n';
            }
            memcpy(dst, parts[i], len);
            dst += len;
        }
        *dst = '\0';
        return out;
    }
}

char *pic_sub_compose_prompt(int terse, const char *role_body) {
    return pic_sub_compose_prompt_ex(terse, NULL, role_body, NULL, "append");
}

/* ---- live subagent registry & worker loop -------------------------------------------------- */

typedef struct {
    char child_id[128];
    char parent_id[128];
    char state[32];
    char title[160];
    double cost_usd;
    int has_cost;
} sa_descendant;

typedef struct {
    char *mime;
    char *data_b64;
} sa_img_owned;

typedef struct {
    char *text;
    sa_img_owned *images;
    size_t nimages;
} sa_prompt_item;

typedef struct {
    char kind[16];   /* "user", "assistant", "thought", "tool", "permission", "error" */
    char id[128];    /* toolCallId for "tool" */
    char title[256]; /* tool or permission title */
    char status[32]; /* tool status or permission state */
    char *text;      /* text for user/assistant/thought/error */
    size_t text_len;
    size_t text_cap;
} sa_tx_item;

typedef struct {
    int used;
    char id[PIC_SUBAGENT_ID_CAP];
    char parent_session[64];
    long long parent_effect;
    char db_path[PATH_MAX];
    char workspace[PATH_MAX];
    char harness[64];
    char kind[16];      /* "subagent" or "subharness" */
    char transport[16]; /* "stdio" or "remote" */
    char protocol[32];
    char role_name[68];
    char model[160];
    char thinking[64];
    char available_models[1024];
    char available_efforts[256];
    char context_mode[16];
    char permission_mode[24];
    char deliver_mode[16];
    char system_prompt_mode[16];
    int is_portal;
    int resume_existing;
    char title[160];
    char agent_name[128];
    char child_session_id[128];
    char state[24];
    long max_turns;
    double max_spend;
    int timeout_ms;
    int depth;
    const pic_sub_driver *drv;
    char *system_prompt; /* composed terse + global + role + inline */
    char *initial_task;

    /* Synchronization & worker lifecycle */
    pthread_mutex_t mu;
    pthread_cond_t ready_cond;
    pthread_cond_t cmd_cond;
    pthread_cond_t turn_cond;
    pthread_cond_t perm_cond;
    pthread_cond_t cfg_cond;
    pthread_t thread;
    int thread_started;   /* guarded by sa_reg_mu */
    int joined;           /* guarded by sa_reg_mu */
    int join_in_progress; /* guarded by sa_reg_mu */
    int refs;             /* guarded by sa_reg_mu; freed only when joined && refs == 0 */
    int stop_pipe[2];
    int turn_pipe[2];

    /* Ready handshake */
    int ready;
    int ready_ok;
    char ready_err[PIC_ERR_CAP];

    /* Turn FIFO queue & stop controls (protected by mu) */
    sa_prompt_item prompt_q[SA_QUEUE_MAX];
    size_t prompt_q_head;
    size_t prompt_q_count;
    int pending_wait_ack;
    int cancel_for_steer;
    int cancel_requested;
    int terminate_requested;
    int shutdown_requested;
    char stop_reason[PIC_ERR_CAP];
    int terminated;
    int busy;
    int turn_finishing;
    int ctrl_backlog;
    int completed_turns;
    int total_turns;

    /* Live reconfiguration handshake (protected by mu) */
    int cfg_active;
    int cfg_pending;
    int cfg_done;
    int cfg_rc;
    char cfg_model[160];
    char cfg_thinking[64];
    char cfg_perm[24];
    char cfg_err[PIC_ERR_CAP];

    /* Live permission wait state (protected by mu) */
    int perm_waiting;
    int perm_decided;
    int perm_ask_settled;
    uint64_t perm_wake_gen;
    char perm_decision[24];
    char perm_option_id[128];
    char perm_by[24];
    char pending_ask_id[PIC_ASK_ID_LEN + 1];
    char pending_perm_title[256];
    long long pending_ask_expires_ms;
    long long perm_seq;

    /* Streaming accumulators & structured transcript (protected by mu) */
    char *out_buf;
    size_t out_len;
    size_t out_cap;
    int out_truncated;
    char tool_summary[SA_TOOLS_SUMMARY_CAP];
    char active_tool[180];
    int tool_count;
    sa_descendant descendants[SA_DESCENDANTS_MAX];
    size_t ndescendants;
    long long started_ms;
    long long updated_ms;
    long long input_tokens;
    long long output_tokens;
    long long context_used;
    long long context_size;
    char quota_json[PIC_ACP_QUOTA_CAP];
    double turn_base_cost;
    double cost_usd;
    int has_cost;
    long long last_flush_ms;
    long long last_ctrl_ack;
    int stop_hook_fired;
    sa_tx_item *tx_items;
    size_t tx_count;
    size_t tx_cap;
    size_t tx_bytes;
} sa_live;

static pthread_mutex_t sa_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sa_join_cond = PTHREAD_COND_INITIALIZER;
static sa_live *sa_slots[SA_LIVE_MAX];
static int sa_atexit_registered;
static pthread_t sa_watcher_tid;
static int sa_watcher_running;
static int sa_watcher_stop;
static int sa_ctrl_wake[2] = {-1, -1};

/* Main-thread safe push event queue + self-pipe for subagent_update events. */
static pthread_mutex_t sa_ev_mu = PTHREAD_MUTEX_INITIALIZER;
static int sa_ev_pipe[2] = {-1, -1};
static char *sa_ev_ring[SA_EV_QUEUE_CAP];
static size_t sa_ev_head;
static size_t sa_ev_count;

static void sa_start_watcher_locked(void);
static void sa_free_live(sa_live *h);
static sa_live *sa_find_live_locked(const char *id);

static void sa_prompt_item_free(sa_prompt_item *it) {
    if (!it) {
        return;
    }
    free(it->text);
    for (size_t i = 0; i < it->nimages; i++) {
        free(it->images[i].mime);
        free(it->images[i].data_b64);
    }
    free(it->images);
    memset(it, 0, sizeof *it);
}

static int sa_prompt_item_make(sa_prompt_item *out, const char *msg, const pic_acp_image *images, size_t nimages) {
    memset(out, 0, sizeof *out);
    out->text = strdup(msg ? msg : "");
    if (!out->text) {
        return -1;
    }
    if (nimages > 0 && images) {
        out->images = calloc(nimages, sizeof *out->images);
        if (!out->images) {
            sa_prompt_item_free(out);
            return -1;
        }
        out->nimages = nimages;
        for (size_t i = 0; i < nimages; i++) {
            out->images[i].mime = images[i].mime ? strdup(images[i].mime) : NULL;
            out->images[i].data_b64 = images[i].data_b64 ? strdup(images[i].data_b64) : NULL;
            if (!out->images[i].mime || !out->images[i].data_b64) {
                sa_prompt_item_free(out);
                return -1;
            }
        }
    }
    return 0;
}

static void sa_q_clear_locked(sa_live *h) {
    for (size_t i = 0; i < h->prompt_q_count; i++) {
        size_t idx = (h->prompt_q_head + i) % SA_QUEUE_MAX;
        sa_prompt_item_free(&h->prompt_q[idx]);
    }
    h->prompt_q_head = 0;
    h->prompt_q_count = 0;
}

static int sa_q_push_back_ex_locked(sa_live *h, const char *msg, const pic_acp_image *images, size_t nimages) {
    sa_prompt_item item;
    if ((!msg && nimages == 0) || h->prompt_q_count >= SA_QUEUE_MAX) {
        return -1;
    }
    if (sa_prompt_item_make(&item, msg, images, nimages) != 0) {
        return -1;
    }
    h->prompt_q[(h->prompt_q_head + h->prompt_q_count) % SA_QUEUE_MAX] = item;
    h->prompt_q_count++;
    return 0;
}

static int sa_q_push_back_locked(sa_live *h, const char *msg) {
    return sa_q_push_back_ex_locked(h, msg, NULL, 0);
}

static int sa_q_push_interrupt_ex_locked(sa_live *h, const char *msg, const pic_acp_image *images, size_t nimages) {
    sa_prompt_item item;
    if (!msg && nimages == 0) {
        return -1;
    }
    if (sa_prompt_item_make(&item, msg, images, nimages) != 0) {
        return -1;
    }
    sa_q_clear_locked(h);
    h->prompt_q[0] = item;
    h->prompt_q_head = 0;
    h->prompt_q_count = 1;
    return 0;
}

static int sa_q_push_interrupt_locked(sa_live *h, const char *msg) {
    return sa_q_push_interrupt_ex_locked(h, msg, NULL, 0);
}

static int sa_q_pop_front_ex_locked(sa_live *h, sa_prompt_item *out) {
    memset(out, 0, sizeof *out);
    if (h->prompt_q_count == 0) {
        return 0;
    }
    *out = h->prompt_q[h->prompt_q_head];
    memset(&h->prompt_q[h->prompt_q_head], 0, sizeof h->prompt_q[h->prompt_q_head]);
    h->prompt_q_head = (h->prompt_q_head + 1) % SA_QUEUE_MAX;
    h->prompt_q_count--;
    return 1;
}

/* ---- structured live transcript helpers (bounded at SA_TRANSCRIPT_CAP, caller holds h->mu) - */

static size_t sa_tx_item_cost(const sa_tx_item *it) {
    return 48 + strlen(it->kind) + strlen(it->id) + strlen(it->title) + strlen(it->status) + it->text_len;
}

static void sa_tx_free_locked(sa_live *h) {
    for (size_t i = 0; i < h->tx_count; i++) {
        free(h->tx_items[i].text);
    }
    free(h->tx_items);
    h->tx_items = NULL;
    h->tx_count = 0;
    h->tx_cap = 0;
    h->tx_bytes = 0;
}

static void sa_tx_evict_locked(sa_live *h, size_t need) {
    while (h->tx_count > 0 && h->tx_bytes + need > SA_TRANSCRIPT_CAP) {
        size_t c = sa_tx_item_cost(&h->tx_items[0]);
        free(h->tx_items[0].text);
        h->tx_bytes = h->tx_bytes > c ? h->tx_bytes - c : 0;
        if (h->tx_count > 1) {
            memmove(&h->tx_items[0], &h->tx_items[1], (h->tx_count - 1) * sizeof h->tx_items[0]);
        }
        h->tx_count--;
    }
}

static sa_tx_item *sa_tx_push_locked(sa_live *h, const char *kind) {
    if (h->tx_count == h->tx_cap) {
        size_t ncap = h->tx_cap ? h->tx_cap * 2 : 16;
        sa_tx_item *ni = realloc(h->tx_items, ncap * sizeof *ni);
        if (!ni) {
            return NULL;
        }
        h->tx_items = ni;
        h->tx_cap = ncap;
    }
    {
        sa_tx_item *it = &h->tx_items[h->tx_count++];
        memset(it, 0, sizeof *it);
        (void)snprintf(it->kind, sizeof it->kind, "%s", kind);
        h->tx_bytes += 48 + strlen(it->kind);
        return it;
    }
}

static void sa_tx_append_text_locked(sa_live *h, const char *kind, const char *clean, size_t len, int coalesce) {
    sa_tx_item *it;
    if (!clean || len == 0) {
        return;
    }
    if (len > SA_TRANSCRIPT_CAP / 2) {
        len = pic_utf8_clip(clean, SA_TRANSCRIPT_CAP / 2);
        if (len == 0) {
            return;
        }
    }
    sa_tx_evict_locked(h, len + 64);
    if (coalesce && h->tx_count > 0 && strcmp(h->tx_items[h->tx_count - 1].kind, kind) == 0) {
        it = &h->tx_items[h->tx_count - 1];
    } else {
        it = sa_tx_push_locked(h, kind);
        if (!it) {
            return;
        }
    }
    if (it->text_len + len > SA_TRANSCRIPT_CAP - 128) {
        size_t avail = (SA_TRANSCRIPT_CAP - 128) > it->text_len ? (SA_TRANSCRIPT_CAP - 128) - it->text_len : 0;
        len = pic_utf8_clip(clean, avail);
        if (len == 0) {
            return;
        }
    }
    if (it->text_len + len + 1 > it->text_cap) {
        size_t ncap = it->text_cap ? it->text_cap * 2 : 256;
        while (ncap < it->text_len + len + 1) {
            ncap *= 2;
        }
        char *nb = realloc(it->text, ncap);
        if (!nb) {
            return;
        }
        it->text = nb;
        it->text_cap = ncap;
    }
    memcpy(it->text + it->text_len, clean, len);
    it->text_len += len;
    it->text[it->text_len] = '\0';
    h->tx_bytes += len;
}

static void sa_tx_upsert_tool_locked(sa_live *h, const char *tid, const char *title, const char *kind,
                                     const char *status, char *resolved_title, size_t resolved_cap) {
    sa_tx_item *it = NULL;
    const char *fallback = (title && *title) ? title : (kind && *kind) ? kind : "tool";
    if (resolved_title && resolved_cap) {
        resolved_title[0] = '\0';
    }
    if (tid && *tid) {
        for (size_t i = h->tx_count; i > 0; i--) {
            sa_tx_item *cand = &h->tx_items[i - 1];
            if (strcmp(cand->kind, "tool") == 0 && strcmp(cand->id, tid) == 0) {
                it = cand;
                break;
            }
        }
    }
    if (!it) {
        sa_tx_evict_locked(h, 256);
        it = sa_tx_push_locked(h, "tool");
        if (!it) {
            if (resolved_title && resolved_cap) {
                (void)snprintf(resolved_title, resolved_cap, "%s", fallback);
            }
            return;
        }
        if (tid && *tid) {
            (void)snprintf(it->id, sizeof it->id, "%s", tid);
            h->tx_bytes += strlen(it->id);
        }
        h->tool_count++;
        (void)snprintf(it->title, sizeof it->title, "%s", fallback);
        h->tx_bytes += strlen(it->title);
    } else if (title && *title && strcmp(title, "tool") != 0) {
        size_t old_len = strlen(it->title);
        h->tx_bytes = h->tx_bytes > old_len ? h->tx_bytes - old_len : 0;
        (void)snprintf(it->title, sizeof it->title, "%s", title);
        h->tx_bytes += strlen(it->title);
    } else if (!it->title[0]) {
        (void)snprintf(it->title, sizeof it->title, "%s", fallback);
        h->tx_bytes += strlen(it->title);
    }
    if (status && *status) {
        size_t old_len = strlen(it->status);
        h->tx_bytes = h->tx_bytes > old_len ? h->tx_bytes - old_len : 0;
        (void)snprintf(it->status, sizeof it->status, "%s", status);
        h->tx_bytes += strlen(it->status);
    } else if (!it->status[0]) {
        (void)snprintf(it->status, sizeof it->status, "in_progress");
        h->tx_bytes += strlen(it->status);
    }
    if (resolved_title && resolved_cap) {
        (void)snprintf(resolved_title, resolved_cap, "%s", it->title[0] ? it->title : fallback);
    }
}

static void sa_tool_summary_rebuild_locked(sa_live *h) {
    size_t cap = sizeof h->tool_summary;
    size_t first_idx = h->tx_count;
    size_t total = 0;
    for (size_t i = h->tx_count; i > 0; i--) {
        const sa_tx_item *it = &h->tx_items[i - 1];
        size_t elen;
        if (strcmp(it->kind, "tool") != 0) {
            continue;
        }
        elen = strlen(it->title) + (it->status[0] ? strlen(it->status) + 3 : 0);
        if (total > 0 && total + 2 + elen >= cap) {
            break;
        }
        total += (total > 0 ? 2 : 0) + elen;
        first_idx = i - 1;
        if (total + 1 >= cap) {
            break;
        }
    }
    h->tool_summary[0] = '\0';
    if (first_idx >= h->tx_count) {
        return;
    }
    {
        size_t cur = 0;
        for (size_t i = first_idx; i < h->tx_count; i++) {
            const sa_tx_item *it = &h->tx_items[i];
            char entry[320];
            int n;
            if (strcmp(it->kind, "tool") != 0) {
                continue;
            }
            (void)snprintf(entry, sizeof entry, "%s%s%s%s", it->title, it->status[0] ? " (" : "", it->status,
                           it->status[0] ? ")" : "");
            n = snprintf(h->tool_summary + cur, cap - cur, "%s%s", cur ? "; " : "", entry);
            if (n < 0 || (size_t)n >= cap - cur) {
                h->tool_summary[cap - 1] = '\0';
                break;
            }
            cur += (size_t)n;
        }
    }
}

static void sa_make_title_snippet(const char *msg, char *out, size_t cap, size_t max_bytes) {
    char raw[256];
    size_t n = 0;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    if (!msg) {
        return;
    }
    while (*msg == ' ' || *msg == '\t' || *msg == '\r' || *msg == '\n') {
        msg++;
    }
    for (const unsigned char *p = (const unsigned char *)msg; *p && n + 1 < sizeof raw; p++) {
        if (*p == '\r' || *p == '\n' || *p == '\t') {
            if (n > 0 && raw[n - 1] != ' ') {
                raw[n++] = ' ';
            }
        } else {
            raw[n++] = (char)*p;
        }
    }
    while (n > 0 && raw[n - 1] == ' ') {
        n--;
    }
    raw[n] = '\0';
    pic_acp_sanitize(raw, out, cap, max_bytes);
}

static int sa_is_generic_portal_title_locked(const sa_live *h) {
    return h && h->is_portal && (!h->title[0] || strncmp(h->title, "Portal (", 8) == 0);
}

static void sa_tx_push_perm_locked(sa_live *h, const char *title, const char *state) {
    sa_tx_item *it;
    sa_tx_evict_locked(h, 256);
    it = sa_tx_push_locked(h, "permission");
    if (!it) {
        return;
    }
    if (title && *title) {
        (void)snprintf(it->title, sizeof it->title, "%s", title);
        h->tx_bytes += strlen(it->title);
    }
    (void)snprintf(it->status, sizeof it->status, "%s", state && *state ? state : "pending");
    h->tx_bytes += strlen(it->status);
}

static void sa_tx_settle_perm_locked(sa_live *h, const char *state) {
    for (size_t i = h->tx_count; i > 0; i--) {
        sa_tx_item *it = &h->tx_items[i - 1];
        if (strcmp(it->kind, "permission") == 0 && strcmp(it->status, "pending") == 0) {
            size_t old_len = strlen(it->status);
            h->tx_bytes = h->tx_bytes > old_len ? h->tx_bytes - old_len : 0;
            (void)snprintf(it->status, sizeof it->status, "%s", state && *state ? state : "denied");
            h->tx_bytes += strlen(it->status);
            return;
        }
    }
}

static void sa_tx_hydrate_locked(sa_live *h, sqlite3 *db, const char *tx_json) {
    sqlite3_stmt *q = NULL;
    if (!h || !db || !tx_json || tx_json[0] != '[') {
        return;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT coalesce(json_extract(value,'$.kind'),''), coalesce(json_extract(value,'$.id'),''),"
            " coalesce(json_extract(value,'$.title'),''), coalesce(json_extract(value,'$.status'),''),"
            " coalesce(json_extract(value,'$.state'),''), coalesce(json_extract(value,'$.text'),'')"
            " FROM json_each(?1) WHERE json_valid(?1)",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, tx_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *kind = (const char *)sqlite3_column_text(q, 0);
            const char *tid = (const char *)sqlite3_column_text(q, 1);
            const char *title = (const char *)sqlite3_column_text(q, 2);
            const char *status = (const char *)sqlite3_column_text(q, 3);
            const char *pstate = (const char *)sqlite3_column_text(q, 4);
            const char *text = (const char *)sqlite3_column_text(q, 5);
            if (!kind || !*kind) {
                continue;
            }
            if (strcmp(kind, "tool") == 0) {
                sa_tx_item *it;
                sa_tx_evict_locked(h, 256);
                it = sa_tx_push_locked(h, "tool");
                if (it) {
                    (void)snprintf(it->id, sizeof it->id, "%s", tid ? tid : "");
                    (void)snprintf(it->title, sizeof it->title, "%s", title ? title : "tool");
                    (void)snprintf(it->status, sizeof it->status, "%s", status ? status : "completed");
                    h->tx_bytes += strlen(it->id) + strlen(it->title) + strlen(it->status);
                }
            } else if (strcmp(kind, "permission") == 0) {
                sa_tx_push_perm_locked(h, title && *title ? title : "permission",
                                       pstate && *pstate ? pstate : "allowed");
            } else if (text && *text) {
                sa_tx_append_text_locked(h, kind, text, strlen(text), 0);
            }
        }
    }
    sqlite3_finalize(q);
}

static void sa_tx_append_item_json(sqlite3_str *s, const sa_tx_item *it, size_t max_text_len) {
    sqlite3_str_appendall(s, "{\"kind\":");
    pic_rpc_quote(s, it->kind);
    if (strcmp(it->kind, "tool") == 0) {
        sqlite3_str_appendall(s, ",\"id\":");
        pic_rpc_quote(s, it->id);
        sqlite3_str_appendall(s, ",\"title\":");
        pic_rpc_quote(s, it->title);
        sqlite3_str_appendall(s, ",\"status\":");
        pic_rpc_quote(s, it->status);
    } else if (strcmp(it->kind, "permission") == 0) {
        sqlite3_str_appendall(s, ",\"title\":");
        pic_rpc_quote(s, it->title);
        sqlite3_str_appendall(s, ",\"state\":");
        pic_rpc_quote(s, it->status);
    } else {
        const char *txt = it->text ? it->text : "";
        sqlite3_str_appendall(s, ",\"text\":");
        if (max_text_len < it->text_len) {
            size_t clip = pic_utf8_clip(txt, max_text_len);
            char *tmp = malloc(clip + 1);
            if (tmp) {
                memcpy(tmp, txt, clip);
                tmp[clip] = '\0';
                pic_rpc_quote(s, tmp);
                free(tmp);
            } else {
                pic_rpc_quote(s, "");
            }
        } else {
            pic_rpc_quote(s, txt);
        }
    }
    sqlite3_str_appendall(s, "}");
}

static char *sa_tx_to_json_locked(const sa_live *h) {
    size_t start = 0;
    for (;;) {
        sqlite3_str *s = sqlite3_str_new(NULL);
        char *raw;
        sqlite3_str_appendall(s, "[");
        for (size_t i = start; i < h->tx_count; i++) {
            if (i > start) {
                sqlite3_str_appendall(s, ",");
            }
            sa_tx_append_item_json(s, &h->tx_items[i], h->tx_items[i].text_len);
        }
        sqlite3_str_appendall(s, "]");
        raw = sqlite3_str_finish(s);
        if (!raw) {
            return strdup("[]");
        }
        if (strlen(raw) <= SA_TRANSCRIPT_CAP) {
            char *out = strdup(raw);
            sqlite3_free(raw);
            return out ? out : strdup("[]");
        }
        sqlite3_free(raw);
        if (start + 1 < h->tx_count) {
            start++;
            continue;
        }
        /* Even the single newest item's escaped JSON exceeded SA_TRANSCRIPT_CAP: trim its text
         * on a clean UTF-8 boundary until the serialized JSON fits within SA_TRANSCRIPT_CAP. */
        if (h->tx_count > 0) {
            const sa_tx_item *last = &h->tx_items[h->tx_count - 1];
            size_t limit = last->text_len / 2;
            while (limit > 0) {
                sqlite3_str *ts = sqlite3_str_new(NULL);
                char *traw;
                sqlite3_str_appendall(ts, "[");
                sa_tx_append_item_json(ts, last, limit);
                sqlite3_str_appendall(ts, "]");
                traw = sqlite3_str_finish(ts);
                if (traw && strlen(traw) <= SA_TRANSCRIPT_CAP) {
                    char *out = strdup(traw);
                    sqlite3_free(traw);
                    return out ? out : strdup("[]");
                }
                sqlite3_free(traw);
                limit /= 2;
            }
        }
        return strdup("[]");
    }
}

/* ---- descriptive slug ID generation & unique suffix/prefix resolution ---------------------- */

static int sa_id_exists(const char *db_path, const char *cand) {
    int exists = 0;
    pthread_mutex_lock(&sa_reg_mu);
    if (sa_find_live_locked(cand) != NULL) {
        exists = 1;
    }
    pthread_mutex_unlock(&sa_reg_mu);
    if (exists) {
        return 1;
    }
    if (db_path && *db_path && access(db_path, R_OK) == 0) {
        pic_store s;
        int tbl = 0, has_new = 0;
        if (sa_open_db_ro(db_path, &s, &tbl, &has_new, NULL, 0) == 0) {
            if (tbl) {
                sqlite3_stmt *q = NULL;
                if (sqlite3_prepare_v2(s.db, "SELECT 1 FROM pic_subagent WHERE id = ?1", -1, &q, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(q, 1, cand, -1, SQLITE_STATIC);
                    if (sqlite3_step(q) == SQLITE_ROW) {
                        exists = 1;
                    }
                }
                sqlite3_finalize(q);
            }
            pic_close(&s);
        }
    }
    return exists;
}

static void sa_rand_hex4(char out[5]) {
    unsigned char raw[2] = {0, 0};
    static pthread_mutex_t fallback_mu = PTHREAD_MUTEX_INITIALIZER;
    static unsigned fallback_seq = 0;
    if (pic_platform_get()->entropy(raw, sizeof raw) == 0) {
        (void)snprintf(out, 5, "%02x%02x", raw[0], raw[1]);
    } else {
        pthread_mutex_lock(&fallback_mu);
        fallback_seq = (fallback_seq + 1u) & 0xffffu;
        (void)snprintf(out, 5, "%04x", fallback_seq);
        pthread_mutex_unlock(&fallback_mu);
    }
}

static void sa_slug_parts(const char *harness, const char *ctx_mode, const char *name_hint, const char *title,
                          const char *role_name, const char *task, char prefix[32], char slug[36]) {
    prefix[0] = '\0';
    slug[0] = '\0';
    if (harness && strcmp(harness, "pic") == 0 && ctx_mode && strcmp(ctx_mode, "fork") == 0) {
        (void)snprintf(prefix, 32, "pic-fork");
    } else if (harness && *harness) {
        size_t pn = 0;
        for (const unsigned char *p = (const unsigned char *)harness; *p && pn < 24; p++) {
            unsigned char c = (unsigned char)tolower(*p);
            if (islower(c) || isdigit(c) || c == '-' || c == '_') {
                prefix[pn++] = (char)c;
            } else if (c == '.' && (pn == 0 || prefix[pn - 1] != '.')) {
                prefix[pn++] = '.';
            }
        }
        while (pn > 0 && prefix[pn - 1] == '.') {
            pn--;
        }
        prefix[pn] = '\0';
        if (!prefix[0] || !(islower((unsigned char)prefix[0]) || isdigit((unsigned char)prefix[0]))) {
            (void)snprintf(prefix, 32, "agent");
        }
    } else {
        (void)snprintf(prefix, 32, "pic");
    }

    if (name_hint && *name_hint) {
        sa_slugify(name_hint, 0, 0, slug, 36, 28);
    }
    if (!slug[0] && title && *title) {
        sa_slugify(title, 0, 0, slug, 36, 28);
    }
    if (!slug[0] && role_name && *role_name) {
        sa_slugify(role_name, 0, 0, slug, 36, 28);
    }
    if (!slug[0] && task && *task) {
        sa_slugify(task, 1, 4, slug, 36, 28);
    }
    if (!slug[0]) {
        char hx[5];
        sa_rand_hex4(hx);
        (void)snprintf(slug, 36, "task-%s", hx);
    }
}

static void sa_slug_candidate(const char *prefix, const char *slug, int attempt, char *out, size_t cap) {
    char cand[PIC_SUBAGENT_ID_CAP] = "";
    if (attempt <= 0) {
        (void)snprintf(cand, sizeof cand, "%s/%s", prefix, slug);
    } else if (attempt <= 98) {
        char suf[16], trimmed[36];
        size_t max_slug;
        (void)snprintf(suf, sizeof suf, "-%d", attempt + 1);
        max_slug = 63 - strlen(prefix) - 1 - strlen(suf);
        (void)snprintf(trimmed, sizeof trimmed, "%.*s",
                       (int)(max_slug < sizeof trimmed - 1 ? max_slug : sizeof trimmed - 1), slug);
        while (trimmed[0] && trimmed[strlen(trimmed) - 1] == '-') {
            trimmed[strlen(trimmed) - 1] = '\0';
        }
        (void)snprintf(cand, sizeof cand, "%s/%s%s", prefix, trimmed[0] ? trimmed : "t", suf);
    } else {
        char hx[5], trimmed[36];
        size_t max_slug = 63 - strlen(prefix) - 1 - 5;
        sa_rand_hex4(hx);
        (void)snprintf(trimmed, sizeof trimmed, "%.*s",
                       (int)(max_slug < sizeof trimmed - 1 ? max_slug : sizeof trimmed - 1), slug);
        while (trimmed[0] && trimmed[strlen(trimmed) - 1] == '-') {
            trimmed[strlen(trimmed) - 1] = '\0';
        }
        (void)snprintf(cand, sizeof cand, "%s/%s-%s", prefix, trimmed[0] ? trimmed : "t", hx);
    }
    if (!pic_sub_id_valid(cand)) {
        char hx[5];
        sa_rand_hex4(hx);
        (void)snprintf(cand, sizeof cand, "agent/task-%s", hx);
    }
    (void)snprintf(out, cap, "%s", cand);
}

static void sa_gen_slug_id(const char *db_path, const char *prefix, const char *slug, char *out, size_t cap) {
    char cand[PIC_SUBAGENT_ID_CAP];
    for (int attempt = 0; attempt < 105; attempt++) {
        sa_slug_candidate(prefix, slug, attempt, cand, sizeof cand);
        if (!sa_id_exists(db_path, cand)) {
            (void)snprintf(out, cap, "%s", cand);
            return;
        }
    }
    sa_slug_candidate(prefix, slug, 105, out, cap);
}

static void sa_add_match(char hits[2][PIC_SUBAGENT_ID_CAP], int *nhits, const char *cand) {
    for (int i = 0; i < *nhits && i < 2; i++) {
        if (strcmp(hits[i], cand) == 0) {
            return;
        }
    }
    if (*nhits < 2) {
        (void)snprintf(hits[*nhits], PIC_SUBAGENT_ID_CAP, "%s", cand);
    }
    (*nhits)++;
}

static int sa_match_suffix(const char *full_id, const char *needle) {
    const char *sl = strchr(full_id, '/');
    return sl && strcmp(sl + 1, needle) == 0;
}

static int sa_match_prefix(const char *full_id, const char *needle) {
    size_t nlen = strlen(needle);
    return nlen > 0 && strncmp(full_id, needle, nlen) == 0;
}

/* Resolves RAW_ID to a canonical subagent ID in OUT: exact match first, then unique suffix
 * ("acp-exports" -> "claude/acp-exports"), then unique prefix. */
static int sa_resolve_id(const char *db_path, const char *raw_id, const char *parent_filter, char *out, size_t cap,
                         char *err, size_t errcap) {
    char suf_hits[2][PIC_SUBAGENT_ID_CAP], pre_hits[2][PIC_SUBAGENT_ID_CAP];
    int nsuf = 0, npre = 0;
    if (out && cap) {
        out[0] = '\0';
    }
    if (!raw_id || !*raw_id) {
        sa_errf(err, errcap, "missing subagent id");
        return -1;
    }
    if (!sa_check_id(raw_id)) {
        sa_errf(err, errcap, "invalid subagent id '%s'", raw_id);
        return -1;
    }
    /* 1. Exact match in live slots (respecting parent_filter when provided). */
    pthread_mutex_lock(&sa_reg_mu);
    {
        sa_live *exact = sa_find_live_locked(raw_id);
        if (exact != NULL && (!parent_filter || !*parent_filter || strcmp(exact->parent_session, parent_filter) == 0)) {
            pthread_mutex_unlock(&sa_reg_mu);
            (void)snprintf(out, cap, "%s", raw_id);
            return 0;
        }
    }
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *s = sa_slots[i];
        if (!s || (parent_filter && *parent_filter && strcmp(s->parent_session, parent_filter) != 0)) {
            continue;
        }
        if (sa_match_suffix(s->id, raw_id)) {
            sa_add_match(suf_hits, &nsuf, s->id);
        } else if (sa_match_prefix(s->id, raw_id)) {
            sa_add_match(pre_hits, &npre, s->id);
        }
    }
    pthread_mutex_unlock(&sa_reg_mu);

    /* 2. Exact match + suffix/prefix scan in pic_subagent (read-only safe). */
    if (db_path && *db_path && access(db_path, R_OK) == 0) {
        pic_store s;
        int tbl = 0, has_new = 0;
        if (sa_open_db_ro(db_path, &s, &tbl, &has_new, err, errcap) != 0) {
            return -1;
        }
        if (tbl) {
            sqlite3_stmt *q = NULL;
            const char *esql = (parent_filter && *parent_filter)
                                   ? "SELECT id FROM pic_subagent WHERE id = ?1 AND parent_session = ?2"
                                   : "SELECT id FROM pic_subagent WHERE id = ?1";
            if (sqlite3_prepare_v2(s.db, esql, -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, raw_id, -1, SQLITE_STATIC);
                if (parent_filter && *parent_filter) {
                    sqlite3_bind_text(q, 2, parent_filter, -1, SQLITE_STATIC);
                }
                if (sqlite3_step(q) == SQLITE_ROW) {
                    sqlite3_finalize(q);
                    pic_close(&s);
                    (void)snprintf(out, cap, "%s", raw_id);
                    return 0;
                }
            }
            sqlite3_finalize(q);
            q = NULL;
            {
                const char *sql = (parent_filter && *parent_filter)
                                      ? "SELECT id FROM pic_subagent WHERE parent_session = ?1"
                                      : "SELECT id FROM pic_subagent";
                if (sqlite3_prepare_v2(s.db, sql, -1, &q, NULL) == SQLITE_OK) {
                    if (parent_filter && *parent_filter) {
                        sqlite3_bind_text(q, 1, parent_filter, -1, SQLITE_STATIC);
                    }
                    while (sqlite3_step(q) == SQLITE_ROW) {
                        const char *cid = (const char *)sqlite3_column_text(q, 0);
                        if (!cid) {
                            continue;
                        }
                        if (sa_match_suffix(cid, raw_id)) {
                            sa_add_match(suf_hits, &nsuf, cid);
                        } else if (sa_match_prefix(cid, raw_id)) {
                            sa_add_match(pre_hits, &npre, cid);
                        }
                    }
                }
                sqlite3_finalize(q);
            }
        }
        pic_close(&s);
    }

    if (nsuf == 1) {
        (void)snprintf(out, cap, "%s", suf_hits[0]);
        return 0;
    }
    if (nsuf > 1) {
        sa_errf(err, errcap, "ambiguous subagent id '%s' (matches %s, %s)", raw_id, suf_hits[0], suf_hits[1]);
        return -1;
    }
    if (npre == 1) {
        (void)snprintf(out, cap, "%s", pre_hits[0]);
        return 0;
    }
    if (npre > 1) {
        sa_errf(err, errcap, "ambiguous subagent id '%s' (matches %s, %s)", raw_id, pre_hits[0], pre_hits[1]);
        return -1;
    }
    sa_errf(err, errcap, "no subagent with id %s", raw_id);
    return -1;
}

/* ---- subagent_update event push queue & pipe (Direction A: subagent -> TUI/RPC) ------------ */

static int sa_ev_ensure_pipe_locked(void) {
    if (sa_ev_pipe[0] < 0) {
        if (sa_make_pipe(sa_ev_pipe) != 0) {
            return -1;
        }
    }
    return sa_ev_pipe[0];
}

int pic_subagent_event_fd(void) {
    int fd;
    pthread_mutex_lock(&sa_ev_mu);
    fd = sa_ev_ensure_pipe_locked();
    pthread_mutex_unlock(&sa_ev_mu);
    return fd;
}

static void sa_ev_push_json(const char *json) {
    char *copy;
    if (!json || !*json) {
        return;
    }
    copy = strdup(json);
    if (!copy) {
        return;
    }
    pthread_mutex_lock(&sa_ev_mu);
    (void)sa_ev_ensure_pipe_locked();
    if (sa_ev_count == SA_EV_QUEUE_CAP) {
        free(sa_ev_ring[sa_ev_head]);
        sa_ev_ring[sa_ev_head] = NULL;
        sa_ev_head = (sa_ev_head + 1) % SA_EV_QUEUE_CAP;
        sa_ev_count--;
    }
    sa_ev_ring[(sa_ev_head + sa_ev_count) % SA_EV_QUEUE_CAP] = copy;
    sa_ev_count++;
    sa_pipe_signal(sa_ev_pipe[1]);
    pthread_mutex_unlock(&sa_ev_mu);
}

void pic_subagent_event_drain_cb(void (*cb)(void *ctx, const char *json), void *ctx) {
    char *batch[SA_EV_QUEUE_CAP];
    size_t n = 0;
    pthread_mutex_lock(&sa_ev_mu);
    sa_pipe_drain(sa_ev_pipe[0]);
    while (sa_ev_count > 0 && n < SA_EV_QUEUE_CAP) {
        batch[n++] = sa_ev_ring[sa_ev_head];
        sa_ev_ring[sa_ev_head] = NULL;
        sa_ev_head = (sa_ev_head + 1) % SA_EV_QUEUE_CAP;
        sa_ev_count--;
    }
    pthread_mutex_unlock(&sa_ev_mu);
    for (size_t i = 0; i < n; i++) {
        if (cb) {
            cb(ctx, batch[i]);
        }
        free(batch[i]);
    }
}

static void sa_ev_drain_store_cb(void *ctx, const char *json) {
    pic_store *s = ctx;
    if (s && s->events) {
        pic_ev_subagent_update(s, json);
    }
}

void pic_subagent_event_drain(pic_store *s) {
    pic_subagent_event_drain_cb(s ? sa_ev_drain_store_cb : NULL, s);
}

static void sa_push_ready_cb(void) {
    pic_events *e;
    if (!pic_events_is_main_thread()) {
        return;
    }
    e = pic_events_get_active();
    if (e) {
        pic_store tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.events = e;
        pic_subagent_event_drain(&tmp);
    } else {
        pic_subagent_event_drain(NULL);
    }
}

static void sa_wire_push_event(void) {
    int fd;
    pic_main_thread_ensure();
    fd = pic_subagent_event_fd();
    if (fd >= 0) {
        pic_push_fd = fd;
        pic_push_ready = sa_push_ready_cb;
    }
}

/* Must NEVER be called while holding sa_reg_mu or h->mu. */
static void sa_ev_emit_ex(sa_live *h, const char *state_override, const char *delta_kind, const char *delta_text) {
    char id[PIC_SUBAGENT_ID_CAP], psess[64], kind[16], harness[64], transport[16], ctxm[16];
    char title[160], model[160], thinking[64], pmode[24], st[24], active_tool[180], pperm_title[256];
    char quota_json[PIC_ACP_QUOTA_CAP];
    int running = 0, pending_perm = 0, tool_count = 0, has_cost = 0;
    long long started_ms = 0, updated_ms = 0, ctx_used = 0, ctx_size = 0;
    double cost_usd = 0.0;
    sqlite3_str *t;
    char *json;
    if (!h) {
        return;
    }
    pthread_mutex_lock(&sa_reg_mu);
    pthread_mutex_lock(&h->mu);
    (void)snprintf(id, sizeof id, "%s", h->id);
    (void)snprintf(psess, sizeof psess, "%s", h->parent_session);
    (void)snprintf(kind, sizeof kind, "%s", h->kind[0] ? h->kind : sa_kind_for(h->harness));
    (void)snprintf(harness, sizeof harness, "%s", h->harness);
    (void)snprintf(transport, sizeof transport, "%s", h->transport[0] ? h->transport : "stdio");
    (void)snprintf(ctxm, sizeof ctxm, "%s", h->context_mode[0] ? h->context_mode : "fresh");
    (void)snprintf(title, sizeof title, "%s", h->title);
    (void)snprintf(model, sizeof model, "%s", h->model);
    (void)snprintf(thinking, sizeof thinking, "%s", h->thinking);
    (void)snprintf(pmode, sizeof pmode, "%s", h->permission_mode[0] ? h->permission_mode : "read-only");
    (void)snprintf(st, sizeof st, "%s", (state_override && *state_override) ? state_override : h->state);
    (void)snprintf(active_tool, sizeof active_tool, "%s", h->active_tool);
    (void)snprintf(pperm_title, sizeof pperm_title, "%s", h->pending_perm_title);
    tool_count = h->tool_count;
    started_ms = h->started_ms;
    updated_ms = h->updated_ms ? h->updated_ms : sa_now_ms();
    cost_usd = h->cost_usd;
    has_cost = h->has_cost;
    ctx_used = h->context_used;
    ctx_size = h->context_size;
    (void)snprintf(quota_json, sizeof quota_json, "%s", h->quota_json);
    pthread_mutex_unlock(&h->mu);

    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *slot = sa_slots[i];
        if (!slot || (psess[0] && strcmp(slot->parent_session, psess) != 0)) {
            continue;
        }
        pthread_mutex_lock(&slot->mu);
        if (!slot->terminated) {
            if (strcmp(slot->state, "running") == 0) {
                running++;
            } else if (strcmp(slot->state, "requires_action") == 0) {
                pending_perm++;
            }
        }
        pthread_mutex_unlock(&slot->mu);
    }
    pthread_mutex_unlock(&sa_reg_mu);

    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "{\"type\":\"subagent_update\",\"subagentId\":");
    pic_rpc_quote(t, id);
    sqlite3_str_appendall(t, ",\"parentSession\":");
    pic_rpc_quote(t, psess);
    sqlite3_str_appendall(t, ",\"kind\":");
    pic_rpc_quote(t, kind);
    sqlite3_str_appendall(t, ",\"harness\":");
    pic_rpc_quote(t, harness);
    sqlite3_str_appendall(t, ",\"transport\":");
    pic_rpc_quote(t, transport);
    sqlite3_str_appendall(t, ",\"contextMode\":");
    pic_rpc_quote(t, ctxm);
    sqlite3_str_appendall(t, ",\"title\":");
    pic_rpc_quote(t, title);
    sqlite3_str_appendall(t, ",\"model\":");
    if (model[0]) {
        pic_rpc_quote(t, model);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"thinking\":");
    if (thinking[0]) {
        pic_rpc_quote(t, thinking);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"permissionMode\":");
    pic_rpc_quote(t, pmode);
    sqlite3_str_appendall(t, ",\"state\":");
    pic_rpc_quote(t, st);
    sqlite3_str_appendf(t, ",\"running\":%d,\"pendingPerm\":%d,\"activeTool\":", running, pending_perm);
    if (active_tool[0]) {
        pic_rpc_quote(t, active_tool);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendf(t,
                        ",\"toolCount\":%d,\"startedMs\":%lld,\"updatedMs\":%lld,\"costUsd\":%.6f,\"hasCost\":%s,"
                        "\"contextUsed\":%lld,\"contextSize\":%lld,\"quotaWindows\":%s,\"pendingPermTitle\":",
                        tool_count, started_ms, updated_ms, cost_usd, has_cost ? "true" : "false", ctx_used, ctx_size,
                        quota_json[0] == '[' ? quota_json : "[]");
    if (pperm_title[0]) {
        pic_rpc_quote(t, pperm_title);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    if (delta_kind && *delta_kind) {
        sqlite3_str_appendall(t, ",\"deltaKind\":");
        pic_rpc_quote(t, delta_kind);
        if (delta_text) {
            char dbuf[SA_EVENT_DELTA_CAP + 1];
            pic_acp_sanitize_multiline(delta_text, dbuf, sizeof dbuf, SA_EVENT_DELTA_CAP);
            sqlite3_str_appendall(t, ",\"delta\":");
            pic_rpc_quote(t, dbuf);
        }
    }
    sqlite3_str_appendall(t, "}");
    json = sqlite3_str_finish(t);
    if (json) {
        sa_ev_push_json(json);
        sqlite3_free(json);
    }
}

static void sa_ev_emit_for(sa_live *h, const char *state_override) { sa_ev_emit_ex(h, state_override, "state", NULL); }

/* ---- cross-process OS bell helpers (Direction B: parent/CLI/TUI/phone -> subagent) --------- */

static int sa_ctrl_bell_path(const char *db_path, char *out, size_t cap) {
    if (!db_path || !*db_path || !out || !cap) {
        return -1;
    }
    return snprintf(out, cap, "%s.pic-leases/subagents.ctrl.bell", db_path) < (int)cap ? 0 : -1;
}

static void sa_ctrl_bell_touch_or_ring(const char *db_path, int ring, char *path_out, size_t cap) {
    char dir[PATH_MAX], local[PATH_MAX], buf[32];
    char *dst = path_out ? path_out : local;
    size_t dcap = path_out ? cap : sizeof local;
    int fd;
    if (path_out && cap) {
        path_out[0] = '\0';
    }
    if (!db_path || !*db_path || pic_platform_get() != pic_platform_host()) {
        return;
    }
    if (snprintf(dir, sizeof dir, "%s.pic-leases", db_path) >= (int)sizeof dir ||
        sa_ctrl_bell_path(db_path, dst, dcap) != 0) {
        dst[0] = '\0';
        return;
    }
    (void)mkdir(dir, 0700);
    fd = open(dst, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        if (path_out && cap) {
            path_out[0] = '\0';
        }
        return;
    }
    if (ring) {
        ssize_t got = pread(fd, buf, sizeof buf - 1, 0);
        long long n;
        int len;
        buf[got > 0 ? got : 0] = '\0';
        n = strtoll(buf, NULL, 10) + 1;
        len = snprintf(buf, sizeof buf, "%020lld\n", n);
        if (pwrite(fd, buf, (size_t)len, 0) != len) {
            if (ftruncate(fd, 0) != 0) {
                /* counter remains readable next time */
            }
        }
    }
    close(fd);
}

static void sa_ctrl_bell_ring(const char *db_path) { sa_ctrl_bell_touch_or_ring(db_path, 1, NULL, 0); }

/* In-process ask-settle callback: instantaneously wakes perm_cond on subperm:<id>:<seq> even when
 * the platform has no OS file watch (noos / PIC_NO_WATCH=1). */
static void sa_on_ask_settle(void *ctx, const char *ask_key) {
    char sid[PIC_SUBAGENT_ID_CAP];
    const char *p, *colon;
    size_t len;
    sa_live *h;
    (void)ctx;
    if (!ask_key || strncmp(ask_key, "subperm:", 8) != 0) {
        return;
    }
    p = ask_key + 8;
    colon = strchr(p, ':');
    len = colon ? (size_t)(colon - p) : strlen(p);
    if (len == 0 || len >= sizeof sid) {
        return;
    }
    memcpy(sid, p, len);
    sid[len] = '\0';
    pthread_mutex_lock(&sa_reg_mu);
    h = sa_find_live_locked(sid);
    if (h) {
        pthread_mutex_lock(&h->mu);
        h->perm_wake_gen++;
        pthread_cond_broadcast(&h->perm_cond);
        pthread_mutex_unlock(&h->mu);
    }
    pthread_mutex_unlock(&sa_reg_mu);
}

static void sa_retain_locked(sa_live *h) {
    if (h) {
        h->refs++;
    }
}

static void sa_join_if_needed(sa_live *h) {
    if (!h) {
        return;
    }
    pthread_mutex_lock(&sa_reg_mu);
    while (h->join_in_progress) {
        pthread_cond_wait(&sa_join_cond, &sa_reg_mu);
    }
    if (h->thread_started && !h->joined) {
        pthread_t tid = h->thread;
        h->join_in_progress = 1;
        pthread_mutex_unlock(&sa_reg_mu);
        (void)pthread_join(tid, NULL);
        pthread_mutex_lock(&sa_reg_mu);
        h->joined = 1;
        h->thread_started = 0;
        h->join_in_progress = 0;
        pthread_cond_broadcast(&sa_join_cond);
    }
    pthread_mutex_unlock(&sa_reg_mu);
}

static void sa_release(sa_live *h) {
    int do_free = 0;
    int need_join = 0;
    if (!h) {
        return;
    }
    pthread_mutex_lock(&sa_reg_mu);
    h->refs--;
    if (h->refs <= 0) {
        do_free = 1;
        need_join = h->thread_started && !h->joined;
    }
    pthread_mutex_unlock(&sa_reg_mu);
    if (do_free) {
        if (need_join) {
            sa_join_if_needed(h);
        }
        sa_free_live(h);
    }
}

static int sa_valid_context(const char *s) { return !s || !*s || strcmp(s, "fresh") == 0 || strcmp(s, "fork") == 0; }

static int sa_valid_perm_mode(const char *s) {
    return !s || !*s || strcmp(s, "read-only") == 0 || strcmp(s, "ask-parent") == 0 || strcmp(s, "ask-user") == 0 ||
           strcmp(s, "ask-edits") == 0 || strcmp(s, "allow") == 0;
}

static int sa_valid_deliver_mode(const char *s) {
    return !s || !*s || strcmp(s, "wait") == 0 || strcmp(s, "follow_up") == 0 || strcmp(s, "steer") == 0 ||
           strcmp(s, "portal") == 0;
}

static int sa_valid_sysprompt_mode(const char *s) {
    return !s || !*s || strcmp(s, "append") == 0 || strcmp(s, "override") == 0;
}

static const char *sa_portal_default_perm(void) {
    char *v = pic_setting("permissionMode");
    const char *res = "allow";
    if (v && *v) {
        if (strcmp(v, "read-only") == 0) {
            res = "read-only";
        } else if (strcmp(v, "ask-all") == 0 || strcmp(v, "ask-edits") == 0 || strcmp(v, "ask-user") == 0) {
            res = "ask-user";
        }
    }
    free(v);
    return res;
}

static const char *sa_acp_perm_for_sub(const char *sub_perm) {
    if (!sub_perm || strcmp(sub_perm, "read-only") == 0) {
        return "read-only";
    }
    if (strcmp(sub_perm, "allow") == 0) {
        return "allow";
    }
    if (strcmp(sub_perm, "ask-edits") == 0) {
        return "ask-edits";
    }
    return "ask-all";
}

/* ---- DB persistence helpers (always open short-lived narrow store on caller thread) -------- */

static void sa_db_update_live_ex(sa_live *h, const char *state, const char *err_msg, int set_finished,
                                 const char *delta_kind, const char *delta_text) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    char *out_copy = NULL, *desc_json = NULL, *tx_json = NULL, tool_copy[SA_TOOLS_SUMMARY_CAP];
    char active_tool[180], title_copy[160], model_copy[160], pmode_copy[24], quota_copy[PIC_ACP_QUOTA_CAP];
    int out_trunc = 0, turns = 0, has_cost = 0, tool_count = 0;
    long long in_tok = 0, out_tok = 0, ctx_used = 0, ctx_size = 0, now = sa_now_ms();
    double cost = 0.0;
    char child_sid[128], aname[128], st_copy[24];
    sqlite3_str *ds = sqlite3_str_new(NULL);

    pthread_mutex_lock(&h->mu);
    if (state && *state) {
        (void)snprintf(h->state, sizeof h->state, "%s", state);
    }
    h->updated_ms = now;
    (void)snprintf(st_copy, sizeof st_copy, "%s", h->state);
    (void)snprintf(child_sid, sizeof child_sid, "%s", h->child_session_id);
    (void)snprintf(aname, sizeof aname, "%s", h->agent_name);
    (void)snprintf(title_copy, sizeof title_copy, "%s", h->title);
    (void)snprintf(model_copy, sizeof model_copy, "%s", h->model);
    (void)snprintf(pmode_copy, sizeof pmode_copy, "%s", h->permission_mode);
    (void)snprintf(tool_copy, sizeof tool_copy, "%s", h->tool_summary);
    (void)snprintf(active_tool, sizeof active_tool, "%s", h->active_tool);
    tool_count = h->tool_count;
    out_copy = h->out_buf ? strdup(h->out_buf) : strdup("");
    out_trunc = h->out_truncated;
    turns = h->total_turns;
    in_tok = h->input_tokens;
    out_tok = h->output_tokens;
    ctx_used = h->context_used;
    ctx_size = h->context_size;
    (void)snprintf(quota_copy, sizeof quota_copy, "%s", h->quota_json);
    cost = h->cost_usd;
    has_cost = h->has_cost;
    tx_json = sa_tx_to_json_locked(h);
    sqlite3_str_appendall(ds, "[");
    for (size_t i = 0; i < h->ndescendants; i++) {
        const sa_descendant *d = &h->descendants[i];
        if (i) {
            sqlite3_str_appendall(ds, ",");
        }
        sqlite3_str_appendall(ds, "{\"childSessionId\":");
        pic_rpc_quote(ds, d->child_id);
        sqlite3_str_appendall(ds, ",\"parentSessionId\":");
        pic_rpc_quote(ds, d->parent_id);
        sqlite3_str_appendall(ds, ",\"state\":");
        pic_rpc_quote(ds, d->state);
        sqlite3_str_appendall(ds, ",\"title\":");
        pic_rpc_quote(ds, d->title);
        if (d->has_cost) {
            sqlite3_str_appendf(ds, ",\"costUsd\":%.6f", d->cost_usd);
        }
        sqlite3_str_appendall(ds, "}");
    }
    sqlite3_str_appendall(ds, "]");
    desc_json = sqlite3_str_finish(ds);
    pthread_mutex_unlock(&h->mu);

    if (sa_open_db(h->db_path, &s, NULL, 0) == 0) {
        if (pic_begin(&s) == 0) {
            if (sqlite3_prepare_v2(
                    s.db,
                    "UPDATE pic_subagent SET agent_name = COALESCE(NULLIF(?2,''), agent_name),"
                    " child_session_id = COALESCE(NULLIF(?3,''), child_session_id),"
                    " state = ?4, output_text = ?5, output_truncated = ?6, tool_summary = ?7,"
                    " descendants_json = ?8, error = CASE WHEN ?9 IS NOT NULL THEN ?9 WHEN ?16 < 0 THEN NULL ELSE error END,"
                    " turns = ?10, input_tokens = ?11, output_tokens = ?12, cost_usd = ?13, has_cost = ?14,"
                    " updated_ms = ?15, finished_ms = CASE WHEN ?16 > 0 THEN ?15 WHEN ?16 < 0 THEN NULL ELSE finished_ms END,"
                    " active_tool = ?17, tool_count = ?18, context_used = ?19, context_size = ?20,"
                    " transcript_json = ?21, title = COALESCE(NULLIF(?22,''), title),"
                    " model = COALESCE(NULLIF(?23,''), model),"
                    " permission_mode = COALESCE(NULLIF(?24,''), permission_mode),"
                    " quota_json = ?25 WHERE id = ?1",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 2, aname, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 3, child_sid, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 4, st_copy, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 5, out_copy ? out_copy : "", -1, SQLITE_STATIC);
                sqlite3_bind_int(q, 6, out_trunc);
                sqlite3_bind_text(q, 7, tool_copy, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 8, desc_json ? desc_json : "[]", -1, SQLITE_STATIC);
                if (err_msg) {
                    char clean_err[PIC_ERR_CAP];
                    pic_acp_sanitize(err_msg, clean_err, sizeof clean_err, sizeof clean_err - 1);
                    sqlite3_bind_text(q, 9, clean_err, -1, SQLITE_TRANSIENT);
                } else {
                    sqlite3_bind_null(q, 9);
                }
                sqlite3_bind_int(q, 10, turns);
                sqlite3_bind_int64(q, 11, in_tok);
                sqlite3_bind_int64(q, 12, out_tok);
                sqlite3_bind_double(q, 13, cost);
                sqlite3_bind_int(q, 14, has_cost);
                sqlite3_bind_int64(q, 15, now);
                sqlite3_bind_int(q, 16, set_finished);
                if (active_tool[0]) {
                    sqlite3_bind_text(q, 17, active_tool, -1, SQLITE_STATIC);
                } else {
                    sqlite3_bind_null(q, 17);
                }
                sqlite3_bind_int(q, 18, tool_count);
                sqlite3_bind_int64(q, 19, ctx_used);
                sqlite3_bind_int64(q, 20, ctx_size);
                sqlite3_bind_text(q, 21, tx_json ? tx_json : "[]", -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 22, title_copy, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 23, model_copy, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 24, pmode_copy, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 25, quota_copy[0] == '[' ? quota_copy : "[]", -1, SQLITE_STATIC);
                (void)sqlite3_step(q);
            }
            sqlite3_finalize(q);
            if (pic_commit(&s) != 0) {
                pic_rollback(&s);
            }
        }
        pic_close(&s);
    }
    free(out_copy);
    free(tx_json);
    sqlite3_free(desc_json);
    if (delta_kind && *delta_kind) {
        sa_ev_emit_ex(h, st_copy, delta_kind, delta_text);
    } else if (delta_kind == NULL) {
        sa_ev_emit_ex(h, st_copy, "state", NULL);
    }
}

static void sa_db_update_live(sa_live *h, const char *state, const char *err_msg, int set_finished) {
    sa_db_update_live_ex(h, state, err_msg, set_finished, NULL, NULL);
}

static void sa_db_set_pending_perm(sa_live *h, const char *perm_json, const char *ask_id, const char *state) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    char *tx_json = NULL;
    long long now = sa_now_ms();
    pthread_mutex_lock(&h->mu);
    (void)snprintf(h->state, sizeof h->state, "%s", state);
    h->updated_ms = now;
    tx_json = sa_tx_to_json_locked(h);
    pthread_mutex_unlock(&h->mu);
    if (sa_open_db(h->db_path, &s, NULL, 0) == 0) {
        if (pic_begin(&s) == 0) {
            if (sqlite3_prepare_v2(
                    s.db,
                    "UPDATE pic_subagent SET state = ?2, pending_perm_json = ?3, pending_ask_id = ?4,"
                    " transcript_json = ?5, updated_ms = ?6 WHERE id = ?1",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 2, state, -1, SQLITE_STATIC);
                if (perm_json) {
                    sqlite3_bind_text(q, 3, perm_json, -1, SQLITE_STATIC);
                } else {
                    sqlite3_bind_null(q, 3);
                }
                if (ask_id && *ask_id) {
                    sqlite3_bind_text(q, 4, ask_id, -1, SQLITE_STATIC);
                } else {
                    sqlite3_bind_null(q, 4);
                }
                sqlite3_bind_text(q, 5, tx_json ? tx_json : "[]", -1, SQLITE_STATIC);
                sqlite3_bind_int64(q, 6, now);
                (void)sqlite3_step(q);
            }
            sqlite3_finalize(q);
            if (pic_commit(&s) != 0) {
                pic_rollback(&s);
            }
        }
        pic_close(&s);
    }
    free(tx_json);
    sa_ev_emit_for(h, state);
}

/* Tree spend for PARENT_SESSION: sums top-level subagent cost_usd ONLY (never mirrored descendants). */
static double sa_tree_spend(const char *db_path, const char *parent_session) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    double total = 0.0;
    if (!db_path || !parent_session || !*parent_session) {
        return 0.0;
    }
    if (sa_open_db(db_path, &s, NULL, 0) != 0) {
        return 0.0;
    }
    if (sqlite3_prepare_v2(s.db, "SELECT coalesce(sum(cost_usd), 0.0) FROM pic_subagent WHERE parent_session = ?1", -1,
                           &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, parent_session, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            total = sqlite3_column_double(q, 0);
        }
    }
    sqlite3_finalize(q);
    pic_close(&s);
    return total;
}

static void sa_stop_tree_for_spend(const char *parent_session, const char *reason) {
    char clean_reason[PIC_ERR_CAP] = "";
    if (reason && *reason) {
        pic_acp_sanitize(reason, clean_reason, sizeof clean_reason, sizeof clean_reason - 1);
    }
    pthread_mutex_lock(&sa_reg_mu);
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *h = sa_slots[i];
        if (!h || strcmp(h->parent_session, parent_session) != 0) {
            continue;
        }
        pthread_mutex_lock(&h->mu);
        if (!h->terminated) {
            h->terminate_requested = 1;
            if (clean_reason[0]) {
                (void)snprintf(h->stop_reason, sizeof h->stop_reason, "%s", clean_reason);
            }
            sa_pipe_signal(h->stop_pipe[1]);
            h->perm_wake_gen++;
            pthread_cond_broadcast(&h->perm_cond);
            pthread_cond_broadcast(&h->cmd_cond);
        }
        pthread_mutex_unlock(&h->mu);
    }
    pthread_mutex_unlock(&sa_reg_mu);
}

static void sa_ring_parent_inbox(const char *db_path, const char *parent_session) {
    pic_store s;
    if (!db_path || !*db_path || !parent_session || !*parent_session) {
        return;
    }
    if (sa_open_db(db_path, &s, NULL, 0) == 0) {
        pic_inbox_ring(&s, parent_session);
        pic_close(&s);
    }
}

static int sa_deliver_inbox_ex(const char *db_path, const char *parent_session, const char *sub_id,
                               const char *deliver_mode, const char *key, const char *message, int ring_now) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    char *line = NULL;
    char sender[128], got_key[128], got_state[24];
    const char *behavior = (deliver_mode && strcmp(deliver_mode, "steer") == 0) ? "steer" : "followUp";
    pic_inbox_msg m;
    int accepted = 0;
    if (!db_path || !*db_path || !parent_session || !*parent_session || !message || !*message) {
        return 0;
    }
    if (sa_open_db(db_path, &s, NULL, 0) != 0) {
        return 0;
    }
    if (sqlite3_prepare_v2(s.db,
                           "SELECT json_object('type', 'prompt', 'streamingBehavior', ?1, 'message', ?2)", -1, &q,
                           NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, behavior, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, message, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            line = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    if (line) {
        (void)snprintf(sender, sizeof sender, "subagent:%s", sub_id);
        memset(&m, 0, sizeof m);
        m.session = parent_session;
        m.key = key;
        m.line = line;
        m.sender = sender;
        if (pic_inbox_accept(&s, &m, got_key, sizeof got_key, got_state, sizeof got_state) == 0) {
            accepted = 1;
            if (ring_now) {
                pic_inbox_ring(&s, parent_session);
            }
        }
        free(line);
    }
    pic_close(&s);
    return accepted;
}

static void sa_deliver_inbox(const char *db_path, const char *parent_session, const char *sub_id,
                             const char *deliver_mode, const char *key, const char *message) {
    (void)sa_deliver_inbox_ex(db_path, parent_session, sub_id, deliver_mode, key, message, 1);
}

static void sa_fire_stop_hook(sa_live *h, const char *final_state, const char *err_msg) {
    pic_store s;
    pic_hooks *hk;
    sqlite3_str *ex;
    char *extra = NULL;
    pthread_mutex_lock(&h->mu);
    if (h->stop_hook_fired) {
        pthread_mutex_unlock(&h->mu);
        return;
    }
    h->stop_hook_fired = 1;
    pthread_mutex_unlock(&h->mu);

    hk = pic_hooks_load(h->workspace, NULL, NULL);
    if (!hk || !pic_hooks_has(hk, "SubagentStop")) {
        pic_hooks_free(hk);
        return;
    }
    if (sa_open_db(h->db_path, &s, NULL, 0) != 0) {
        pic_hooks_free(hk);
        return;
    }
    s.hooks = hk;
    ex = sqlite3_str_new(NULL);
    sqlite3_str_appendall(ex, "{\"session_id\":");
    pic_rpc_quote(ex, h->parent_session);
    sqlite3_str_appendall(ex, ",\"subagent_id\":");
    pic_rpc_quote(ex, h->id);
    sqlite3_str_appendall(ex, ",\"harness\":");
    pic_rpc_quote(ex, h->harness);
    sqlite3_str_appendall(ex, ",\"state\":");
    pic_rpc_quote(ex, final_state ? final_state : "done");
    if (h->role_name[0]) {
        sqlite3_str_appendall(ex, ",\"role\":");
        pic_rpc_quote(ex, h->role_name);
    }
    if (err_msg && *err_msg) {
        char clean_err[PIC_ERR_CAP];
        pic_acp_sanitize(err_msg, clean_err, sizeof clean_err, sizeof clean_err - 1);
        sqlite3_str_appendall(ex, ",\"error\":");
        pic_rpc_quote(ex, clean_err);
    }
    sqlite3_str_appendall(ex, "}");
    extra = sqlite3_str_finish(ex);
    (void)pic_hooks_subagent_stop(&s, h->parent_session, h->harness, h->role_name[0] ? h->role_name : NULL, extra);
    sqlite3_free(extra);
    s.hooks = NULL;
    pic_close(&s);
    pic_hooks_free(hk);
}

/* ---- ACP streaming callbacks --------------------------------------------------------------- */

static void sa_on_text(void *ctx, const char *text, size_t len) {
    sa_live *h = ctx;
    int flush = 0;
    long long now;
    char *raw = NULL, *clean = NULL;
    size_t clen = 0;
    if (!h || !text || len == 0) {
        return;
    }
    raw = malloc(len + 1);
    if (!raw) {
        return;
    }
    memcpy(raw, text, len);
    raw[len] = '\0';
    clean = sa_sanitize_alloc(raw, 1);
    free(raw);
    if (!clean) {
        return;
    }
    clen = strlen(clean);
    if (clen == 0) {
        free(clean);
        return;
    }
    now = sa_now_ms();
    pthread_mutex_lock(&h->mu);
    if (h->out_len < SA_OUTPUT_DB_CAP) {
        size_t take = clen;
        if (h->out_len + take > SA_OUTPUT_DB_CAP) {
            take = SA_OUTPUT_DB_CAP - h->out_len;
            take = pic_utf8_clip(clean, take);
            h->out_truncated = 1;
        }
        if (take > 0) {
            if (h->out_len + take + 1 > h->out_cap) {
                size_t ncap = h->out_cap ? h->out_cap * 2 : 4096;
                while (ncap < h->out_len + take + 1) {
                    ncap *= 2;
                }
                if (ncap > SA_OUTPUT_DB_CAP + 1) {
                    ncap = SA_OUTPUT_DB_CAP + 1;
                }
                char *nb = realloc(h->out_buf, ncap);
                if (nb) {
                    h->out_buf = nb;
                    h->out_cap = ncap;
                }
            }
            if (h->out_buf && h->out_len + take + 1 <= h->out_cap) {
                memcpy(h->out_buf + h->out_len, clean, take);
                h->out_len += take;
                h->out_buf[h->out_len] = '\0';
            }
        }
    } else {
        h->out_truncated = 1;
    }
    if (h->out_len > PIC_SUBAGENT_INLINE_CAP) {
        h->out_truncated = 1;
    }
    sa_tx_append_text_locked(h, "assistant", clean, clen, 1);
    h->updated_ms = now;
    if (now - h->last_flush_ms >= 200) {
        h->last_flush_ms = now;
        flush = 1;
    }
    pthread_mutex_unlock(&h->mu);
    if (flush) {
        sa_db_update_live_ex(h, NULL, NULL, 0, "text", clean);
    } else {
        sa_ev_emit_ex(h, NULL, "text", clean);
    }
    free(clean);
}

static void sa_on_thought(void *ctx, const char *text, size_t len) {
    sa_live *h = ctx;
    int flush = 0;
    long long now;
    char *raw = NULL, *clean = NULL;
    size_t clen = 0;
    if (!h || !text || len == 0) {
        return;
    }
    raw = malloc(len + 1);
    if (!raw) {
        return;
    }
    memcpy(raw, text, len);
    raw[len] = '\0';
    clean = sa_sanitize_alloc(raw, 1);
    free(raw);
    if (!clean) {
        return;
    }
    clen = strlen(clean);
    if (clen == 0) {
        free(clean);
        return;
    }
    now = sa_now_ms();
    pthread_mutex_lock(&h->mu);
    sa_tx_append_text_locked(h, "thought", clean, clen, 1);
    h->updated_ms = now;
    if (now - h->last_flush_ms >= 200) {
        h->last_flush_ms = now;
        flush = 1;
    }
    pthread_mutex_unlock(&h->mu);
    if (flush) {
        sa_db_update_live_ex(h, NULL, NULL, 0, "thought", clean);
    } else {
        sa_ev_emit_ex(h, NULL, "thought", clean);
    }
    free(clean);
}

static void sa_on_tool(void *ctx, const pic_acp_tool_event *ev) {
    sa_live *h = ctx;
    char c_tid[128] = "", c_title[180] = "", c_kind[64] = "", c_status[64] = "";
    char resolved_title[180] = "", entry[256];
    int is_done;
    if (!h || !ev) {
        return;
    }
    if (ev->tool_call_id && *ev->tool_call_id) {
        pic_acp_sanitize(ev->tool_call_id, c_tid, sizeof c_tid, sizeof c_tid - 1);
    }
    if (ev->title && *ev->title) {
        pic_acp_sanitize(ev->title, c_title, sizeof c_title, sizeof c_title - 1);
    }
    if (ev->kind && *ev->kind) {
        pic_acp_sanitize(ev->kind, c_kind, sizeof c_kind, sizeof c_kind - 1);
    }
    if (ev->status && *ev->status) {
        pic_acp_sanitize(ev->status, c_status, sizeof c_status, sizeof c_status - 1);
    }
    is_done = strcmp(c_status, "completed") == 0 || strcmp(c_status, "failed") == 0 || strcmp(c_status, "cancelled") == 0;
    pthread_mutex_lock(&h->mu);
    sa_tx_upsert_tool_locked(h, c_tid, c_title, c_kind, c_status, resolved_title, sizeof resolved_title);
    if (!resolved_title[0]) {
        (void)snprintf(resolved_title, sizeof resolved_title, "%s", c_kind[0] ? c_kind : "tool");
    }
    (void)snprintf(entry, sizeof entry, "%s%s%s%s", resolved_title, c_status[0] ? " (" : "", c_status,
                   c_status[0] ? ")" : "");
    if (is_done) {
        h->active_tool[0] = '\0';
    } else {
        (void)snprintf(h->active_tool, sizeof h->active_tool, "%s", resolved_title);
    }
    sa_tool_summary_rebuild_locked(h);
    pthread_mutex_unlock(&h->mu);
    sa_db_update_live_ex(h, NULL, NULL, 0, "tool", entry);
}

static void sa_on_usage(void *ctx, long long used, long long size, double cost_usd, int has_cost) {
    sa_live *h = ctx;
    if (!h) {
        return;
    }
    pthread_mutex_lock(&h->mu);
    if (used >= 0) {
        h->context_used = used;
    }
    if (size >= 0) {
        h->context_size = size;
    }
    if (has_cost && isfinite(cost_usd) && cost_usd >= 0.0) {
        h->cost_usd = h->turn_base_cost + cost_usd;
        h->has_cost = 1;
    }
    h->updated_ms = sa_now_ms();
    pthread_mutex_unlock(&h->mu);
    sa_db_update_live_ex(h, NULL, NULL, 0, "state", NULL);
}

static void sa_on_quota(void *ctx, const char *quota_json) {
    sa_live *h = ctx;
    char harness[64], merged[PIC_ACP_QUOTA_CAP] = "";
    if (!h || !quota_json || quota_json[0] != '[') {
        return;
    }
    pthread_mutex_lock(&h->mu);
    (void)snprintf(harness, sizeof harness, "%s", h->harness);
    if (pic_acp_quota_merge_json(h->quota_json, quota_json, merged, sizeof merged) > 0) {
        (void)snprintf(h->quota_json, sizeof h->quota_json, "%s", merged);
    }
    h->updated_ms = sa_now_ms();
    pthread_mutex_unlock(&h->mu);
    if (harness[0] && strcmp(harness, "pic") != 0) {
        char db_merged[PIC_ACP_QUOTA_CAP] = "";
        if (pic_acp_harness_quota_merge(harness, quota_json, db_merged, sizeof db_merged) > 0) {
            pthread_mutex_lock(&h->mu);
            (void)snprintf(h->quota_json, sizeof h->quota_json, "%s", db_merged);
            pthread_mutex_unlock(&h->mu);
        }
    }
    sa_db_update_live_ex(h, NULL, NULL, 0, "state", NULL);
}

static void sa_on_subagent(void *ctx, const pic_acp_subagent_event *ev) {
    sa_live *h = ctx;
    char c_cid[128] = "", c_pid[128] = "", c_st[32] = "", c_title[160] = "";
    if (!h || !ev || !ev->child_session_id || !ev->child_session_id[0]) {
        return;
    }
    pic_acp_sanitize(ev->child_session_id, c_cid, sizeof c_cid, sizeof c_cid - 1);
    if (!c_cid[0]) {
        return;
    }
    if (ev->parent_session_id && ev->parent_session_id[0]) {
        pic_acp_sanitize(ev->parent_session_id, c_pid, sizeof c_pid, sizeof c_pid - 1);
    }
    if (ev->state && ev->state[0]) {
        pic_acp_sanitize(ev->state, c_st, sizeof c_st, sizeof c_st - 1);
    }
    if (ev->title && ev->title[0]) {
        pic_acp_sanitize(ev->title, c_title, sizeof c_title, sizeof c_title - 1);
    }
    pthread_mutex_lock(&h->mu);
    sa_descendant *slot = NULL;
    for (size_t i = 0; i < h->ndescendants; i++) {
        if (strcmp(h->descendants[i].child_id, c_cid) == 0) {
            slot = &h->descendants[i];
            break;
        }
    }
    if (!slot && h->ndescendants < SA_DESCENDANTS_MAX) {
        slot = &h->descendants[h->ndescendants++];
        memset(slot, 0, sizeof *slot);
        (void)snprintf(slot->child_id, sizeof slot->child_id, "%s", c_cid);
    }
    if (slot) {
        if (c_pid[0]) {
            (void)snprintf(slot->parent_id, sizeof slot->parent_id, "%s", c_pid);
        }
        if (c_st[0]) {
            (void)snprintf(slot->state, sizeof slot->state, "%s", c_st);
        }
        if (c_title[0]) {
            (void)snprintf(slot->title, sizeof slot->title, "%s", c_title);
        }
        if (ev->has_cost) {
            /* Record mirrored descendant cost for display ONLY; never added to parent spend cap. */
            slot->cost_usd = ev->cost_usd;
            slot->has_cost = 1;
        }
    }
    pthread_mutex_unlock(&h->mu);
    sa_db_update_live(h, NULL, NULL, 0);
}

/* Picks an optionId from ACP session/request_permission params_json matching DECISION/EXPLICIT_OPT. */
static pic_acp_perm_decision sa_pick_option(sqlite3 *mem, const char *params_json, const char *decision,
                                            const char *explicit_opt, char *opt_out, size_t opt_cap) {
    sqlite3_stmt *q = NULL;
    char first_allow[128] = "", allow_once[128] = "", allow_always[128] = "", reject_once[128] = "", any_opt[128] = "";
    int explicit_ok = 0;
    opt_out[0] = '\0';
    if (mem && params_json &&
        sqlite3_prepare_v2(
            mem,
            "SELECT coalesce(json_extract(value, '$.optionId'), ''), coalesce(json_extract(value, '$.kind'), '')"
            " FROM json_each(?1, '$.options') WHERE json_valid(?1) AND json_type(?1, '$.options') = 'array'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, params_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *oid = (const char *)sqlite3_column_text(q, 0);
            const char *kind = (const char *)sqlite3_column_text(q, 1);
            if (!oid || !*oid) {
                continue;
            }
            if (!any_opt[0]) {
                (void)snprintf(any_opt, sizeof any_opt, "%s", oid);
            }
            if (explicit_opt && *explicit_opt && strcmp(oid, explicit_opt) == 0) {
                explicit_ok = 1;
            }
            if (kind && strcmp(kind, "allow_once") == 0 && !allow_once[0]) {
                (void)snprintf(allow_once, sizeof allow_once, "%s", oid);
            }
            if (kind && strcmp(kind, "allow_always") == 0 && !allow_always[0]) {
                (void)snprintf(allow_always, sizeof allow_always, "%s", oid);
            }
            if (kind && strncmp(kind, "allow", 5) == 0 && !first_allow[0]) {
                (void)snprintf(first_allow, sizeof first_allow, "%s", oid);
            }
            if (kind && (strcmp(kind, "reject_once") == 0 || strcmp(kind, "reject_always") == 0) && !reject_once[0]) {
                (void)snprintf(reject_once, sizeof reject_once, "%s", oid);
            }
        }
    }
    sqlite3_finalize(q);
    if (explicit_ok) {
        (void)snprintf(opt_out, opt_cap, "%s", explicit_opt);
        return PIC_ACP_PERM_SELECT;
    }
    if (strcmp(decision, "allow") == 0) {
        const char *pick = allow_once[0] ? allow_once : first_allow[0] ? first_allow : any_opt;
        if (pick[0]) {
            (void)snprintf(opt_out, opt_cap, "%s", pick);
            return PIC_ACP_PERM_SELECT;
        }
        return PIC_ACP_PERM_CANCEL;
    }
    if (strcmp(decision, "allow_always") == 0) {
        const char *pick = allow_always[0] ? allow_always
                           : allow_once[0] ? allow_once
                           : first_allow[0] ? first_allow
                                            : any_opt;
        if (pick[0]) {
            (void)snprintf(opt_out, opt_cap, "%s", pick);
            return PIC_ACP_PERM_SELECT;
        }
        return PIC_ACP_PERM_CANCEL;
    }
    if (reject_once[0]) {
        (void)snprintf(opt_out, opt_cap, "%s", reject_once);
        return PIC_ACP_PERM_SELECT;
    }
    return PIC_ACP_PERM_CANCEL;
}

static char *sa_build_perm_json(sqlite3 *mem, const char *params_json, char *title_out, size_t title_cap) {
    char *raw_title = NULL, *raw_kind = NULL, *raw_in = NULL;
    char c_title[256] = "Permission request", c_kind[64] = "", c_in[512] = "";
    sqlite3_stmt *q = NULL;
    sqlite3_str *out = sqlite3_str_new(NULL);
    char *res, *copy;
    if (mem && params_json) {
        raw_title = sa_sql_text(mem, "SELECT json_extract(?1, '$.toolCall.title')", params_json, NULL, NULL);
        raw_kind = sa_sql_text(mem, "SELECT json_extract(?1, '$.toolCall.kind')", params_json, NULL, NULL);
        raw_in = sa_sql_text(mem, "SELECT CAST(json_extract(?1, '$.toolCall.rawInput') AS TEXT)", params_json, NULL, NULL);
    }
    if (raw_title && *raw_title) {
        pic_acp_sanitize(raw_title, c_title, sizeof c_title, sizeof c_title - 1);
    }
    if (raw_kind && *raw_kind) {
        pic_acp_sanitize(raw_kind, c_kind, sizeof c_kind, sizeof c_kind - 1);
    }
    if (raw_in && *raw_in) {
        pic_acp_sanitize(raw_in, c_in, sizeof c_in, sizeof c_in - 1);
    }
    free(raw_title);
    free(raw_kind);
    free(raw_in);
    if (title_out && title_cap) {
        (void)snprintf(title_out, title_cap, "%s", c_title);
    }
    sqlite3_str_appendall(out, "{\"title\":");
    pic_rpc_quote(out, c_title);
    sqlite3_str_appendall(out, ",\"kind\":");
    pic_rpc_quote(out, c_kind);
    sqlite3_str_appendall(out, ",\"rawInput\":");
    pic_rpc_quote(out, c_in);
    sqlite3_str_appendall(out, ",\"options\":[");
    if (mem && params_json &&
        sqlite3_prepare_v2(
            mem,
            "SELECT coalesce(json_extract(value, '$.optionId'), ''), coalesce(json_extract(value, '$.name'), ''),"
            " coalesce(json_extract(value, '$.kind'), '') FROM json_each(?1, '$.options')"
            " WHERE json_valid(?1) AND json_type(?1, '$.options') = 'array'",
            -1, &q, NULL) == SQLITE_OK) {
        int first = 1;
        sqlite3_bind_text(q, 1, params_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char coid[128], cname[128], ckind[64];
            pic_acp_sanitize((const char *)sqlite3_column_text(q, 0), coid, sizeof coid, 120);
            pic_acp_sanitize((const char *)sqlite3_column_text(q, 1), cname, sizeof cname, 120);
            pic_acp_sanitize((const char *)sqlite3_column_text(q, 2), ckind, sizeof ckind, 60);
            if (!first) {
                sqlite3_str_appendall(out, ",");
            }
            first = 0;
            sqlite3_str_appendall(out, "{\"optionId\":");
            pic_rpc_quote(out, coid);
            sqlite3_str_appendall(out, ",\"name\":");
            pic_rpc_quote(out, cname);
            sqlite3_str_appendall(out, ",\"kind\":");
            pic_rpc_quote(out, ckind);
            sqlite3_str_appendall(out, "}");
        }
    }
    sqlite3_finalize(q);
    sqlite3_str_appendall(out, "]}");
    res = sqlite3_str_finish(out);
    copy = res ? strdup(res) : strdup("{}");
    sqlite3_free(res);
    return copy;
}

static pic_acp_perm_decision sa_on_permission(void *ctx, const char *params_json, int stop_fd, char *option_id_out,
                                              size_t option_cap) {
    sa_live *h = ctx;
    sqlite3 *mem = NULL;
    char title[256] = "Permission request", ask_id[PIC_ASK_ID_LEN + 1] = "", ask_key[128];
    char *perm_json = NULL;
    char decision[24] = "deny", explicit_opt[128] = "", by[24] = "rpc", pmode[24] = "";
    int decided_in_mem = 0;
    long long seq = 0;
    pic_acp_perm_decision outcome = PIC_ACP_PERM_CANCEL;

    if (!h) {
        return PIC_ACP_PERM_CANCEL;
    }
    pthread_mutex_lock(&h->mu);
    (void)snprintf(pmode, sizeof pmode, "%s", h->permission_mode);
    pthread_mutex_unlock(&h->mu);
    if (sqlite3_open(":memory:", &mem) != SQLITE_OK) {
        return PIC_ACP_PERM_CANCEL;
    }
    if (strcmp(pmode, "read-only") == 0) {
        sqlite3_close(mem);
        return PIC_ACP_PERM_CANCEL;
    }
    if (strcmp(pmode, "allow") == 0) {
        outcome = sa_pick_option(mem, params_json, "allow", NULL, option_id_out, option_cap);
        sqlite3_close(mem);
        return outcome;
    }

    perm_json = sa_build_perm_json(mem, params_json, title, sizeof title);

    pthread_mutex_lock(&h->mu);
    seq = ++h->perm_seq;
    h->perm_waiting = 0;
    h->perm_decided = 0;
    h->perm_ask_settled = 0;
    h->perm_decision[0] = '\0';
    h->perm_option_id[0] = '\0';
    h->perm_by[0] = '\0';
    h->pending_ask_id[0] = '\0';
    pthread_mutex_unlock(&h->mu);

    (void)snprintf(ask_key, sizeof ask_key, "subperm:%s:%lld", h->id, seq);

    /* Open durable pic_ask in parent journal BEFORE exposing perm_waiting so in-process callers
     * always settle pic_ask_answer() first (strict first-writer-wins with human /asks). */
    long long ask_exp_ms = 0;
    {
        pic_store s;
        if (sa_open_db(h->db_path, &s, NULL, 0) == 0) {
            char ask_title[160], ask_body[512];
            pic_ask_new an;
            const char *kcap = strcmp(h->kind, "subagent") == 0 ? "Subagent" : "Subharness";
            (void)snprintf(ask_title, sizeof ask_title, "%s %s: %.80s", kcap, h->id, title);
            (void)snprintf(ask_body, sizeof ask_body, "%s %s requests permission: %s", kcap, h->id, title);
            memset(&an, 0, sizeof an);
            an.key = ask_key;
            an.session = h->parent_session;
            an.kind = "select";
            an.title = ask_title;
            an.body = ask_body;
            an.options = "[\"Allow\",\"Allow for this conversation\",\"Deny\"]";
            if (pic_ask_open(&s, &an, ask_id) == 0 && ask_id[0]) {
                sqlite3_stmt *eq = NULL;
                if (sqlite3_prepare_v2(s.db, "SELECT expires_ms FROM pic_ask WHERE id = ?1", -1, &eq, NULL) ==
                    SQLITE_OK) {
                    sqlite3_bind_text(eq, 1, ask_id, -1, SQLITE_STATIC);
                    if (sqlite3_step(eq) == SQLITE_ROW) {
                        ask_exp_ms = sqlite3_column_int64(eq, 0);
                    }
                }
                sqlite3_finalize(eq);
            }
            pic_close(&s);
        }
    }

    pthread_mutex_lock(&h->mu);
    (void)snprintf(h->pending_ask_id, sizeof h->pending_ask_id, "%s", ask_id);
    (void)snprintf(h->pending_perm_title, sizeof h->pending_perm_title, "%s", title);
    h->pending_ask_expires_ms = ask_exp_ms;
    h->perm_waiting = 1;
    sa_tx_push_perm_locked(h, title, "pending");
    pthread_mutex_unlock(&h->mu);
    if (ask_exp_ms > 0) {
        sa_pipe_signal(sa_ctrl_wake[1]);
    }

    sa_db_set_pending_perm(h, perm_json, ask_id, "requires_action");
    /* Wake any waiter that stops on permission pause (e.g. steer_subagent with wait:true). */
    pthread_mutex_lock(&h->mu);
    pthread_cond_broadcast(&h->turn_cond);
    sa_pipe_signal(h->turn_pipe[1]);
    pthread_mutex_unlock(&h->mu);

    /* Notify parent LLM via inbox when permissionMode is ask-parent (never in portal mode). */
    if (!h->is_portal && strcmp(pmode, "ask-parent") == 0) {
        char c_title[256], msg[768];
        const char *klabel = h->kind[0] ? h->kind : sa_kind_for(h->harness);
        pic_acp_sanitize(title, c_title, sizeof c_title, sizeof c_title - 1);
        (void)snprintf(msg, sizeof msg,
                       "[%s %s \xc2\xb7 NEEDS_PERMISSION] %s — call agent_permission(id=\"%s\", "
                       "decision=\"allow\"|\"allow_always\"|\"deny\")",
                       klabel, h->id, c_title, h->id);
        sa_deliver_inbox(h->db_path, h->parent_session, h->id, h->deliver_mode, ask_key, msg);
    }

    /* Block waiting for first-writer-wins: in-memory agent_permission/RPC OR durable pic_ask answer.
     * Pure event-driven wait: woken immediately by pic_subagent_permission, sa_on_ask_settle,
     * sa_ctrl_listener (OS bell), stop/steer, or SIGINT — ZERO polling and ZERO timedwait! */
    int ask_settled = 0;
    for (;;) {
        int cancelled = 0;
        uint64_t seen_gen;
        pthread_mutex_lock(&h->mu);
        seen_gen = h->perm_wake_gen;
        if (h->perm_decided) {
            (void)snprintf(decision, sizeof decision, "%s", h->perm_decision);
            (void)snprintf(explicit_opt, sizeof explicit_opt, "%s", h->perm_option_id);
            (void)snprintf(by, sizeof by, "%s", h->perm_by[0] ? h->perm_by : "rpc");
            decided_in_mem = 1;
            ask_settled = h->perm_ask_settled;
            pthread_mutex_unlock(&h->mu);
            break;
        }
        if (h->cancel_requested || h->terminate_requested || h->shutdown_requested || h->cancel_for_steer ||
            pic_interrupted) {
            cancelled = 1;
        }
        pthread_mutex_unlock(&h->mu);
        if (cancelled || sa_fd_ready(stop_fd)) {
            (void)snprintf(decision, sizeof decision, "cancel");
            break;
        }
        /* Check pic_ask for out-of-process / phone / attach / /asks answers BEFORE sleeping. */
        if (ask_id[0]) {
            pic_store s;
            if (sa_open_db(h->db_path, &s, NULL, 0) == 0) {
                char astate[24] = "";
                char *aval = NULL;
                if (pic_ask_state(&s, ask_id, astate, sizeof astate, &aval) == 0 && strcmp(astate, "open") != 0) {
                    if (strcmp(astate, "answered") == 0 && aval) {
                        char *txt = sa_sql_text(mem, "SELECT json_extract(?1, '$')", aval, NULL, NULL);
                        if (txt && strcmp(txt, "Allow") == 0) {
                            (void)snprintf(decision, sizeof decision, "allow");
                        } else if (txt && strcmp(txt, PIC_PERM_ALWAYS) == 0) {
                            (void)snprintf(decision, sizeof decision, "allow_always");
                        } else {
                            (void)snprintf(decision, sizeof decision, "deny");
                        }
                        free(txt);
                    } else {
                        (void)snprintf(decision, sizeof decision, "deny");
                    }
                    free(aval);
                    pic_close(&s);
                    break;
                }
                free(aval);
                pic_close(&s);
            }
        }
        pthread_mutex_lock(&h->mu);
        if (h->perm_wake_gen == seen_gen && !h->perm_decided && !h->cancel_requested && !h->terminate_requested &&
            !h->shutdown_requested && !h->cancel_for_steer && !pic_interrupted) {
            pthread_cond_wait(&h->perm_cond, &h->mu);
        }
        pthread_mutex_unlock(&h->mu);
    }

    /* Settle pic_ask if decided without pre-settling or cancelled so no stale open ask remains. */
    if (ask_id[0]) {
        pic_store s;
        if (sa_open_db(h->db_path, &s, NULL, 0) == 0) {
            if (decided_in_mem && !ask_settled) {
                const char *ans_val = strcmp(decision, "allow") == 0          ? "\"Allow\""
                                      : strcmp(decision, "allow_always") == 0 ? "\"" PIC_PERM_ALWAYS "\""
                                                                              : "\"Deny\"";
                (void)pic_ask_answer(&s, ask_id, ans_val, strcmp(by, "terminal") == 0 ? "terminal" : "rpc", NULL);
            } else if (!decided_in_mem && strcmp(decision, "cancel") == 0) {
                (void)pic_ask_withdraw(&s, ask_key);
            }
            pic_close(&s);
        }
    }

    pthread_mutex_lock(&h->mu);
    h->perm_waiting = 0;
    h->perm_decided = 0;
    h->perm_ask_settled = 0;
    h->pending_ask_id[0] = '\0';
    h->pending_perm_title[0] = '\0';
    h->pending_ask_expires_ms = 0;
    sa_tx_settle_perm_locked(h, (strcmp(decision, "allow") == 0 || strcmp(decision, "allow_always") == 0) ? "allowed"
                                : strcmp(decision, "cancel") == 0                                        ? "cancelled"
                                                                                                         : "denied");
    pthread_mutex_unlock(&h->mu);

    sa_db_set_pending_perm(h, NULL, NULL, "running");

    if (strcmp(decision, "cancel") == 0) {
        outcome = PIC_ACP_PERM_CANCEL;
    } else {
        outcome = sa_pick_option(mem, params_json, decision, explicit_opt[0] ? explicit_opt : NULL, option_id_out,
                                 option_cap);
    }
    free(perm_json);
    sqlite3_close(mem);
    return outcome;
}

static int sa_on_fs_read(void *ctx, const char *path, int line, int limit, char **content_out, size_t *len_out,
                         char *err, size_t errcap) {
    sa_live *h = ctx;
    return pic_acp_fs_read_file(h->workspace, path, line, limit, content_out, len_out, err, errcap);
}

/* ---- worker thread ------------------------------------------------------------------------- */

static int sa_notify_parent_done_ex(sa_live *h, const char *final_state, const char *err_msg, int turn_num,
                                    int ring_now) {
    char *text_copy = NULL, *clean_text = NULL, *msg = NULL;
    char clean_err[PIC_ERR_CAP] = "";
    const char *klabel = h->kind[0] ? h->kind : sa_kind_for(h->harness);
    int trunc = 0, accepted = 0;
    char key[128];
    if (h->is_portal || strcmp(h->deliver_mode, "wait") == 0 || strcmp(h->deliver_mode, "portal") == 0) {
        return 0;
    }
    if (err_msg && *err_msg) {
        pic_acp_sanitize(err_msg, clean_err, sizeof clean_err, sizeof clean_err - 1);
    }
    pthread_mutex_lock(&h->mu);
    if (h->out_buf && h->out_len > 0) {
        size_t take = h->out_len;
        if (take > PIC_SUBAGENT_INLINE_CAP) {
            take = pic_utf8_clip(h->out_buf, PIC_SUBAGENT_INLINE_CAP);
            trunc = 1;
        }
        text_copy = malloc(take + 1);
        if (text_copy) {
            memcpy(text_copy, h->out_buf, take);
            text_copy[take] = '\0';
        }
    }
    pthread_mutex_unlock(&h->mu);
    if (text_copy) {
        clean_text = sa_sanitize_alloc(text_copy, 1);
        free(text_copy);
    }
    if (strcmp(final_state, "failed") == 0 || (strcmp(final_state, "stopped") == 0 && clean_err[0])) {
        msg = sa_fmt(NULL, 0, "[%s %s \xc2\xb7 %s] %s", klabel, h->id,
                     strcmp(final_state, "failed") == 0 ? "FAILED" : "STOPPED",
                     clean_err[0] ? clean_err : "subagent failed");
    } else if (trunc) {
        msg = sa_fmt(NULL, 0,
                     "[%s %s \xc2\xb7 %s]\n%s\n[Output truncated at 50 KB; full output saved — call "
                     "agent_inspect(id=\"%s\", offset=51200) to read.]",
                     klabel, h->id, strcmp(final_state, "done") == 0 ? "DONE" : final_state,
                     clean_text ? clean_text : "", h->id);
    } else {
        msg = sa_fmt(NULL, 0, "[%s %s \xc2\xb7 %s]\n%s", klabel, h->id,
                     strcmp(final_state, "done") == 0 ? "DONE" : final_state,
                     clean_text && *clean_text ? clean_text : "(no output)");
    }
    free(clean_text);
    if (msg) {
        (void)snprintf(key, sizeof key, "subdone:%s:%d", h->id, turn_num);
        accepted = sa_deliver_inbox_ex(h->db_path, h->parent_session, h->id, h->deliver_mode, key, msg, ring_now);
        free(msg);
    }
    return accepted;
}

static void sa_notify_parent_done(sa_live *h, const char *final_state, const char *err_msg, int turn_num) {
    (void)sa_notify_parent_done_ex(h, final_state, err_msg, turn_num, 1);
}

static void *sa_worker(void *arg) {
    sa_live *h = arg;
    void *ac = NULL;
    char err[PIC_ERR_CAP] = "";
    char depth_env[48], parent_env[128], resolved_db[PATH_MAX] = "";
    const char *envp[4];
    int first_turn = 1;
    pic_acp_session_opts sopts;

    (void)snprintf(depth_env, sizeof depth_env, "PIC_SUBAGENT_DEPTH=%d", h->depth + 1);
    (void)snprintf(parent_env, sizeof parent_env, "PIC_PARENT=%s", h->parent_session);
    envp[0] = depth_env;
    envp[1] = "PIC_ORIGIN=agent";
    envp[2] = parent_env;
    envp[3] = NULL;

    ac = h->drv->open(h->harness, h->workspace, envp, h->db_path,
                      h->timeout_ms > 0 ? h->timeout_ms : SA_DEFAULT_TIMEOUT_MS, err, sizeof err);
    if (!ac) {
        char clean_err[PIC_ERR_CAP];
        pic_acp_sanitize(err[0] ? err : "cannot open subagent harness", clean_err, sizeof clean_err,
                         sizeof clean_err - 1);
        if (!h->resume_existing) {
            sa_fire_stop_hook(h, "failed", clean_err);
        }
        pthread_mutex_lock(&h->mu);
        if (!h->resume_existing) {
            (void)snprintf(h->state, sizeof h->state, "failed");
        }
        h->ready = 1;
        h->ready_ok = 0;
        (void)snprintf(h->ready_err, sizeof h->ready_err, "%s", clean_err);
        h->terminated = 1;
        h->cfg_pending = 0;
        h->cfg_done = 1;
        pthread_cond_broadcast(&h->ready_cond);
        pthread_cond_broadcast(&h->turn_cond);
        pthread_cond_broadcast(&h->cfg_cond);
        sa_pipe_signal(h->turn_pipe[1]);
        pthread_mutex_unlock(&h->mu);
        pic_userdb_close();
        return NULL;
    }

    memset(&sopts, 0, sizeof sopts);
    sopts.cwd = h->workspace;
    sopts.system_prompt = h->system_prompt;
    sopts.system_prompt_mode = h->system_prompt_mode[0] ? h->system_prompt_mode : "append";
    sopts.model = h->model[0] ? h->model : NULL;
    sopts.thinking = h->thinking[0] ? h->thinking : NULL;
    sopts.permission_mode = sa_acp_perm_for_sub(h->permission_mode);
    sopts.max_requests = h->max_turns > 0 ? h->max_turns : 0;
    if ((strcmp(h->context_mode, "fork") == 0 && h->parent_session[0]) || h->resume_existing) {
        if (!h->resume_existing) {
            sopts.fork_from = h->parent_session;
            sopts.fork_at = 0;
        }
        /* Pass db_path only when inside workspace (built-in pic already received --db via argv). */
        {
            char ignore_err[128];
            if (pic_acp_path_in_workspace(h->workspace, h->db_path, 1, resolved_db, sizeof resolved_db, ignore_err,
                                          sizeof ignore_err) == 0) {
                sopts.db_path = resolved_db;
            }
        }
    }

    {
        char csid[128] = "";
        int sess_rc;
        if (h->resume_existing) {
            if (!h->drv->session_load) {
                (void)snprintf(err, sizeof err, "driver '%s' does not support resuming sessions", h->protocol);
                sess_rc = -1;
            } else {
                sess_rc = h->drv->session_load(ac, h->child_session_id, &sopts, err, sizeof err);
                if (sess_rc == 0) {
                    (void)snprintf(csid, sizeof csid, "%s", h->child_session_id);
                }
            }
        } else {
            sess_rc = h->drv->session_new(ac, &sopts, csid, sizeof csid, err, sizeof err);
        }
        if (sess_rc != 0) {
            char clean_err[PIC_ERR_CAP];
            h->drv->close(ac);
            pic_acp_sanitize(err[0] ? err : (h->resume_existing ? "session/load failed" : "session/new failed"),
                             clean_err, sizeof clean_err, sizeof clean_err - 1);
            if (!h->resume_existing) {
                sa_fire_stop_hook(h, "failed", clean_err);
            }
            pthread_mutex_lock(&h->mu);
            if (!h->resume_existing) {
                (void)snprintf(h->state, sizeof h->state, "failed");
            }
            h->ready = 1;
            h->ready_ok = 0;
            (void)snprintf(h->ready_err, sizeof h->ready_err, "%s", clean_err);
            h->terminated = 1;
            h->cfg_pending = 0;
            h->cfg_done = 1;
            pthread_cond_broadcast(&h->ready_cond);
            pthread_cond_broadcast(&h->turn_cond);
            pthread_cond_broadcast(&h->cfg_cond);
            sa_pipe_signal(h->turn_pipe[1]);
            pthread_mutex_unlock(&h->mu);
            pic_userdb_close();
            return NULL;
        }
        pthread_mutex_lock(&h->mu);
        (void)snprintf(h->child_session_id, sizeof h->child_session_id, "%s", csid);
        if (h->drv->agent_name) {
            const char *an = h->drv->agent_name(ac);
            if (an && *an) {
                pic_acp_sanitize(an, h->agent_name, sizeof h->agent_name, sizeof h->agent_name - 1);
            }
        }
        if (!h->model[0] && h->drv->active_model) {
            const char *am = h->drv->active_model(ac);
            if (am && *am) {
                pic_acp_sanitize(am, h->model, sizeof h->model, sizeof h->model - 1);
            }
        }
        if (!h->thinking[0] && h->drv->active_effort) {
            const char *ae = h->drv->active_effort(ac);
            if (ae && *ae) {
                pic_acp_sanitize(ae, h->thinking, sizeof h->thinking, sizeof h->thinking - 1);
            }
        }
        if (h->drv->available_models) {
            const char *avm = h->drv->available_models(ac);
            if (avm && *avm) {
                pic_acp_sanitize(avm, h->available_models, sizeof h->available_models, sizeof h->available_models - 1);
            }
        }
        if (h->drv->available_efforts) {
            const char *ave = h->drv->available_efforts(ac);
            if (ave && *ave) {
                pic_acp_sanitize(ave, h->available_efforts, sizeof h->available_efforts,
                                 sizeof h->available_efforts - 1);
            }
        }
        /* Queue initial task for the turn loop (NULL in idle Portal Mode). */
        int has_init = 0;
        if (h->initial_task) {
            (void)sa_q_push_back_locked(h, h->initial_task);
            free(h->initial_task);
            h->initial_task = NULL;
            has_init = 1;
        } else {
            (void)snprintf(h->state, sizeof h->state, "idle");
        }
        pthread_mutex_unlock(&h->mu);
        sa_db_update_live(h, has_init ? "running" : "idle", NULL, h->resume_existing ? -1 : 0);
        pthread_mutex_lock(&h->mu);
        h->ready = 1;
        h->ready_ok = 1;
        pthread_cond_broadcast(&h->ready_cond);
        pthread_mutex_unlock(&h->mu);
    }

    for (;;) {
        sa_prompt_item item;
        char *prompt_raw = NULL;
        char *prompt_send = NULL;
        char *clean_user = NULL;
        pic_acp_callbacks cb;
        pic_acp_prompt_result res;
        int rc;
        memset(&item, 0, sizeof item);

        pthread_mutex_lock(&h->mu);
        while (!h->terminate_requested && !h->shutdown_requested && !h->cfg_pending && h->prompt_q_count == 0) {
            pthread_cond_wait(&h->cmd_cond, &h->mu);
        }
        if (h->terminate_requested || h->shutdown_requested) {
            sa_q_clear_locked(h);
            h->cfg_pending = 0;
            h->cfg_rc = -1;
            h->cfg_done = 1;
            pthread_cond_broadcast(&h->cfg_cond);
            pthread_mutex_unlock(&h->mu);
            break;
        }
        if (h->cfg_pending) {
            char req_model[160], req_think[64], req_perm[24], csid[128], cerr[PIC_ERR_CAP] = "";
            const char *acp_perm = NULL;
            int crc = -1;
            (void)snprintf(req_model, sizeof req_model, "%s", h->cfg_model);
            (void)snprintf(req_think, sizeof req_think, "%s", h->cfg_thinking);
            (void)snprintf(req_perm, sizeof req_perm, "%s", h->cfg_perm);
            (void)snprintf(csid, sizeof csid, "%s", h->child_session_id);
            h->cfg_pending = 0;
            pthread_mutex_unlock(&h->mu);

            if (req_perm[0]) {
                acp_perm = sa_acp_perm_for_sub(req_perm);
            }
            if (!h->drv->configure) {
                sa_errf(cerr, sizeof cerr, "protocol driver '%s' does not support live reconfiguration", h->protocol);
            } else {
                crc = h->drv->configure(ac, csid, req_model[0] ? req_model : NULL, req_think[0] ? req_think : NULL,
                                        acp_perm, cerr, sizeof cerr);
            }
            if (crc == 0) {
                pthread_mutex_lock(&h->mu);
                if (req_model[0]) {
                    const char *am = h->drv->active_model ? h->drv->active_model(ac) : NULL;
                    pic_acp_sanitize((am && *am) ? am : req_model, h->model, sizeof h->model, sizeof h->model - 1);
                } else if (h->drv->active_model) {
                    const char *am = h->drv->active_model(ac);
                    if (am && *am) {
                        pic_acp_sanitize(am, h->model, sizeof h->model, sizeof h->model - 1);
                    }
                }
                if (req_think[0]) {
                    const char *ae = h->drv->active_effort ? h->drv->active_effort(ac) : NULL;
                    pic_acp_sanitize((ae && *ae) ? ae : req_think, h->thinking, sizeof h->thinking,
                                     sizeof h->thinking - 1);
                } else if (h->drv->active_effort) {
                    const char *ae = h->drv->active_effort(ac);
                    if (ae && *ae) {
                        pic_acp_sanitize(ae, h->thinking, sizeof h->thinking, sizeof h->thinking - 1);
                    }
                }
                if (req_perm[0]) {
                    (void)snprintf(h->permission_mode, sizeof h->permission_mode, "%s", req_perm);
                }
                if (h->drv->available_models) {
                    const char *avm = h->drv->available_models(ac);
                    if (avm && *avm) {
                        pic_acp_sanitize(avm, h->available_models, sizeof h->available_models,
                                         sizeof h->available_models - 1);
                    }
                }
                if (h->drv->available_efforts) {
                    const char *ave = h->drv->available_efforts(ac);
                    if (ave && *ave) {
                        pic_acp_sanitize(ave, h->available_efforts, sizeof h->available_efforts,
                                         sizeof h->available_efforts - 1);
                    }
                }
                pthread_mutex_unlock(&h->mu);
                sa_db_update_live(h, NULL, NULL, 0);
                pthread_mutex_lock(&h->mu);
                h->cfg_rc = 0;
                h->cfg_err[0] = '\0';
                h->cfg_done = 1;
                pthread_cond_broadcast(&h->cfg_cond);
                pthread_mutex_unlock(&h->mu);
            } else {
                char clean_err[PIC_ERR_CAP];
                int changed = 0;
                pic_acp_sanitize(cerr[0] ? cerr : "harness refused configuration change", clean_err, sizeof clean_err,
                                 sizeof clean_err - 1);
                /* Reconcile any earlier step (e.g. model/effort) that took effect before a later step failed. */
                pthread_mutex_lock(&h->mu);
                if (h->drv->active_model) {
                    const char *am = h->drv->active_model(ac);
                    if (am && *am) {
                        char nm[sizeof h->model];
                        pic_acp_sanitize(am, nm, sizeof nm, sizeof nm - 1);
                        if (nm[0] && strcmp(nm, h->model) != 0) {
                            (void)snprintf(h->model, sizeof h->model, "%s", nm);
                            changed = 1;
                        }
                    }
                }
                if (h->drv->active_effort) {
                    const char *ae = h->drv->active_effort(ac);
                    if (ae && *ae) {
                        char ne[sizeof h->thinking];
                        pic_acp_sanitize(ae, ne, sizeof ne, sizeof ne - 1);
                        if (ne[0] && strcmp(ne, h->thinking) != 0) {
                            (void)snprintf(h->thinking, sizeof h->thinking, "%s", ne);
                            changed = 1;
                        }
                    }
                }
                if (h->drv->available_models) {
                    const char *avm = h->drv->available_models(ac);
                    if (avm && *avm) {
                        pic_acp_sanitize(avm, h->available_models, sizeof h->available_models,
                                         sizeof h->available_models - 1);
                    }
                }
                if (h->drv->available_efforts) {
                    const char *ave = h->drv->available_efforts(ac);
                    if (ave && *ave) {
                        pic_acp_sanitize(ave, h->available_efforts, sizeof h->available_efforts,
                                         sizeof h->available_efforts - 1);
                    }
                }
                pthread_mutex_unlock(&h->mu);
                if (changed) {
                    sa_db_update_live(h, NULL, NULL, 0);
                }
                pthread_mutex_lock(&h->mu);
                h->cfg_rc = -1;
                (void)snprintf(h->cfg_err, sizeof h->cfg_err, "%s", clean_err);
                h->cfg_done = 1;
                pthread_cond_broadcast(&h->cfg_cond);
                pthread_mutex_unlock(&h->mu);
            }
            continue;
        }
        int had_backlog = 0;
        if (!sa_q_pop_front_ex_locked(h, &item)) {
            pthread_mutex_unlock(&h->mu);
            continue;
        }
        prompt_raw = item.text;
        item.text = NULL;
        if (!prompt_raw) {
            sa_prompt_item_free(&item);
            pthread_mutex_unlock(&h->mu);
            continue;
        }
        had_backlog = h->ctrl_backlog;
        h->ctrl_backlog = 0;
        h->cancel_requested = 0;
        h->cancel_for_steer = 0;
        h->busy = 1;
        h->turn_finishing = 0;
        h->active_tool[0] = '\0';
        h->turn_base_cost = h->cost_usd;
        (void)snprintf(h->state, sizeof h->state, "running");
        if (sa_is_generic_portal_title_locked(h)) {
            char snippet[160];
            sa_make_title_snippet(prompt_raw, snippet, sizeof snippet, 80);
            if (snippet[0]) {
                (void)snprintf(h->title, sizeof h->title, "%s", snippet);
            }
        }
        if (!first_turn && h->out_buf && h->out_len > 0 && h->out_len + 2 < SA_OUTPUT_DB_CAP) {
            if (h->out_len + 2 > h->out_cap) {
                size_t ncap = h->out_cap ? h->out_cap * 2 : 4096;
                if (ncap > SA_OUTPUT_DB_CAP + 1) {
                    ncap = SA_OUTPUT_DB_CAP + 1;
                }
                char *nb = realloc(h->out_buf, ncap);
                if (nb) {
                    h->out_buf = nb;
                    h->out_cap = ncap;
                }
            }
            if (h->out_buf && h->out_len + 2 <= h->out_cap) {
                h->out_buf[h->out_len++] = '\n';
                h->out_buf[h->out_len] = '\0';
            }
        }
        /* Drain stale stop wakeups while holding h->mu so signals arriving after unlock are never lost. */
        sa_pipe_drain(h->stop_pipe[0]);
        pthread_mutex_unlock(&h->mu);
        if (had_backlog) {
            sa_pipe_signal(sa_ctrl_wake[1]);
        }

        clean_user = sa_sanitize_alloc(prompt_raw, 1);
        if (clean_user && *clean_user) {
            pthread_mutex_lock(&h->mu);
            sa_tx_append_text_locked(h, "user", clean_user, strlen(clean_user), 0);
            pthread_mutex_unlock(&h->mu);
        }
        sa_db_update_live_ex(h, "running", NULL, 0, "user", clean_user ? clean_user : "");
        free(clean_user);

        if (first_turn && h->system_prompt && h->system_prompt[0] && h->drv->prepend_preamble) {
            prompt_send = h->drv->prepend_preamble(ac, h->system_prompt, prompt_raw);
        } else {
            prompt_send = strdup(prompt_raw);
        }
        free(prompt_raw);
        first_turn = 0;

        if (!prompt_send) {
            sa_prompt_item_free(&item);
            pthread_mutex_lock(&h->mu);
            sa_tx_append_text_locked(h, "error", "out of memory", 13, 0);
            pthread_mutex_unlock(&h->mu);
            sa_db_update_live(h, "failed", "out of memory", 1);
            sa_fire_stop_hook(h, "failed", "out of memory");
            sa_notify_parent_done(h, "failed", "out of memory", h->total_turns + 1);
            pthread_mutex_lock(&h->mu);
            h->busy = 0;
            h->turn_finishing = 0;
            h->completed_turns++;
            pthread_cond_broadcast(&h->turn_cond);
            sa_pipe_signal(h->turn_pipe[1]);
            pthread_mutex_unlock(&h->mu);
            break;
        }

        memset(&cb, 0, sizeof cb);
        cb.ctx = h;
        pthread_mutex_lock(&h->mu);
        cb.read_only = strcmp(h->permission_mode, "read-only") == 0 ? 1 : 0;
        pthread_mutex_unlock(&h->mu);
        cb.workspace = h->workspace;
        cb.on_text = sa_on_text;
        cb.on_thought = sa_on_thought;
        cb.on_tool = sa_on_tool;
        cb.on_subagent = sa_on_subagent;
        cb.on_usage = sa_on_usage;
        cb.on_quota = sa_on_quota;
        cb.on_permission = sa_on_permission;
        cb.on_fs_read = sa_on_fs_read;

        memset(&res, 0, sizeof res);
        err[0] = '\0';
        if (item.nimages > 0) {
            if (!h->drv->prompt_ex) {
                sa_errf(err, sizeof err, "protocol driver '%s' does not support image prompts", h->protocol);
                rc = -1;
            } else {
                pic_acp_image imgs[PIC_REQUEST_IMAGES];
                size_t ni = item.nimages < PIC_REQUEST_IMAGES ? item.nimages : PIC_REQUEST_IMAGES;
                for (size_t i = 0; i < ni; i++) {
                    imgs[i].mime = item.images[i].mime;
                    imgs[i].data_b64 = item.images[i].data_b64;
                }
                rc = h->drv->prompt_ex(ac, h->child_session_id, prompt_send, imgs, ni, &cb, h->stop_pipe[0], &res, err,
                                       sizeof err);
            }
        } else {
            rc = h->drv->prompt(ac, h->child_session_id, prompt_send, &cb, h->stop_pipe[0], &res, err, sizeof err);
        }
        sa_prompt_item_free(&item);
        free(prompt_send);

        /* Record usage & turn stats. */
        {
            int was_steer_interrupt = 0, has_queued_steer = 0, was_cancel = 0, was_term = 0, turn_num = 0;
            int hit_spend = 0, hit_turns = 0;
            int res_cancelled = res.cancelled;
            int res_recoverable = res.recoverable;
            char sreason[PIC_ERR_CAP] = "";
            pthread_mutex_lock(&h->mu);
            h->total_turns++;
            turn_num = h->total_turns;
            h->active_tool[0] = '\0';
            if (res.input_tokens > 0) {
                h->input_tokens += res.input_tokens;
            }
            if (res.output_tokens > 0) {
                h->output_tokens += res.output_tokens;
            }
            if (res.context_used > 0) {
                h->context_used = res.context_used;
            }
            if (res.context_size > 0) {
                h->context_size = res.context_size;
            }
            if (res.has_cost && isfinite(res.cost_usd) && res.cost_usd >= 0.0) {
                h->cost_usd = h->turn_base_cost + res.cost_usd;
                h->has_cost = 1;
            }
            if (res.quota_json[0] == '[') {
                char merged[PIC_ACP_QUOTA_CAP] = "";
                if (pic_acp_quota_merge_json(h->quota_json, res.quota_json, merged, sizeof merged) > 0) {
                    (void)snprintf(h->quota_json, sizeof h->quota_json, "%s", merged);
                }
            }
            was_steer_interrupt = h->cancel_for_steer;
            has_queued_steer = (h->prompt_q_count > 0);
            was_cancel = h->cancel_requested;
            was_term = h->terminate_requested || h->shutdown_requested;
            if (h->stop_reason[0]) {
                (void)snprintf(sreason, sizeof sreason, "%s", h->stop_reason);
            }
            if (h->max_turns > 0 && h->total_turns >= h->max_turns) {
                hit_turns = 1;
            }
            /* Keep busy=1 (with turn_finishing=1) until the exact critical section that increments
             * completed_turns, so concurrent wait=1 steers never observe busy==0 before completed_turns++.
             * An interrupting steer that will continue to the next turn does not increment completed_turns. */
            if (was_steer_interrupt && !hit_turns && !was_term) {
                h->busy = 0;
                h->turn_finishing = 0;
            } else {
                h->turn_finishing = 1;
            }
            pthread_mutex_unlock(&h->mu);
            pic_acp_prompt_result_free(&res);

            /* Flush latest metrics before checking spend cap. */
            if (rc != 0 && !was_term && !was_cancel && !was_steer_interrupt) {
                char clean_err[PIC_ERR_CAP];
                pic_acp_sanitize(err[0] ? err : "subagent prompt failed", clean_err, sizeof clean_err,
                                 sizeof clean_err - 1);
                pthread_mutex_lock(&h->mu);
                sa_tx_append_text_locked(h, "error", clean_err, strlen(clean_err), 0);
                if (h->is_portal && res_recoverable && !hit_turns) {
                    sa_q_clear_locked(h);
                }
                pthread_mutex_unlock(&h->mu);
                if (h->is_portal && res_recoverable && !hit_turns) {
                    /* Interactive Portal Mode: keep the live ACP session open after a synchronized
                     * JSON-RPC turn error so the user can retry or send "continue". */
                    sa_db_update_live_ex(h, "idle", clean_err, 0, "error", clean_err);
                    pthread_mutex_lock(&h->mu);
                    h->busy = 0;
                    h->turn_finishing = 0;
                    h->completed_turns++;
                    pthread_cond_broadcast(&h->turn_cond);
                    sa_pipe_signal(h->turn_pipe[1]);
                    pthread_mutex_unlock(&h->mu);
                    continue;
                }
                {
                    int ring = sa_notify_parent_done_ex(h, "failed", clean_err, turn_num, 0);
                    sa_db_update_live(h, "failed", clean_err, 1);
                    if (ring) {
                        sa_ring_parent_inbox(h->db_path, h->parent_session);
                    }
                    sa_fire_stop_hook(h, "failed", clean_err);
                }
                pthread_mutex_lock(&h->mu);
                h->busy = 0;
                h->turn_finishing = 0;
                h->completed_turns++;
                pthread_cond_broadcast(&h->turn_cond);
                sa_pipe_signal(h->turn_pipe[1]);
                pthread_mutex_unlock(&h->mu);
                break;
            }

            /* Check tree spend cap (never double-counting mirrored descendants). */
            {
                double setting_cap = sa_setting_max_spend();
                double eff_cap = setting_cap;
                if (h->max_spend > 0.0 && (eff_cap <= 0.0 || h->max_spend < eff_cap)) {
                    eff_cap = h->max_spend;
                }
                if (eff_cap > 0.0) {
                    sa_db_update_live(h, NULL, NULL, 0);
                    if (sa_tree_spend(h->db_path, h->parent_session) > eff_cap) {
                        hit_spend = 1;
                    }
                }
            }

            if (hit_spend) {
                pthread_mutex_lock(&h->mu);
                sa_tx_append_text_locked(h, "error", "subagent spend cap exceeded", 27, 0);
                pthread_mutex_unlock(&h->mu);
                int ring = sa_notify_parent_done_ex(h, "stopped", "subagent spend cap exceeded", turn_num, 0);
                sa_db_update_live(h, "stopped", "subagent spend cap exceeded", 1);
                if (ring) {
                    sa_ring_parent_inbox(h->db_path, h->parent_session);
                }
                sa_stop_tree_for_spend(h->parent_session, "subagent spend cap exceeded");
                sa_fire_stop_hook(h, "stopped", "subagent spend cap exceeded");
                pthread_mutex_lock(&h->mu);
                h->busy = 0;
                h->turn_finishing = 0;
                h->completed_turns++;
                pthread_cond_broadcast(&h->turn_cond);
                sa_pipe_signal(h->turn_pipe[1]);
                pthread_mutex_unlock(&h->mu);
                break;
            }

            if (was_term) {
                if (sreason[0]) {
                    pthread_mutex_lock(&h->mu);
                    sa_tx_append_text_locked(h, "error", sreason, strlen(sreason), 0);
                    pthread_mutex_unlock(&h->mu);
                }
                int ring = sreason[0] ? sa_notify_parent_done_ex(h, "stopped", sreason, turn_num, 0) : 0;
                sa_db_update_live(h, "stopped", sreason[0] ? sreason : NULL, 1);
                if (ring) {
                    sa_ring_parent_inbox(h->db_path, h->parent_session);
                }
                sa_fire_stop_hook(h, "stopped", sreason[0] ? sreason : NULL);
                pthread_mutex_lock(&h->mu);
                h->busy = 0;
                h->turn_finishing = 0;
                h->completed_turns++;
                pthread_cond_broadcast(&h->turn_cond);
                sa_pipe_signal(h->turn_pipe[1]);
                pthread_mutex_unlock(&h->mu);
                break;
            }

            if (was_steer_interrupt) {
                if (hit_turns) {
                    int ring;
                    pthread_mutex_lock(&h->mu);
                    sa_q_clear_locked(h);
                    sa_tx_append_text_locked(h, "error", "subagent maxTurns reached", 25, 0);
                    pthread_mutex_unlock(&h->mu);
                    ring = sa_notify_parent_done_ex(h, "stopped", "subagent maxTurns reached", turn_num, 0);
                    sa_db_update_live(h, "stopped", "subagent maxTurns reached", 1);
                    if (ring) {
                        sa_ring_parent_inbox(h->db_path, h->parent_session);
                    }
                    sa_fire_stop_hook(h, "stopped", "subagent maxTurns reached");
                    pthread_mutex_lock(&h->mu);
                    h->busy = 0;
                    h->turn_finishing = 0;
                    h->completed_turns++;
                    pthread_cond_broadcast(&h->turn_cond);
                    sa_pipe_signal(h->turn_pipe[1]);
                    pthread_mutex_unlock(&h->mu);
                    break;
                }
                /* Interrupted to run newly queued steer prompt immediately; do not mark done yet. */
                sa_db_update_live(h, "running", NULL, 0);
                continue;
            }

            if (was_cancel || res_cancelled) {
                sa_db_update_live(h, "idle", NULL, 0);
                pthread_mutex_lock(&h->mu);
                h->busy = 0;
                h->turn_finishing = 0;
                h->completed_turns++;
                pthread_cond_broadcast(&h->turn_cond);
                sa_pipe_signal(h->turn_pipe[1]);
                pthread_mutex_unlock(&h->mu);
                if (hit_turns) {
                    break;
                }
                continue;
            }

            /* Normal turn completion. If a non-interrupting message is queued and maxTurns allows another
             * turn, deliver Turn N's completion and wake waiters before running the next queued turn. */
            if (has_queued_steer && !hit_turns) {
                int ring = sa_notify_parent_done_ex(h, "done", NULL, turn_num, 0);
                sa_db_update_live(h, "running", NULL, 0);
                if (ring) {
                    sa_ring_parent_inbox(h->db_path, h->parent_session);
                }
                pthread_mutex_lock(&h->mu);
                h->busy = 0;
                h->turn_finishing = 0;
                h->completed_turns++;
                pthread_cond_broadcast(&h->turn_cond);
                sa_pipe_signal(h->turn_pipe[1]);
                pthread_mutex_unlock(&h->mu);
                continue;
            }

            if (hit_turns) {
                pthread_mutex_lock(&h->mu);
                sa_q_clear_locked(h);
                pthread_mutex_unlock(&h->mu);
            }
            if (h->is_portal && !hit_turns) {
                /* Interactive Portal Mode: return cleanly to idle for the next human turn with zero
                 * parent conversation inbox spam. */
                sa_db_update_live(h, "idle", NULL, 0);
            } else {
                int ring = sa_notify_parent_done_ex(h, "done", NULL, turn_num, 0);
                sa_db_update_live(h, "done", NULL, 1);
                if (ring) {
                    sa_ring_parent_inbox(h->db_path, h->parent_session);
                }
                sa_fire_stop_hook(h, "done", NULL);
            }
            pthread_mutex_lock(&h->mu);
            h->busy = 0;
            h->turn_finishing = 0;
            h->completed_turns++;
            pthread_cond_broadcast(&h->turn_cond);
            sa_pipe_signal(h->turn_pipe[1]);
            pthread_mutex_unlock(&h->mu);
            if (hit_turns) {
                break;
            }
        }
    }

    h->drv->close(ac);
    {
        char final_err[PIC_ERR_CAP] = "";
        int mark_stopped = 0, turns_done = 0;
        pthread_mutex_lock(&h->mu);
        if (h->terminate_requested) {
            if (strcmp(h->state, "stopped") != 0) {
                (void)snprintf(h->state, sizeof h->state, "stopped");
                mark_stopped = 1;
            }
        } else if (strcmp(h->state, "done") != 0 && strcmp(h->state, "failed") != 0 &&
                   strcmp(h->state, "stopped") != 0) {
            (void)snprintf(h->state, sizeof h->state, "stopped");
            mark_stopped = 1;
        }
        if (h->stop_reason[0]) {
            (void)snprintf(final_err, sizeof final_err, "%s", h->stop_reason);
        }
        turns_done = h->total_turns;
        h->terminated = 1;
        h->busy = 0;
        h->turn_finishing = 0;
        h->cfg_pending = 0;
        h->cfg_done = 1;
        sa_q_clear_locked(h);
        pthread_cond_broadcast(&h->turn_cond);
        pthread_cond_broadcast(&h->cfg_cond);
        sa_pipe_signal(h->turn_pipe[1]);
        pthread_mutex_unlock(&h->mu);
        if (mark_stopped) {
            sa_db_update_live(h, "stopped", final_err[0] ? final_err : NULL, 1);
            sa_fire_stop_hook(h, "stopped", final_err[0] ? final_err : NULL);
            if (final_err[0]) {
                sa_notify_parent_done(h, "stopped", final_err, turns_done);
            }
        }
    }
    sa_pipe_signal(sa_ctrl_wake[1]);
    pic_userdb_close();
    return NULL;
}

/* ---- cross-process event-driven control listener (OS file watch, ZERO polling) ------------- */

/* Returns 1 if the control was consumed (or is permanently inapplicable), 0 if a queued steer
 * could not be enqueued right now because prompt_q is full (row stays unacked until space opens). */
static int sa_apply_ctrl(sa_live *h, const char *action, const char *msg, int interrupt) {
    if (!h || !action || !*action) {
        return 1;
    }
    pthread_mutex_lock(&h->mu);
    if (h->terminated) {
        pthread_mutex_unlock(&h->mu);
        return 1;
    }
    if (strcmp(action, "steer") == 0 && msg && *msg) {
        if (h->max_turns > 0 && h->total_turns >= h->max_turns) {
            pthread_mutex_unlock(&h->mu);
            return 1;
        }
        if (interrupt) {
            if (sa_q_push_interrupt_locked(h, msg) != 0) {
                pthread_mutex_unlock(&h->mu);
                return 0;
            }
            h->ctrl_backlog = 0;
            if (h->busy && !h->turn_finishing) {
                h->cancel_for_steer = 1;
                sa_pipe_signal(h->stop_pipe[1]);
                h->perm_wake_gen++;
                pthread_cond_broadcast(&h->perm_cond);
            }
        } else {
            if (h->prompt_q_count >= SA_QUEUE_MAX || sa_q_push_back_locked(h, msg) != 0) {
                h->ctrl_backlog = 1;
                pthread_mutex_unlock(&h->mu);
                return 0;
            }
        }
        pthread_cond_broadcast(&h->cmd_cond);
    } else if (strcmp(action, "cancel") == 0) {
        h->cancel_requested = 1;
        h->ctrl_backlog = 0;
        sa_q_clear_locked(h);
        sa_pipe_signal(h->stop_pipe[1]);
        h->perm_wake_gen++;
        pthread_cond_broadcast(&h->perm_cond);
    } else if (strcmp(action, "terminate") == 0) {
        h->terminate_requested = 1;
        h->ctrl_backlog = 0;
        sa_q_clear_locked(h);
        sa_pipe_signal(h->stop_pipe[1]);
        h->perm_wake_gen++;
        pthread_cond_broadcast(&h->perm_cond);
        pthread_cond_broadcast(&h->cmd_cond);
        pthread_cond_broadcast(&h->cfg_cond);
    }
    pthread_mutex_unlock(&h->mu);
    return 1;
}

typedef struct {
    char db_path[PATH_MAX];
    char bell_path[PATH_MAX];
    int wfd;
} sa_db_watch;

static void sa_sync_watches(sa_db_watch *watches, size_t *nw, const pic_platform *p, int *has_unwatched) {
    char want[SA_LIVE_MAX][PATH_MAX];
    size_t nwant = 0;
    int unwatched = 0;

    pthread_mutex_lock(&sa_reg_mu);
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *h = sa_slots[i];
        int gone = 1;
        int dup = 0;
        if (!h || !h->db_path[0]) {
            continue;
        }
        pthread_mutex_lock(&h->mu);
        gone = h->terminated;
        pthread_mutex_unlock(&h->mu);
        if (gone) {
            continue;
        }
        for (size_t j = 0; j < nwant; j++) {
            if (strcmp(want[j], h->db_path) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup && nwant < SA_LIVE_MAX) {
            (void)snprintf(want[nwant++], PATH_MAX, "%s", h->db_path);
        }
    }
    pthread_mutex_unlock(&sa_reg_mu);

    /* Close watches whose journal has no live subagents anymore. */
    for (size_t i = 0; i < *nw;) {
        int keep = 0;
        for (size_t j = 0; j < nwant; j++) {
            if (strcmp(watches[i].db_path, want[j]) == 0) {
                keep = 1;
                break;
            }
        }
        if (!keep) {
            if (watches[i].wfd >= 0) {
                if (p->watch_end) {
                    p->watch_end(watches[i].wfd);
                } else {
                    close(watches[i].wfd);
                }
            }
            watches[i] = watches[--(*nw)];
        } else {
            i++;
        }
    }

    /* Open OS watches for newly active journals, and retry any entry whose watch previously failed. */
    for (size_t j = 0; j < nwant; j++) {
        size_t found = *nw;
        for (size_t i = 0; i < *nw; i++) {
            if (strcmp(watches[i].db_path, want[j]) == 0) {
                found = i;
                break;
            }
        }
        if (found < *nw) {
            if (watches[found].wfd < 0 && p->watch) {
                sa_ctrl_bell_touch_or_ring(watches[found].db_path, 0, watches[found].bell_path,
                                           sizeof watches[found].bell_path);
                if (watches[found].bell_path[0]) {
                    watches[found].wfd = p->watch(watches[found].bell_path);
                }
            }
        } else if (*nw < SA_LIVE_MAX) {
            sa_db_watch *w = &watches[*nw];
            memset(w, 0, sizeof *w);
            (void)snprintf(w->db_path, sizeof w->db_path, "%s", want[j]);
            w->wfd = -1;
            if (p->watch) {
                sa_ctrl_bell_touch_or_ring(w->db_path, 0, w->bell_path, sizeof w->bell_path);
                if (w->bell_path[0]) {
                    w->wfd = p->watch(w->bell_path);
                }
            }
            (*nw)++;
        } else {
            unwatched = 1;
        }
    }

    for (size_t i = 0; i < *nw; i++) {
        if (watches[i].wfd < 0) {
            unwatched = 1;
            break;
        }
    }
    if (has_unwatched) {
        *has_unwatched = unwatched;
    }
}

static long long sa_next_perm_expiry_ms(void) {
    long long earliest = 0;
    pthread_mutex_lock(&sa_reg_mu);
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *h = sa_slots[i];
        if (!h) {
            continue;
        }
        pthread_mutex_lock(&h->mu);
        if (!h->terminated && h->perm_waiting && !h->perm_decided && h->pending_ask_expires_ms > 0) {
            if (earliest == 0 || h->pending_ask_expires_ms < earliest) {
                earliest = h->pending_ask_expires_ms;
            }
        }
        pthread_mutex_unlock(&h->mu);
    }
    pthread_mutex_unlock(&sa_reg_mu);
    return earliest;
}

static void sa_wake_all_for_interrupt(void) {
    pthread_mutex_lock(&sa_reg_mu);
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *h = sa_slots[i];
        if (!h) {
            continue;
        }
        pthread_mutex_lock(&h->mu);
        h->perm_wake_gen++;
        pthread_cond_broadcast(&h->perm_cond);
        pthread_cond_broadcast(&h->turn_cond);
        sa_pipe_signal(h->turn_pipe[1]);
        pthread_mutex_unlock(&h->mu);
    }
    pthread_mutex_unlock(&sa_reg_mu);
}

static void sa_scan_and_dispatch(void) {
    sa_live *live_snap[SA_LIVE_MAX];
    size_t n = 0;

    pthread_mutex_lock(&sa_reg_mu);
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *h = sa_slots[i];
        int gone = 1;
        if (!h) {
            continue;
        }
        pthread_mutex_lock(&h->mu);
        gone = h->terminated;
        pthread_mutex_unlock(&h->mu);
        if (!gone) {
            sa_retain_locked(h);
            live_snap[n++] = h;
        }
    }
    pthread_mutex_unlock(&sa_reg_mu);

    for (size_t i = 0; i < n; i++) {
        sa_live *h = live_snap[i];
        pic_store s;
        sqlite3_stmt *q = NULL;
        char ask_id[PIC_ASK_ID_LEN + 1] = "";
        int perm_waiting = 0;

        pthread_mutex_lock(&h->mu);
        perm_waiting = h->perm_waiting && !h->perm_decided;
        if (perm_waiting && h->pending_ask_id[0]) {
            (void)snprintf(ask_id, sizeof ask_id, "%s", h->pending_ask_id);
        }
        pthread_mutex_unlock(&h->mu);

        if (sa_open_db(h->db_path, &s, NULL, 0) != 0) {
            sa_release(h);
            continue;
        }

        /* 1. Drain ALL consumable FIFO cross-process control rows in exact seq order,
         * keeping overflowed queued steers unacked until prompt_q space opens, and pruning acked rows. */
        {
            typedef struct {
                long long seq;
                char action[24];
                char *msg;
                int interrupt;
            } sa_ctrl_item;
            long long cursor = 0;
            long long acked_up_to = 0;
            int queue_blocked = 0;
            for (;;) {
                sa_ctrl_item items[SA_QUEUE_MAX * 2];
                size_t nitems = 0;
                if (sqlite3_prepare_v2(
                        s.db,
                        "SELECT seq, action, message, interrupt FROM pic_subagent_ctrl"
                        " WHERE subagent_id = ?1 AND acked = 0 AND seq > ?2 ORDER BY seq ASC LIMIT 32",
                        -1, &q, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                    sqlite3_bind_int64(q, 2, cursor);
                    while (sqlite3_step(q) == SQLITE_ROW && nitems < sizeof items / sizeof items[0]) {
                        items[nitems].seq = sqlite3_column_int64(q, 0);
                        (void)snprintf(items[nitems].action, sizeof items[nitems].action, "%s",
                                       sqlite3_column_text(q, 1) ? (const char *)sqlite3_column_text(q, 1) : "");
                        items[nitems].msg = sqlite3_column_type(q, 2) != SQLITE_NULL
                                                ? strdup((const char *)sqlite3_column_text(q, 2))
                                                : NULL;
                        items[nitems].interrupt = sqlite3_column_int(q, 3);
                        nitems++;
                    }
                }
                sqlite3_finalize(q);
                q = NULL;
                if (nitems == 0) {
                    break;
                }
                cursor = items[nitems - 1].seq;
                for (size_t k = 0; k < nitems; k++) {
                    if (!queue_blocked) {
                        if (sa_apply_ctrl(h, items[k].action, items[k].msg, items[k].interrupt)) {
                            acked_up_to = items[k].seq;
                        } else {
                            queue_blocked = 1;
                        }
                    } else if (strcmp(items[k].action, "steer") != 0 || items[k].interrupt) {
                        /* A later cancel, terminate, or interrupting steer supersedes earlier
                         * overflowed queued steers in FIFO order. */
                        if (sa_apply_ctrl(h, items[k].action, items[k].msg, items[k].interrupt)) {
                            acked_up_to = items[k].seq;
                            queue_blocked = 0;
                        }
                    }
                    free(items[k].msg);
                }
                if (nitems < sizeof items / sizeof items[0]) {
                    break;
                }
            }
            if (acked_up_to > 0) {
                if (pic_begin(&s) == 0) {
                    if (sqlite3_prepare_v2(
                            s.db, "UPDATE pic_subagent_ctrl SET acked = 1 WHERE subagent_id = ?1 AND seq <= ?2", -1, &q,
                            NULL) == SQLITE_OK) {
                        sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                        sqlite3_bind_int64(q, 2, acked_up_to);
                        (void)sqlite3_step(q);
                    }
                    sqlite3_finalize(q);
                    q = NULL;
                    (void)sqlite3_exec(s.db, "DELETE FROM pic_subagent_ctrl WHERE acked = 1", NULL, NULL, NULL);
                    if (pic_commit(&s) != 0) {
                        pic_rollback(&s);
                    }
                }
            }
        }

        /* 2. Legacy single-row ctrl_seq fallback (for any direct SQL updates). */
        {
            long long cseq = 0;
            char action[24] = "";
            char *cmsg = NULL;
            int cint = 1;
            if (sqlite3_prepare_v2(
                    s.db,
                    "SELECT ctrl_seq, coalesce(ctrl_action, ''), ctrl_message, ctrl_interrupt FROM pic_subagent"
                    " WHERE id = ?1 AND ctrl_seq > ctrl_ack_seq",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                if (sqlite3_step(q) == SQLITE_ROW) {
                    cseq = sqlite3_column_int64(q, 0);
                    (void)snprintf(action, sizeof action, "%s", (const char *)sqlite3_column_text(q, 1));
                    if (sqlite3_column_type(q, 2) != SQLITE_NULL) {
                        cmsg = strdup((const char *)sqlite3_column_text(q, 2));
                    }
                    cint = sqlite3_column_int(q, 3);
                }
            }
            sqlite3_finalize(q);
            q = NULL;
            if (cseq > 0) {
                if (pic_begin(&s) == 0) {
                    if (sqlite3_prepare_v2(s.db, "UPDATE pic_subagent SET ctrl_ack_seq = ?2 WHERE id = ?1", -1, &q,
                                           NULL) == SQLITE_OK) {
                        sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                        sqlite3_bind_int64(q, 2, cseq);
                        (void)sqlite3_step(q);
                    }
                    sqlite3_finalize(q);
                    q = NULL;
                    if (pic_commit(&s) != 0) {
                        pic_rollback(&s);
                    }
                }
                sa_apply_ctrl(h, action, cmsg, cint);
                free(cmsg);
            }
        }

        /* 3. Wake live permission waiter if its durable pic_ask settled out-of-process. */
        if (perm_waiting && ask_id[0]) {
            char astate[24] = "";
            if (pic_ask_state(&s, ask_id, astate, sizeof astate, NULL) == 0 && strcmp(astate, "open") != 0) {
                pthread_mutex_lock(&h->mu);
                h->perm_wake_gen++;
                pthread_cond_broadcast(&h->perm_cond);
                pthread_mutex_unlock(&h->mu);
            }
        }

        pic_close(&s);
        sa_release(h);
    }
}

static void *sa_ctrl_listener(void *arg) {
    sa_db_watch watches[SA_LIVE_MAX];
    size_t nw = 0;
    (void)arg;

    for (;;) {
        const pic_platform *p = pic_platform_get();
        int stopping;
        int has_unwatched = 0;
        long long next_exp_ms = 0;
        int timeout_ms = -1;
        struct pollfd pfds[SA_LIVE_MAX + 1];
        nfds_t np = 0;
        int r;

        pthread_mutex_lock(&sa_reg_mu);
        stopping = sa_watcher_stop;
        pthread_mutex_unlock(&sa_reg_mu);
        if (stopping) {
            break;
        }

        sa_sync_watches(watches, &nw, p, &has_unwatched);
        /* Scan pending controls/asks BEFORE entering poll so no early event is missed. */
        sa_scan_and_dispatch();
        if (pic_interrupted) {
            sa_wake_all_for_interrupt();
        }
        next_exp_ms = sa_next_perm_expiry_ms();

        pfds[np++] = (struct pollfd){sa_ctrl_wake[0], POLLIN, 0};
        for (size_t i = 0; i < nw; i++) {
            if (watches[i].wfd >= 0) {
                pfds[np++] = (struct pollfd){watches[i].wfd, POLLIN, 0};
            }
        }

        /* Pure OS-event wait (timeout = -1) whenever all active journals are OS-watched.
         * If a pending permission ask has an explicit expiry deadline, wake at that exact deadline.
         * Fall back to a bounded 100 ms poll ONLY when p->watch is NULL or failed for an active journal. */
        if (has_unwatched) {
            timeout_ms = 100;
        } else if (next_exp_ms > 0) {
            long long rem = next_exp_ms - sa_now_ms();
            timeout_ms = rem <= 0 ? 0 : (rem > (long long)INT_MAX ? INT_MAX : (int)rem);
        }

        r = poll(pfds, np, timeout_ms);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (r > 0 && pfds[0].revents) {
            sa_pipe_drain(sa_ctrl_wake[0]);
            if (pic_interrupted) {
                sa_wake_all_for_interrupt();
            }
        }
        for (nfds_t k = 1; r > 0 && k < np; k++) {
            if (pfds[k].revents && p->watch_clear) {
                p->watch_clear(pfds[k].fd);
            }
        }
    }

    {
        const pic_platform *p = pic_platform_get();
        for (size_t i = 0; i < nw; i++) {
            if (watches[i].wfd >= 0) {
                if (p->watch_end) {
                    p->watch_end(watches[i].wfd);
                } else {
                    close(watches[i].wfd);
                }
            }
        }
    }
    pic_userdb_close();
    return NULL;
}

static void sa_free_live(sa_live *h) {
    if (!h) {
        return;
    }
    if (h->stop_pipe[0] >= 0) {
        close(h->stop_pipe[0]);
    }
    if (h->stop_pipe[1] >= 0) {
        close(h->stop_pipe[1]);
    }
    if (h->turn_pipe[0] >= 0) {
        close(h->turn_pipe[0]);
    }
    if (h->turn_pipe[1] >= 0) {
        close(h->turn_pipe[1]);
    }
    sa_q_clear_locked(h);
    sa_tx_free_locked(h);
    free(h->system_prompt);
    free(h->initial_task);
    free(h->out_buf);
    pthread_cond_destroy(&h->ready_cond);
    pthread_cond_destroy(&h->cmd_cond);
    pthread_cond_destroy(&h->turn_cond);
    pthread_cond_destroy(&h->perm_cond);
    pthread_cond_destroy(&h->cfg_cond);
    pthread_mutex_destroy(&h->mu);
    free(h);
}

static void sa_reap_terminated(void) {
    sa_live *dead[SA_LIVE_MAX];
    size_t ndead = 0;
    pthread_mutex_lock(&sa_reg_mu);
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *h = sa_slots[i];
        int gone;
        if (!h) {
            continue;
        }
        pthread_mutex_lock(&h->mu);
        gone = h->terminated;
        pthread_mutex_unlock(&h->mu);
        if (gone) {
            sa_slots[i] = NULL; /* transfer slot ref to dead[] */
            dead[ndead++] = h;
        }
    }
    pthread_mutex_unlock(&sa_reg_mu);
    for (size_t i = 0; i < ndead; i++) {
        sa_join_if_needed(dead[i]);
        sa_release(dead[i]);
    }
}

static void sa_start_watcher_locked(void) {
    if (!sa_atexit_registered) {
        sa_atexit_registered = 1;
        (void)atexit(pic_subagent_shutdown);
    }
    sa_wire_push_event();
    pic_ask_on_settle(sa_on_ask_settle, NULL);
    if (sa_ctrl_wake[0] < 0) {
        if (sa_make_pipe(sa_ctrl_wake) == 0) {
            pic_interrupt_watch(sa_ctrl_wake[1]);
        }
    }
    if (!sa_watcher_running && sa_ctrl_wake[0] >= 0) {
        sa_watcher_stop = 0;
        if (pthread_create(&sa_watcher_tid, NULL, sa_ctrl_listener, NULL) == 0) {
            sa_watcher_running = 1;
        }
    }
    sa_pipe_signal(sa_ctrl_wake[1]);
}

static sa_live *sa_find_live_locked(const char *id) {
    if (!id || !*id) {
        return NULL;
    }
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        if (sa_slots[i] && strcmp(sa_slots[i]->id, id) == 0) {
            return sa_slots[i];
        }
    }
    return NULL;
}

/* Pure event-driven wait for h->completed_turns >= target_turn (or terminated/interrupted).
 * On the main thread with an active JSON sink, multiplexes turn_pipe with pic_push_fd,
 * pic_side_fd, pic_watch_fd, and pic_interrupt_fd so live subagent_update events and RPC
 * commands continue flowing with ZERO polling and ZERO timedwait! */
static void sa_wait_for_turn(sa_live *h, int target_turn, int stop_on_perm) {
    if (!pic_events_is_main_thread()) {
        pthread_mutex_lock(&h->mu);
        while (h->completed_turns < target_turn && !h->terminated &&
               !(stop_on_perm && !h->cancel_for_steer && h->perm_waiting && strcmp(h->state, "requires_action") == 0)) {
            if (pic_interrupted) {
                h->cancel_requested = 1;
                sa_pipe_signal(h->stop_pipe[1]);
                h->perm_wake_gen++;
                pthread_cond_broadcast(&h->perm_cond);
                break;
            }
            pthread_cond_wait(&h->turn_cond, &h->mu);
        }
        pthread_mutex_unlock(&h->mu);
        return;
    }
    {
        int intr_fd = pic_interrupt_fd();
        for (;;) {
            int done = 0, intr = 0;
            pthread_mutex_lock(&h->mu);
            sa_pipe_drain(h->turn_pipe[0]);
            if (h->completed_turns >= target_turn || h->terminated ||
                (stop_on_perm && !h->cancel_for_steer && h->perm_waiting && strcmp(h->state, "requires_action") == 0)) {
                done = 1;
            } else if (pic_interrupted) {
                h->cancel_requested = 1;
                sa_pipe_signal(h->stop_pipe[1]);
                h->perm_wake_gen++;
                pthread_cond_broadcast(&h->perm_cond);
                intr = 1;
            }
            pthread_mutex_unlock(&h->mu);
            if (pic_push_ready && pic_push_fd >= 0) {
                pic_push_ready();
            }
            if (done || intr) {
                break;
            }
            {
                struct pollfd pfds[5] = {
                    {h->turn_pipe[0], POLLIN, 0},
                    {pic_push_ready ? pic_push_fd : -1, POLLIN, 0},
                    {pic_side_ready ? pic_side_fd : -1, POLLIN, 0},
                    {pic_watch_ready ? pic_watch_fd : -1, POLLIN, 0},
                    {intr_fd, POLLIN, 0},
                };
                int pr = poll(pfds, 5, -1);
                if (pr < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                if (pfds[1].revents && pic_push_ready) {
                    pic_push_ready();
                }
                if (pfds[2].revents && pic_side_ready) {
                    pic_side_ready();
                }
                if (pfds[3].revents && pic_watch_ready) {
                    pic_watch_ready();
                }
                if (pfds[4].revents && !pic_interrupted) {
                    pic_interrupt_drain_if_clear();
                }
            }
        }
    }
}

void pic_subagent_shutdown(void) {
    sa_live *to_join[SA_LIVE_MAX];
    size_t n = 0;
    pthread_t wtid;
    int stop_w = 0;

    pthread_mutex_lock(&sa_reg_mu);
    if (sa_watcher_running) {
        sa_watcher_stop = 1;
        wtid = sa_watcher_tid;
        sa_watcher_running = 0;
        stop_w = 1;
        sa_pipe_signal(sa_ctrl_wake[1]);
    }
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        sa_live *h = sa_slots[i];
        if (!h) {
            continue;
        }
        sa_slots[i] = NULL; /* transfer slot ref to to_join[] */
        pthread_mutex_lock(&h->mu);
        h->shutdown_requested = 1;
        sa_q_clear_locked(h);
        sa_pipe_signal(h->stop_pipe[1]);
        h->perm_wake_gen++;
        pthread_cond_broadcast(&h->perm_cond);
        pthread_cond_broadcast(&h->cmd_cond);
        pthread_cond_broadcast(&h->cfg_cond);
        pthread_mutex_unlock(&h->mu);
        to_join[n++] = h;
    }
    pthread_mutex_unlock(&sa_reg_mu);

    if (stop_w) {
        (void)pthread_join(wtid, NULL);
    }
    for (size_t i = 0; i < n; i++) {
        sa_join_if_needed(to_join[i]);
        sa_release(to_join[i]);
    }
    if (pic_events_is_main_thread() && pic_events_get_active()) {
        sa_push_ready_cb();
    } else {
        pic_subagent_event_drain(NULL);
    }
}

/* ---- public orchestration API -------------------------------------------------------------- */

int pic_subagent_spawn(const pic_sub_spawn_opts *opts, char *id_out, size_t id_cap, char *err, size_t errcap) {
    pic_sub_role role;
    int has_role = 0, is_portal = 0, has_task = 0;
    const pic_sub_driver *drv;
    char *def_harness = NULL, *global_sp = NULL, *sys_prompt = NULL;
    const char *harness, *model, *thinking, *ctx_mode, *perm_mode, *deliv_mode, *sp_mode, *proto;
    const char *kind, *transport;
    long max_turns;
    double max_spend, setting_spend;
    int depth, max_depth, max_conc;
    sa_live *h = NULL;
    size_t slot_idx = SA_LIVE_MAX;
    char id[PIC_SUBAGENT_ID_CAP] = "";
    long long started_ms;

    memset(&role, 0, sizeof role);
    if (err && errcap) {
        err[0] = '\0';
    }
    if (id_out && id_cap) {
        id_out[0] = '\0';
    }
    if (!opts || !opts->db_path || !*opts->db_path || !opts->workspace || !*opts->workspace) {
        sa_errf(err, errcap, "agent requires workspace and journal");
        return -1;
    }
    is_portal = opts->portal || (opts->deliver_mode && strcmp(opts->deliver_mode, "portal") == 0);
    has_task = opts->task && opts->task[0] != '\0';
    if (!has_task && !is_portal) {
        sa_errf(err, errcap, "agent requires task, workspace, and journal");
        return -1;
    }
    if (!sa_setting_enabled()) {
        sa_errf(err, errcap, "subagents are disabled (subagents.enabled is false)");
        return -1;
    }

    depth = sa_current_depth();
    max_depth = sa_setting_max_depth();
    if (depth >= max_depth) {
        if (depth == INT_MAX) {
            sa_errf(err, errcap, "invalid PIC_SUBAGENT_DEPTH (failing closed)");
        } else {
            sa_errf(err, errcap, "subagent depth limit reached (depth %d >= subagents.maxDepth %d)", depth, max_depth);
        }
        return -1;
    }

    if (opts->as_role && opts->as_role[0]) {
        int rr = pic_sub_role_load(opts->workspace, opts->as_role, &role, err, errcap);
        if (rr != 0) {
            pic_sub_role_free(&role);
            return -1;
        }
        has_role = 1;
    }

    def_harness = pic_settings_get("subagents.defaultHarness");
    harness = (opts->harness && opts->harness[0]) ? opts->harness
              : (role.harness && role.harness[0]) ? role.harness
              : (def_harness && def_harness[0])   ? def_harness
                                                  : "pic";
    proto = (opts->protocol && opts->protocol[0]) ? opts->protocol : "acp";
    model = (opts->model && opts->model[0]) ? opts->model : (role.model && role.model[0]) ? role.model : NULL;
    thinking = (opts->thinking && opts->thinking[0]) ? opts->thinking
               : (role.thinking && role.thinking[0]) ? role.thinking
                                                     : NULL;
    ctx_mode = (opts->context_mode && opts->context_mode[0]) ? opts->context_mode : "fresh";
    perm_mode = (opts->permission_mode && opts->permission_mode[0]) ? opts->permission_mode
                : (role.permission_mode && role.permission_mode[0]) ? role.permission_mode
                : is_portal                                         ? sa_portal_default_perm()
                                                                    : "read-only";
    deliv_mode = (opts->deliver_mode && opts->deliver_mode[0]) ? opts->deliver_mode
                 : is_portal                                   ? "portal"
                                                               : "follow_up";
    if (is_portal && strcmp(deliv_mode, "portal") != 0 && !opts->deliver_mode) {
        deliv_mode = "portal";
    }
    sp_mode = (opts->system_prompt_mode && opts->system_prompt_mode[0]) ? opts->system_prompt_mode : "append";
    max_turns = opts->max_turns > 0 ? opts->max_turns : role.max_turns;
    max_spend = opts->max_spend > 0.0 ? opts->max_spend : role.max_spend;

    if (!sa_valid_context(ctx_mode)) {
        sa_errf(err, errcap, "invalid context mode '%s' (expected fresh or fork)", ctx_mode);
        goto fail;
    }
    if (!sa_valid_perm_mode(perm_mode)) {
        sa_errf(err, errcap, "invalid permissionMode '%s' (expected read-only, ask-parent, ask-user, or allow)",
                perm_mode);
        goto fail;
    }
    if (!sa_valid_deliver_mode(deliv_mode)) {
        sa_errf(err, errcap, "invalid mode '%s' (expected wait, follow_up, steer, or portal)", deliv_mode);
        goto fail;
    }
    if (!sa_valid_sysprompt_mode(sp_mode)) {
        sa_errf(err, errcap, "invalid systemPromptMode '%s' (expected append or override)", sp_mode);
        goto fail;
    }
    if (strcmp(perm_mode, "ask-parent") == 0 && strcmp(deliv_mode, "wait") == 0) {
        sa_errf(err, errcap,
                "permissionMode 'ask-parent' cannot be used with mode 'wait' (use mode 'steer' or 'follow_up' so "
                "this conversation can respond via agent_permission)");
        goto fail;
    }
    if (!(drv = pic_sub_driver_find(proto))) {
        sa_errf(err, errcap, "unknown subagent protocol driver '%s'", proto);
        goto fail;
    }
    if (drv == &sa_default_acp_driver && !pic_acp_harness_exists(harness)) {
        sa_errf(err, errcap, "no harness is saved as %s (pic harnesses list)", harness);
        goto fail;
    }

    kind = sa_kind_for(harness);
    transport = drv->transport ? drv->transport(harness) : "stdio";

    /* Spend cap pre-check (using top-level subagent costs only). */
    setting_spend = sa_setting_max_spend();
    {
        double eff_cap = setting_spend;
        if (max_spend > 0.0 && (eff_cap <= 0.0 || max_spend < eff_cap)) {
            eff_cap = max_spend;
        }
        if (eff_cap > 0.0 && opts->parent_session && opts->parent_session[0]) {
            double spent = sa_tree_spend(opts->db_path, opts->parent_session);
            if (spent >= eff_cap) {
                sa_errf(err, errcap, "subagent spend cap reached ($%.4f >= $%.4f)", spent, eff_cap);
                goto fail;
            }
        }
    }

    /* Concurrency pre-check (also enforced atomically when reserving slot below). */
    max_conc = sa_setting_max_concurrent();
    sa_reap_terminated();
    {
        char slug_prefix[32], slug_part[36];
        int slug_attempt = 0;
        sa_slug_parts(harness, ctx_mode, opts->name, opts->title, has_role ? opts->as_role : NULL, opts->task,
                      slug_prefix, slug_part);
        sa_gen_slug_id(opts->db_path, slug_prefix, slug_part, id, sizeof id);

        /* Fire SubagentStart hook before opening harness or inserting row. */
        {
            pic_hooks *hk = pic_hooks_load(opts->workspace, NULL, NULL);
            if (hk && pic_hooks_has(hk, "SubagentStart")) {
                pic_store hs;
                if (sa_open_db_ex(opts->db_path, &hs, 1, err, errcap) != 0) {
                    pic_hooks_free(hk);
                    goto fail;
                }
                hs.hooks = hk;
                sqlite3_str *ex = sqlite3_str_new(NULL);
                sqlite3_str_appendall(ex, "{\"session_id\":");
                pic_rpc_quote(ex, opts->parent_session ? opts->parent_session : "");
                sqlite3_str_appendall(ex, ",\"subagent_id\":");
                pic_rpc_quote(ex, id);
                sqlite3_str_appendall(ex, ",\"kind\":");
                pic_rpc_quote(ex, kind);
                sqlite3_str_appendall(ex, ",\"harness\":");
                pic_rpc_quote(ex, harness);
                sqlite3_str_appendall(ex, ",\"task\":");
                pic_rpc_quote(ex, has_task ? opts->task : "");
                sqlite3_str_appendall(ex, ",\"context\":");
                pic_rpc_quote(ex, ctx_mode);
                sqlite3_str_appendall(ex, ",\"permissionMode\":");
                pic_rpc_quote(ex, perm_mode);
                if (has_role) {
                    sqlite3_str_appendall(ex, ",\"role\":");
                    pic_rpc_quote(ex, opts->as_role);
                }
                sqlite3_str_appendall(ex, "}");
                char *extra = sqlite3_str_finish(ex);
                int hrc = pic_hooks_subagent_start(&hs, opts->parent_session ? opts->parent_session : "", harness,
                                                   has_role ? opts->as_role : NULL, extra);
                sqlite3_free(extra);
                hs.hooks = NULL;
                if (hrc != 0) {
                    sa_errf(err, errcap, "%s", hs.err[0] ? hs.err : "blocked by a SubagentStart hook");
                    pic_close(&hs);
                    pic_hooks_free(hk);
                    goto fail;
                }
                pic_close(&hs);
            }
            pic_hooks_free(hk);
        }

        global_sp = sa_setting_system_prompt();
        sys_prompt = pic_sub_compose_prompt_ex(is_portal ? 0 : sa_setting_terse(), global_sp, role.system_prompt,
                                               opts->system_prompt, sp_mode);
        free(global_sp);
        global_sp = NULL;

        h = calloc(1, sizeof *h);
        if (!h) {
            sa_errf(err, errcap, "out of memory");
            goto fail;
        }
        h->stop_pipe[0] = h->stop_pipe[1] = -1;
        h->turn_pipe[0] = h->turn_pipe[1] = -1;
        if (sa_make_pipe(h->stop_pipe) != 0 || sa_make_pipe(h->turn_pipe) != 0) {
            sa_errf(err, errcap, "cannot create control pipe: %s", strerror(errno));
            if (h->stop_pipe[0] >= 0) {
                close(h->stop_pipe[0]);
            }
            if (h->stop_pipe[1] >= 0) {
                close(h->stop_pipe[1]);
            }
            if (h->turn_pipe[0] >= 0) {
                close(h->turn_pipe[0]);
            }
            if (h->turn_pipe[1] >= 0) {
                close(h->turn_pipe[1]);
            }
            free(h);
            h = NULL;
            goto fail;
        }
        pthread_mutex_init(&h->mu, NULL);
        pthread_cond_init(&h->ready_cond, NULL);
        pthread_cond_init(&h->cmd_cond, NULL);
        pthread_cond_init(&h->turn_cond, NULL);
        pthread_cond_init(&h->perm_cond, NULL);
        pthread_cond_init(&h->cfg_cond, NULL);

        started_ms = sa_now_ms();
        h->used = 1;
        h->refs = 1; /* caller ref */
        (void)snprintf(h->parent_session, sizeof h->parent_session, "%s",
                       opts->parent_session ? opts->parent_session : "");
        h->parent_effect = opts->parent_effect;
        (void)snprintf(h->db_path, sizeof h->db_path, "%s", opts->db_path);
        (void)snprintf(h->workspace, sizeof h->workspace, "%s", opts->workspace);
        (void)snprintf(h->harness, sizeof h->harness, "%s", harness);
        (void)snprintf(h->kind, sizeof h->kind, "%s", kind);
        (void)snprintf(h->transport, sizeof h->transport, "%s", transport);
        (void)snprintf(h->protocol, sizeof h->protocol, "%s", proto);
        if (has_role) {
            (void)snprintf(h->role_name, sizeof h->role_name, "%s", opts->as_role);
        }
        if (model) {
            (void)snprintf(h->model, sizeof h->model, "%s", model);
        }
        if (thinking) {
            (void)snprintf(h->thinking, sizeof h->thinking, "%s", thinking);
        }
        (void)snprintf(h->context_mode, sizeof h->context_mode, "%s", ctx_mode);
        (void)snprintf(h->permission_mode, sizeof h->permission_mode, "%s", perm_mode);
        (void)snprintf(h->deliver_mode, sizeof h->deliver_mode, "%s", deliv_mode);
        (void)snprintf(h->system_prompt_mode, sizeof h->system_prompt_mode, "%s", sp_mode);
        h->is_portal = is_portal ? 1 : 0;
        if (opts->title && opts->title[0]) {
            pic_acp_sanitize(opts->title, h->title, sizeof h->title, sizeof h->title - 1);
        } else if (has_task) {
            pic_acp_sanitize(opts->task, h->title, sizeof h->title, 80);
        } else if (opts->name && opts->name[0]) {
            pic_acp_sanitize(opts->name, h->title, sizeof h->title, sizeof h->title - 1);
        } else {
            (void)snprintf(h->title, sizeof h->title, "Portal (%s)", harness);
        }
        (void)snprintf(h->state, sizeof h->state, "%s", has_task ? "running" : "idle");
        h->started_ms = started_ms;
        h->updated_ms = started_ms;
        h->max_turns = max_turns;
        h->max_spend = max_spend;
        h->timeout_ms = opts->timeout_ms;
        h->depth = depth;
        h->drv = drv;
        h->system_prompt = sys_prompt;
        sys_prompt = NULL;
        if (has_task) {
            h->initial_task = strdup(opts->task);
            if (!h->initial_task) {
                sa_errf(err, errcap, "out of memory");
                sa_free_live(h);
                h = NULL;
                goto fail;
            }
        }

        /* Atomically check maxConcurrent (including live idle portals!), reserve slot, and claim
         * an unused live slug ID under sa_reg_mu before inserting into SQLite. */
        pthread_mutex_lock(&sa_reg_mu);
        {
            int active = 0;
            size_t idle_evict = SA_LIVE_MAX;
            slot_idx = SA_LIVE_MAX;
            for (size_t i = 0; i < SA_LIVE_MAX; i++) {
                if (!sa_slots[i]) {
                    if (slot_idx == SA_LIVE_MAX) {
                        slot_idx = i;
                    }
                    continue;
                }
                pthread_mutex_lock(&sa_slots[i]->mu);
                int running = !sa_slots[i]->terminated &&
                              (strcmp(sa_slots[i]->state, "running") == 0 ||
                               strcmp(sa_slots[i]->state, "requires_action") == 0 ||
                               (sa_slots[i]->is_portal && strcmp(sa_slots[i]->state, "idle") == 0));
                int is_done = !sa_slots[i]->terminated && strcmp(sa_slots[i]->state, "done") == 0;
                pthread_mutex_unlock(&sa_slots[i]->mu);
                if (running &&
                    (!opts->parent_session || strcmp(sa_slots[i]->parent_session, opts->parent_session) == 0)) {
                    active++;
                }
                if (is_done && idle_evict == SA_LIVE_MAX) {
                    idle_evict = i;
                }
            }
            if (active >= max_conc) {
                pthread_mutex_unlock(&sa_reg_mu);
                sa_errf(err, errcap, "too many concurrent subagents (%d >= subagents.maxConcurrent %d)", active,
                        max_conc);
                sa_free_live(h);
                h = NULL;
                goto fail;
            }
            if (slot_idx == SA_LIVE_MAX && idle_evict < SA_LIVE_MAX) {
                /* Gracefully shut down one completed idle handle to make room without overwriting its done state. */
                sa_live *old = sa_slots[idle_evict];
                sa_slots[idle_evict] = NULL; /* transfer slot ref to old */
                pthread_mutex_lock(&old->mu);
                old->shutdown_requested = 1;
                sa_pipe_signal(old->stop_pipe[1]);
                pthread_cond_broadcast(&old->cmd_cond);
                pthread_cond_broadcast(&old->cfg_cond);
                pthread_mutex_unlock(&old->mu);
                pthread_mutex_unlock(&sa_reg_mu);
                sa_join_if_needed(old);
                sa_release(old);
                pthread_mutex_lock(&sa_reg_mu);
                slot_idx = SA_LIVE_MAX;
                for (size_t i = 0; i < SA_LIVE_MAX; i++) {
                    if (!sa_slots[i]) {
                        slot_idx = i;
                        break;
                    }
                }
            }
            if (slot_idx == SA_LIVE_MAX) {
                pthread_mutex_unlock(&sa_reg_mu);
                sa_errf(err, errcap, "subagent handle table full");
                sa_free_live(h);
                h = NULL;
                goto fail;
            }
            for (; slug_attempt < 110; slug_attempt++) {
                char cand[PIC_SUBAGENT_ID_CAP];
                sa_slug_candidate(slug_prefix, slug_part, slug_attempt, cand, sizeof cand);
                if (sa_find_live_locked(cand) == NULL) {
                    (void)snprintf(id, sizeof id, "%s", cand);
                    (void)snprintf(h->id, sizeof h->id, "%s", cand);
                    break;
                }
            }
            if (!h->id[0]) {
                sa_slug_candidate(slug_prefix, slug_part, 110, id, sizeof id);
                (void)snprintf(h->id, sizeof h->id, "%s", id);
            }
            sa_slots[slot_idx] = h;
            sa_retain_locked(h); /* slot ref */
        }
        pthread_mutex_unlock(&sa_reg_mu);

        /* Atomically persist initial pic_subagent row inside BEGIN IMMEDIATE, retrying with the
         * next dedup suffix on SQLITE_CONSTRAINT_PRIMARYKEY so concurrent spawns never collide! */
        {
            pic_store s;
            int ok = 0;
            if (sa_open_db_ex(h->db_path, &s, 1, err, errcap) != 0) {
                pthread_mutex_lock(&sa_reg_mu);
                if (sa_slots[slot_idx] == h) {
                    sa_slots[slot_idx] = NULL;
                    h->refs--;
                }
                pthread_mutex_unlock(&sa_reg_mu);
                sa_release(h);
                h = NULL;
                goto fail;
            }
            if (h->harness[0] && strcmp(h->harness, "pic") != 0) {
                (void)pic_acp_harness_quota_get(h->harness, h->quota_json, sizeof h->quota_json);
            }
            for (int tries = 0; tries < 115; tries++) {
                sqlite3_stmt *q = NULL;
                int step_rc = SQLITE_ERROR;
                if (pic_begin(&s) != 0) {
                    sa_errf(err, errcap, "cannot record subagent: %s", s.err[0] ? s.err : sqlite3_errmsg(s.db));
                    break;
                }
                if (sqlite3_prepare_v2(
                        s.db,
                        "INSERT INTO pic_subagent(id, parent_session, parent_effect, harness, protocol, title, task,"
                        " role_name, model, context_mode, permission_mode, deliver_mode, state, output_text,"
                        " descendants_json, created_ms, updated_ms, kind, transport, started_ms, transcript_json,"
                        " quota_json)"
                        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,'','[]',?14,?14,?15,?16,?14,'[]',?17)",
                        -1, &q, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 2, h->parent_session, -1, SQLITE_STATIC);
                    sqlite3_bind_int64(q, 3, h->parent_effect);
                    sqlite3_bind_text(q, 4, h->harness, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 5, h->protocol, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 6, h->title, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 7, has_task ? opts->task : "", -1, SQLITE_STATIC);
                    if (h->role_name[0]) {
                        sqlite3_bind_text(q, 8, h->role_name, -1, SQLITE_STATIC);
                    } else {
                        sqlite3_bind_null(q, 8);
                    }
                    if (h->model[0]) {
                        sqlite3_bind_text(q, 9, h->model, -1, SQLITE_STATIC);
                    } else {
                        sqlite3_bind_null(q, 9);
                    }
                    sqlite3_bind_text(q, 10, h->context_mode, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 11, h->permission_mode, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 12, h->deliver_mode, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 13, has_task ? "running" : "idle", -1, SQLITE_STATIC);
                    sqlite3_bind_int64(q, 14, started_ms);
                    sqlite3_bind_text(q, 15, h->kind, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 16, h->transport, -1, SQLITE_STATIC);
                    sqlite3_bind_text(q, 17, h->quota_json[0] == '[' ? h->quota_json : "[]", -1, SQLITE_STATIC);
                    step_rc = sqlite3_step(q);
                }
                sqlite3_finalize(q);
                if (step_rc == SQLITE_DONE && pic_commit(&s) == 0) {
                    ok = 1;
                    break;
                }
                {
                    int pc = sqlite3_errcode(s.db) & 0xff;
                    char emsg[PIC_ERR_CAP];
                    (void)snprintf(emsg, sizeof emsg, "%s", sqlite3_errmsg(s.db));
                    pic_rollback(&s);
                    if (pc == SQLITE_CONSTRAINT && tries + 1 < 115) {
                        slug_attempt++;
                        pthread_mutex_lock(&sa_reg_mu);
                        for (; slug_attempt < 115; slug_attempt++) {
                            char cand[PIC_SUBAGENT_ID_CAP];
                            sa_slug_candidate(slug_prefix, slug_part, slug_attempt, cand, sizeof cand);
                            if (sa_find_live_locked(cand) == NULL) {
                                pthread_mutex_lock(&h->mu);
                                (void)snprintf(h->id, sizeof h->id, "%s", cand);
                                pthread_mutex_unlock(&h->mu);
                                (void)snprintf(id, sizeof id, "%s", cand);
                                break;
                            }
                        }
                        pthread_mutex_unlock(&sa_reg_mu);
                        continue;
                    }
                    sa_errf(err, errcap, "cannot record subagent: %s", emsg);
                    break;
                }
            }
            pic_close(&s);
            if (!ok) {
                pthread_mutex_lock(&sa_reg_mu);
                if (sa_slots[slot_idx] == h) {
                    sa_slots[slot_idx] = NULL;
                    h->refs--;
                }
                pthread_mutex_unlock(&sa_reg_mu);
                sa_release(h);
                h = NULL;
                goto fail;
            }
        }
    }

    pthread_mutex_lock(&sa_reg_mu);
    sa_start_watcher_locked();
    if (pthread_create(&h->thread, NULL, sa_worker, h) != 0) {
        if (sa_slots[slot_idx] == h) {
            sa_slots[slot_idx] = NULL;
            h->refs--;
        }
        pthread_mutex_lock(&h->mu);
        h->terminated = 1;
        h->cfg_pending = 0;
        h->cfg_done = 1;
        pthread_cond_broadcast(&h->cfg_cond);
        pthread_mutex_unlock(&h->mu);
        pthread_mutex_unlock(&sa_reg_mu);
        sa_errf(err, errcap, "cannot start subagent worker thread");
        sa_release(h);
        h = NULL;
        goto fail;
    }
    h->thread_started = 1;
    pthread_mutex_unlock(&sa_reg_mu);
    sa_ev_emit_for(h, has_task ? "running" : "idle");

    /* Wait for driver open + session/new handshake so connection errors surface immediately. */
    pthread_mutex_lock(&h->mu);
    while (!h->ready) {
        pthread_cond_wait(&h->ready_cond, &h->mu);
    }
    if (!h->ready_ok) {
        char rerr[PIC_ERR_CAP];
        int removed = 0;
        (void)snprintf(rerr, sizeof rerr, "%s", h->ready_err);
        pthread_mutex_unlock(&h->mu);
        sa_db_update_live(h, "failed", rerr, 1);
        pthread_mutex_lock(&sa_reg_mu);
        for (size_t i = 0; i < SA_LIVE_MAX; i++) {
            if (sa_slots[i] == h) {
                sa_slots[i] = NULL;
                removed = 1;
                break;
            }
        }
        pthread_mutex_unlock(&sa_reg_mu);
        sa_join_if_needed(h);
        if (removed) {
            sa_release(h); /* release slot ref */
        }
        sa_release(h); /* release caller ref */
        sa_errf(err, errcap, "%s", rerr);
        goto fail;
    }
    pthread_mutex_unlock(&h->mu);

    if (id_out && id_cap) {
        (void)snprintf(id_out, id_cap, "%s", id);
    }

    /* For mode "wait", block event-driven until first turn completes or pic_interrupted fires. */
    if (has_task && strcmp(deliv_mode, "wait") == 0) {
        sa_wait_for_turn(h, 1, 0);
    }

    sa_release(h); /* release caller ref */
    free(def_harness);
    pic_sub_role_free(&role);
    return 0;

fail:
    free(def_harness);
    free(global_sp);
    free(sys_prompt);
    pic_sub_role_free(&role);
    return -1;
}

typedef struct {
    int is_live;
    char thinking[64];
    char available_models[1024];
    char available_efforts[256];
} sa_live_meta;

static int sa_is_live_id(const char *id) {
    int live = 0;
    if (!id || !*id) {
        return 0;
    }
    pthread_mutex_lock(&sa_reg_mu);
    sa_live *h = sa_find_live_locked(id);
    if (h) {
        pthread_mutex_lock(&h->mu);
        live = !h->terminated;
        pthread_mutex_unlock(&h->mu);
    }
    pthread_mutex_unlock(&sa_reg_mu);
    return live;
}

static void sa_append_row_json(sqlite3_str *t, sqlite3_stmt *q, int include_full, size_t offset, size_t limit,
                               const sa_live_meta *meta) {
    const char *id = (const char *)sqlite3_column_text(q, 0);
    const char *psess = (const char *)sqlite3_column_text(q, 1);
    const char *harness = (const char *)sqlite3_column_text(q, 2);
    const char *proto = (const char *)sqlite3_column_text(q, 3);
    const char *aname = (const char *)sqlite3_column_text(q, 4);
    const char *title = (const char *)sqlite3_column_text(q, 5);
    const char *task = (const char *)sqlite3_column_text(q, 6);
    const char *role = (const char *)sqlite3_column_text(q, 7);
    const char *model = (const char *)sqlite3_column_text(q, 8);
    const char *ctxm = (const char *)sqlite3_column_text(q, 9);
    const char *permm = (const char *)sqlite3_column_text(q, 10);
    const char *deliv = (const char *)sqlite3_column_text(q, 11);
    const char *state = (const char *)sqlite3_column_text(q, 12);
    const char *csid = (const char *)sqlite3_column_text(q, 13);
    const char *out_txt = (const char *)sqlite3_column_text(q, 14);
    int out_trunc = sqlite3_column_int(q, 15);
    const char *tools = (const char *)sqlite3_column_text(q, 16);
    const char *desc = (const char *)sqlite3_column_text(q, 17);
    const char *pperm = (const char *)sqlite3_column_text(q, 18);
    const char *pask = (const char *)sqlite3_column_text(q, 19);
    const char *emsg = (const char *)sqlite3_column_text(q, 20);
    int turns = sqlite3_column_int(q, 21);
    long long in_tok = sqlite3_column_int64(q, 22);
    long long out_tok = sqlite3_column_int64(q, 23);
    double cost = sqlite3_column_double(q, 24);
    int has_cost = sqlite3_column_int(q, 25);
    long long created = sqlite3_column_int64(q, 26);
    long long updated = sqlite3_column_int64(q, 27);
    long long finished = sqlite3_column_type(q, 28) == SQLITE_NULL ? 0 : sqlite3_column_int64(q, 28);
    long long out_bytes_col = sqlite3_column_int64(q, 29);
    const char *kind_col = (const char *)sqlite3_column_text(q, 30);
    const char *transport_col = (const char *)sqlite3_column_text(q, 31);
    const char *active_tool = (const char *)sqlite3_column_text(q, 32);
    int tool_count = sqlite3_column_int(q, 33);
    long long started_ms = sqlite3_column_int64(q, 34);
    long long ctx_used = sqlite3_column_int64(q, 35);
    long long ctx_size = sqlite3_column_int64(q, 36);
    const char *tx_json = (const char *)sqlite3_column_text(q, 37);
    const char *quota_json = (const char *)sqlite3_column_text(q, 38);
    const char *eff_kind = (kind_col && *kind_col) ? kind_col : sa_kind_for(harness);
    const char *eff_transport = (transport_col && *transport_col) ? transport_col : "stdio";
    long long eff_started = started_ms > 0 ? started_ms : created;
    size_t total = out_bytes_col > 0 ? (size_t)out_bytes_col : (out_txt ? strlen(out_txt) : 0);

    sqlite3_str_appendall(t, "{\"id\":");
    pic_rpc_quote(t, id ? id : "");
    sqlite3_str_appendall(t, ",\"parentSession\":");
    pic_rpc_quote(t, psess ? psess : "");
    sqlite3_str_appendall(t, ",\"kind\":");
    pic_rpc_quote(t, eff_kind);
    sqlite3_str_appendall(t, ",\"harness\":");
    pic_rpc_quote(t, harness ? harness : "");
    sqlite3_str_appendall(t, ",\"transport\":");
    pic_rpc_quote(t, eff_transport);
    sqlite3_str_appendall(t, ",\"protocol\":");
    pic_rpc_quote(t, proto ? proto : "acp");
    sqlite3_str_appendall(t, ",\"agentName\":");
    if (aname && *aname) {
        pic_rpc_quote(t, aname);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"title\":");
    pic_rpc_quote(t, title ? title : "");
    sqlite3_str_appendall(t, ",\"task\":");
    pic_rpc_quote(t, task ? task : "");
    sqlite3_str_appendall(t, ",\"roleName\":");
    if (role && *role) {
        pic_rpc_quote(t, role);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"model\":");
    if (model && *model) {
        pic_rpc_quote(t, model);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    if (include_full) {
        sqlite3_str_appendall(t, ",\"thinking\":");
        if (meta && meta->thinking[0]) {
            pic_rpc_quote(t, meta->thinking);
        } else {
            sqlite3_str_appendall(t, "null");
        }
        sqlite3_str_appendall(t, ",\"availableModels\":");
        pic_rpc_quote(t, meta ? meta->available_models : "");
        sqlite3_str_appendall(t, ",\"availableEfforts\":");
        pic_rpc_quote(t, meta ? meta->available_efforts : "");
    }
    sqlite3_str_appendall(t, ",\"contextMode\":");
    pic_rpc_quote(t, ctxm ? ctxm : "fresh");
    sqlite3_str_appendall(t, ",\"permissionMode\":");
    pic_rpc_quote(t, permm ? permm : "read-only");
    sqlite3_str_appendall(t, ",\"deliverMode\":");
    pic_rpc_quote(t, deliv ? deliv : "wait");
    sqlite3_str_appendall(t, ",\"state\":");
    pic_rpc_quote(t, state ? state : "");
    {
        int live = meta ? meta->is_live : sa_is_live_id(id);
        int resumable = !live && csid && *csid && state &&
                        strcmp(state, "running") != 0 && strcmp(state, "requires_action") != 0;
        sqlite3_str_appendf(t, ",\"live\":%s,\"resumable\":%s", live ? "true" : "false",
                            resumable ? "true" : "false");
    }
    sqlite3_str_appendall(t, ",\"childSessionId\":");
    if (csid && *csid) {
        pic_rpc_quote(t, csid);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    {
        char prev[240] = "";
        if (out_txt && *out_txt) {
            pic_acp_sanitize(out_txt, prev, sizeof prev, 200);
        }
        sqlite3_str_appendall(t, ",\"outputPreview\":");
        pic_rpc_quote(t, prev);
    }
    sqlite3_str_appendf(t, ",\"outputLen\":%llu,\"outputTruncated\":%s", (unsigned long long)total,
                        out_trunc ? "true" : "false");
    if (include_full) {
        size_t full_len = out_txt ? strlen(out_txt) : 0;
        size_t lim = limit > 0 ? limit : PIC_SUBAGENT_INLINE_CAP;
        size_t off = offset < full_len ? offset : full_len;
        size_t take = full_len - off;
        int has_more = 0;
        if (take > lim) {
            take = pic_utf8_clip(out_txt + off, lim);
            has_more = 1;
        }
        char *slice = malloc(take + 1);
        if (slice) {
            if (take > 0) {
                memcpy(slice, out_txt + off, take);
            }
            slice[take] = '\0';
        }
        sqlite3_str_appendall(t, ",\"output\":");
        pic_rpc_quote(t, slice ? slice : "");
        free(slice);
        sqlite3_str_appendf(t, ",\"offset\":%llu,\"limit\":%llu,\"totalBytes\":%llu,\"hasMore\":%s",
                            (unsigned long long)off, (unsigned long long)lim, (unsigned long long)full_len,
                            has_more ? "true" : "false");
    }
    sqlite3_str_appendall(t, ",\"toolSummary\":");
    pic_rpc_quote(t, tools ? tools : "");
    sqlite3_str_appendall(t, ",\"activeTool\":");
    if (active_tool && *active_tool) {
        pic_rpc_quote(t, active_tool);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendf(t, ",\"toolCount\":%d", tool_count);
    sqlite3_str_appendf(t, ",\"descendants\":%s", (desc && *desc == '[') ? desc : "[]");
    sqlite3_str_appendf(t, ",\"transcript\":%s", (tx_json && *tx_json == '[') ? tx_json : "[]");
    sqlite3_str_appendf(t, ",\"quotaWindows\":%s", (quota_json && *quota_json == '[') ? quota_json : "[]");
    sqlite3_str_appendf(t, ",\"pendingPermission\":%s", (pperm && *pperm == '{') ? pperm : "null");
    sqlite3_str_appendall(t, ",\"pendingAskId\":");
    if (pask && *pask) {
        pic_rpc_quote(t, pask);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"error\":");
    if (emsg && *emsg) {
        pic_rpc_quote(t, emsg);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendf(t,
                        ",\"turns\":%d,\"inputTokens\":%lld,\"outputTokens\":%lld,"
                        "\"contextUsed\":%lld,\"contextSize\":%lld,\"costUsd\":%.6f,\"hasCost\":%s,"
                        "\"startedMs\":%lld,\"createdMs\":%lld,\"updatedMs\":%lld",
                        turns, in_tok, out_tok, ctx_used, ctx_size, cost, has_cost ? "true" : "false", eff_started,
                        created, updated);
    if (finished > 0) {
        sqlite3_str_appendf(t, ",\"finishedMs\":%lld}", finished);
    } else {
        sqlite3_str_appendall(t, ",\"finishedMs\":null}");
    }
}

#define SA_SELECT_LIST_COLS                                                                                            \
    "SELECT id, parent_session, harness, protocol, agent_name, title, task, role_name, model, context_mode,"           \
    " permission_mode, deliver_mode, state, child_session_id, substr(coalesce(output_text,''), 1, 512),"               \
    " output_truncated, tool_summary, descendants_json, pending_perm_json, pending_ask_id, error, turns,"              \
    " input_tokens, output_tokens, cost_usd, has_cost, created_ms, updated_ms, finished_ms,"                           \
    " coalesce(length(CAST(output_text AS BLOB)), 0), kind, transport, active_tool, tool_count, started_ms,"           \
    " context_used, context_size, coalesce(transcript_json, '[]'), coalesce(quota_json, '[]') FROM pic_subagent"

#define SA_SELECT_LIST_COLS_LEGACY                                                                                     \
    "SELECT id, parent_session, harness, protocol, agent_name, title, task, role_name, model, context_mode,"           \
    " permission_mode, deliver_mode, state, child_session_id, substr(coalesce(output_text,''), 1, 512),"               \
    " output_truncated, tool_summary, descendants_json, pending_perm_json, pending_ask_id, error, turns,"              \
    " input_tokens, output_tokens, cost_usd, has_cost, created_ms, updated_ms, finished_ms,"                           \
    " coalesce(length(CAST(output_text AS BLOB)), 0), '', 'stdio', NULL, 0, 0, 0, 0, '[]', '[]' FROM pic_subagent"

#define SA_SELECT_FULL_COLS                                                                                            \
    "SELECT id, parent_session, harness, protocol, agent_name, title, task, role_name, model, context_mode,"           \
    " permission_mode, deliver_mode, state, child_session_id, output_text, output_truncated, tool_summary,"           \
    " descendants_json, pending_perm_json, pending_ask_id, error, turns, input_tokens, output_tokens, cost_usd,"       \
    " has_cost, created_ms, updated_ms, finished_ms, coalesce(length(CAST(output_text AS BLOB)), 0),"                  \
    " kind, transport, active_tool, tool_count, started_ms, context_used, context_size,"                               \
    " coalesce(transcript_json, '[]'), coalesce(quota_json, '[]') FROM pic_subagent"

#define SA_SELECT_FULL_COLS_LEGACY                                                                                     \
    "SELECT id, parent_session, harness, protocol, agent_name, title, task, role_name, model, context_mode,"           \
    " permission_mode, deliver_mode, state, child_session_id, output_text, output_truncated, tool_summary,"           \
    " descendants_json, pending_perm_json, pending_ask_id, error, turns, input_tokens, output_tokens, cost_usd,"       \
    " has_cost, created_ms, updated_ms, finished_ms, coalesce(length(CAST(output_text AS BLOB)), 0),"                  \
    " '', 'stdio', NULL, 0, 0, 0, 0, '[]', '[]' FROM pic_subagent"

char *pic_subagent_list_json(const char *db_path, const char *session, int all, char *err, size_t errcap) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    sqlite3_str *t;
    char *res, *out;
    int first = 1, tbl = 0, has_new = 0;
    const char *sql;
    if (!db_path || !*db_path || access(db_path, R_OK) != 0) {
        return strdup("[]");
    }
    if (sa_open_db_ro(db_path, &s, &tbl, &has_new, err, errcap) != 0) {
        return NULL;
    }
    if (!tbl) {
        pic_close(&s);
        return strdup("[]");
    }
    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "[");
    if (all || !session || !*session) {
        sql = has_new ? SA_SELECT_LIST_COLS " ORDER BY created_ms DESC, rowid DESC LIMIT 200"
                      : SA_SELECT_LIST_COLS_LEGACY " ORDER BY created_ms DESC, rowid DESC LIMIT 200";
        if (sqlite3_prepare_v2(s.db, sql, -1, &q, NULL) == SQLITE_OK) {
            while (sqlite3_step(q) == SQLITE_ROW) {
                if (!first) {
                    sqlite3_str_appendall(t, ",");
                }
                first = 0;
                sa_append_row_json(t, q, 0, 0, 0, NULL);
            }
        }
    } else {
        sql = has_new ? SA_SELECT_LIST_COLS " WHERE parent_session = ?1 ORDER BY created_ms DESC, rowid DESC LIMIT 200"
                      : SA_SELECT_LIST_COLS_LEGACY
                            " WHERE parent_session = ?1 ORDER BY created_ms DESC, rowid DESC LIMIT 200";
        if (sqlite3_prepare_v2(s.db, sql, -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, session, -1, SQLITE_STATIC);
            while (sqlite3_step(q) == SQLITE_ROW) {
                if (!first) {
                    sqlite3_str_appendall(t, ",");
                }
                first = 0;
                sa_append_row_json(t, q, 0, 0, 0, NULL);
            }
        }
    }
    sqlite3_finalize(q);
    pic_close(&s);
    sqlite3_str_appendall(t, "]");
    res = sqlite3_str_finish(t);
    out = res ? strdup(res) : NULL;
    sqlite3_free(res);
    return out;
}

char *pic_subagent_inspect_json(const char *db_path, const char *id, size_t offset, size_t limit, char *err,
                                size_t errcap) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    sqlite3_str *t;
    char *res, *out = NULL;
    char resolved[PIC_SUBAGENT_ID_CAP] = "";
    int tbl = 0, has_new = 0;
    const char *sql;
    if (!id || !*id) {
        sa_errf(err, errcap, "missing subagent id");
        return NULL;
    }
    if (sa_resolve_id(db_path, id, NULL, resolved, sizeof resolved, err, errcap) != 0) {
        return NULL;
    }
    if (sa_open_db_ro(db_path, &s, &tbl, &has_new, err, errcap) != 0) {
        return NULL;
    }
    if (!tbl) {
        pic_close(&s);
        sa_errf(err, errcap, "no subagent with id %s", id);
        return NULL;
    }
    t = sqlite3_str_new(NULL);
    {
        sa_live_meta meta;
        sa_live *h;
        memset(&meta, 0, sizeof meta);
        pthread_mutex_lock(&sa_reg_mu);
        h = sa_find_live_locked(resolved);
        if (h) {
            pthread_mutex_lock(&h->mu);
            meta.is_live = !h->terminated;
            (void)snprintf(meta.thinking, sizeof meta.thinking, "%s", h->thinking);
            (void)snprintf(meta.available_models, sizeof meta.available_models, "%s", h->available_models);
            (void)snprintf(meta.available_efforts, sizeof meta.available_efforts, "%s", h->available_efforts);
            pthread_mutex_unlock(&h->mu);
        }
        pthread_mutex_unlock(&sa_reg_mu);
        sql = has_new ? SA_SELECT_FULL_COLS " WHERE id = ?1" : SA_SELECT_FULL_COLS_LEGACY " WHERE id = ?1";
        if (sqlite3_prepare_v2(s.db, sql, -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, resolved, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                sa_append_row_json(t, q, 1, offset, limit, &meta);
                res = sqlite3_str_finish(t);
                out = res ? strdup(res) : NULL;
                sqlite3_free(res);
                t = NULL;
            }
        }
    }
    sqlite3_finalize(q);
    pic_close(&s);
    if (t) {
        sqlite3_free(sqlite3_str_finish(t));
    }
    if (!out) {
        sa_errf(err, errcap, "no subagent with id %s", id);
    }
    return out;
}

static int sa_wait_ready(sa_live *h, char *err, size_t errcap) {
    int ok;
    pthread_mutex_lock(&h->mu);
    while (!h->ready && !h->terminated) {
        pthread_cond_wait(&h->ready_cond, &h->mu);
    }
    ok = h->ready && h->ready_ok;
    if (!ok) {
        sa_errf(err, errcap, "%s", h->ready_err[0] ? h->ready_err : "subagent failed to start");
    }
    pthread_mutex_unlock(&h->mu);
    return ok ? 0 : -1;
}

int pic_subagent_resume(const char *db_path, const char *workspace, const char *id, char *canon_out, size_t canon_cap,
                        char *err, size_t errcap) {
    char resolved[PIC_SUBAGENT_ID_CAP] = "";
    pic_store s;
    sqlite3_stmt *q = NULL;
    int tbl = 0, has_new = 0, max_conc;
    const char *sql;
    const pic_sub_driver *drv = NULL;
    sa_live *h = NULL;
    size_t slot_idx = SA_LIVE_MAX;

    if (err && errcap) {
        err[0] = '\0';
    }
    if (canon_out && canon_cap) {
        canon_out[0] = '\0';
    }
    if (!db_path || !*db_path || !workspace || !*workspace || !id || !*id) {
        sa_errf(err, errcap, "resume requires workspace, journal, and subagent id");
        return -1;
    }
    if (!sa_setting_enabled()) {
        sa_errf(err, errcap, "subagents are disabled (subagents.enabled is false)");
        return -1;
    }
    if (sa_resolve_id(db_path, id, NULL, resolved, sizeof resolved, err, errcap) != 0) {
        return -1;
    }
    if (canon_out && canon_cap) {
        (void)snprintf(canon_out, canon_cap, "%s", resolved);
    }

    /* Idempotent if already live (waiting for any in-flight handshake); reap terminated slots first. */
    sa_reap_terminated();
    pthread_mutex_lock(&sa_reg_mu);
    {
        sa_live *existing = sa_find_live_locked(resolved);
        if (existing) {
            pthread_mutex_lock(&existing->mu);
            int alive = !existing->terminated;
            pthread_mutex_unlock(&existing->mu);
            if (alive) {
                int wrc;
                sa_retain_locked(existing);
                pthread_mutex_unlock(&sa_reg_mu);
                wrc = sa_wait_ready(existing, err, errcap);
                sa_release(existing);
                return wrc;
            }
            for (size_t i = 0; i < SA_LIVE_MAX; i++) {
                if (sa_slots[i] == existing) {
                    sa_slots[i] = NULL;
                    break;
                }
            }
            pthread_mutex_unlock(&sa_reg_mu);
            sa_join_if_needed(existing);
            sa_release(existing);
        } else {
            pthread_mutex_unlock(&sa_reg_mu);
        }
    }

    if (sa_open_db_ro(db_path, &s, &tbl, &has_new, err, errcap) != 0) {
        return -1;
    }
    if (!tbl) {
        pic_close(&s);
        sa_errf(err, errcap, "no subagent with id %s", resolved);
        return -1;
    }

    h = calloc(1, sizeof *h);
    if (!h) {
        pic_close(&s);
        sa_errf(err, errcap, "out of memory");
        return -1;
    }
    h->stop_pipe[0] = h->stop_pipe[1] = -1;
    h->turn_pipe[0] = h->turn_pipe[1] = -1;
    if (sa_make_pipe(h->stop_pipe) != 0 || sa_make_pipe(h->turn_pipe) != 0) {
        sa_errf(err, errcap, "cannot create control pipe: %s", strerror(errno));
        if (h->stop_pipe[0] >= 0) {
            close(h->stop_pipe[0]);
        }
        if (h->stop_pipe[1] >= 0) {
            close(h->stop_pipe[1]);
        }
        if (h->turn_pipe[0] >= 0) {
            close(h->turn_pipe[0]);
        }
        if (h->turn_pipe[1] >= 0) {
            close(h->turn_pipe[1]);
        }
        free(h);
        pic_close(&s);
        return -1;
    }
    pthread_mutex_init(&h->mu, NULL);
    pthread_cond_init(&h->ready_cond, NULL);
    pthread_cond_init(&h->cmd_cond, NULL);
    pthread_cond_init(&h->turn_cond, NULL);
    pthread_cond_init(&h->perm_cond, NULL);
    pthread_cond_init(&h->cfg_cond, NULL);

    sql = has_new ? SA_SELECT_FULL_COLS " WHERE id = ?1" : SA_SELECT_FULL_COLS_LEGACY " WHERE id = ?1";
    if (sqlite3_prepare_v2(s.db, sql, -1, &q, NULL) != SQLITE_OK) {
        sa_errf(err, errcap, "cannot load subagent %s: %s", resolved, sqlite3_errmsg(s.db));
        pic_close(&s);
        sa_free_live(h);
        return -1;
    }
    sqlite3_bind_text(q, 1, resolved, -1, SQLITE_STATIC);
    if (sqlite3_step(q) != SQLITE_ROW) {
        sqlite3_finalize(q);
        pic_close(&s);
        sa_free_live(h);
        sa_errf(err, errcap, "no subagent with id %s", resolved);
        return -1;
    }
    {
        const char *psess = (const char *)sqlite3_column_text(q, 1);
        const char *harness = (const char *)sqlite3_column_text(q, 2);
        const char *proto = (const char *)sqlite3_column_text(q, 3);
        const char *aname = (const char *)sqlite3_column_text(q, 4);
        const char *title = (const char *)sqlite3_column_text(q, 5);
        const char *role = (const char *)sqlite3_column_text(q, 7);
        const char *model = (const char *)sqlite3_column_text(q, 8);
        const char *ctxm = (const char *)sqlite3_column_text(q, 9);
        const char *permm = (const char *)sqlite3_column_text(q, 10);
        const char *deliv = (const char *)sqlite3_column_text(q, 11);
        const char *csid = (const char *)sqlite3_column_text(q, 13);
        const char *out_txt = (const char *)sqlite3_column_text(q, 14);
        int out_trunc = sqlite3_column_int(q, 15);
        const char *tools = (const char *)sqlite3_column_text(q, 16);
        int turns = sqlite3_column_int(q, 21);
        long long in_tok = sqlite3_column_int64(q, 22);
        long long out_tok = sqlite3_column_int64(q, 23);
        double cost = sqlite3_column_double(q, 24);
        int has_cost = sqlite3_column_int(q, 25);
        long long created = sqlite3_column_int64(q, 26);
        const char *kind_col = (const char *)sqlite3_column_text(q, 30);
        const char *transport_col = (const char *)sqlite3_column_text(q, 31);
        int tool_count = sqlite3_column_int(q, 33);
        long long started_ms = sqlite3_column_int64(q, 34);
        long long ctx_used = sqlite3_column_int64(q, 35);
        long long ctx_size = sqlite3_column_int64(q, 36);
        const char *tx_json = (const char *)sqlite3_column_text(q, 37);
        const char *quota_json = (const char *)sqlite3_column_text(q, 38);

        if (!csid || !*csid) {
            sqlite3_finalize(q);
            pic_close(&s);
            sa_free_live(h);
            sa_errf(err, errcap, "subagent %s has no saved session to resume", resolved);
            return -1;
        }
        drv = pic_sub_driver_find(proto && *proto ? proto : "acp");
        if (!drv || !drv->session_load) {
            sqlite3_finalize(q);
            pic_close(&s);
            sa_free_live(h);
            sa_errf(err, errcap, "harness '%s' does not support resuming sessions", harness ? harness : "");
            return -1;
        }

        h->used = 1;
        h->refs = 1;
        h->is_portal = 1;
        h->resume_existing = 1;
        (void)snprintf(h->id, sizeof h->id, "%s", resolved);
        (void)snprintf(h->parent_session, sizeof h->parent_session, "%s", psess ? psess : "");
        (void)snprintf(h->db_path, sizeof h->db_path, "%s", db_path);
        (void)snprintf(h->workspace, sizeof h->workspace, "%s", workspace);
        (void)snprintf(h->harness, sizeof h->harness, "%s", harness ? harness : "pic");
        (void)snprintf(h->protocol, sizeof h->protocol, "%s", proto && *proto ? proto : "acp");
        (void)snprintf(h->kind, sizeof h->kind, "%s", kind_col && *kind_col ? kind_col : sa_kind_for(h->harness));
        (void)snprintf(h->transport, sizeof h->transport, "%s",
                       transport_col && *transport_col ? transport_col : "stdio");
        (void)snprintf(h->agent_name, sizeof h->agent_name, "%s", aname ? aname : "");
        (void)snprintf(h->title, sizeof h->title, "%s", title ? title : "");
        (void)snprintf(h->role_name, sizeof h->role_name, "%s", role ? role : "");
        (void)snprintf(h->model, sizeof h->model, "%s", model ? model : "");
        (void)snprintf(h->context_mode, sizeof h->context_mode, "%s", ctxm && *ctxm ? ctxm : "fresh");
        (void)snprintf(h->permission_mode, sizeof h->permission_mode, "%s", permm && *permm ? permm : "allow");
        (void)snprintf(h->deliver_mode, sizeof h->deliver_mode, "%s", deliv && *deliv ? deliv : "portal");
        (void)snprintf(h->system_prompt_mode, sizeof h->system_prompt_mode, "append");
        (void)snprintf(h->child_session_id, sizeof h->child_session_id, "%s", csid);
        (void)snprintf(h->state, sizeof h->state, "idle");
        if (tools && *tools) {
            (void)snprintf(h->tool_summary, sizeof h->tool_summary, "%s", tools);
        }
        if (quota_json && quota_json[0] == '[') {
            (void)snprintf(h->quota_json, sizeof h->quota_json, "%s", quota_json);
        } else if (h->harness[0] && strcmp(h->harness, "pic") != 0) {
            (void)pic_acp_harness_quota_get(h->harness, h->quota_json, sizeof h->quota_json);
        }
        h->total_turns = turns > 0 ? turns : 0;
        h->completed_turns = turns > 0 ? turns : 0;
        h->input_tokens = in_tok > 0 ? in_tok : 0;
        h->output_tokens = out_tok > 0 ? out_tok : 0;
        h->cost_usd = cost;
        h->has_cost = has_cost ? 1 : 0;
        h->tool_count = tool_count > 0 ? tool_count : 0;
        h->started_ms = started_ms > 0 ? started_ms : (created > 0 ? created : sa_now_ms());
        h->updated_ms = sa_now_ms();
        h->context_used = ctx_used > 0 ? ctx_used : 0;
        h->context_size = ctx_size > 0 ? ctx_size : 0;
        h->out_truncated = out_trunc ? 1 : 0;
        h->depth = sa_current_depth();
        h->drv = drv;
        if (out_txt && *out_txt) {
            size_t olen = strlen(out_txt);
            h->out_buf = malloc(olen + 1);
            if (h->out_buf) {
                memcpy(h->out_buf, out_txt, olen + 1);
                h->out_len = olen;
                h->out_cap = olen + 1;
            }
        }
        sa_tx_hydrate_locked(h, s.db, tx_json);
    }
    sqlite3_finalize(q);
    pic_close(&s);

    max_conc = sa_setting_max_concurrent();
    sa_reap_terminated();
    pthread_mutex_lock(&sa_reg_mu);
    for (;;) {
        /* Re-check race: another caller may have resumed this ID while we read SQLite or evicted a slot. */
        sa_live *race = sa_find_live_locked(resolved);
        if (race) {
            pthread_mutex_lock(&race->mu);
            int alive = !race->terminated;
            pthread_mutex_unlock(&race->mu);
            if (alive) {
                int wrc;
                sa_retain_locked(race);
                pthread_mutex_unlock(&sa_reg_mu);
                sa_free_live(h);
                wrc = sa_wait_ready(race, err, errcap);
                sa_release(race);
                return wrc;
            }
            for (size_t i = 0; i < SA_LIVE_MAX; i++) {
                if (sa_slots[i] == race) {
                    sa_slots[i] = NULL;
                    break;
                }
            }
            pthread_mutex_unlock(&sa_reg_mu);
            sa_join_if_needed(race);
            sa_release(race);
            pthread_mutex_lock(&sa_reg_mu);
            continue;
        }
        int active = 0;
        size_t idle_evict = SA_LIVE_MAX;
        slot_idx = SA_LIVE_MAX;
        for (size_t i = 0; i < SA_LIVE_MAX; i++) {
            if (!sa_slots[i]) {
                if (slot_idx == SA_LIVE_MAX) {
                    slot_idx = i;
                }
                continue;
            }
            pthread_mutex_lock(&sa_slots[i]->mu);
            int running = !sa_slots[i]->terminated &&
                          (strcmp(sa_slots[i]->state, "running") == 0 ||
                           strcmp(sa_slots[i]->state, "requires_action") == 0 ||
                           (sa_slots[i]->is_portal && strcmp(sa_slots[i]->state, "idle") == 0));
            int is_done = !sa_slots[i]->terminated && strcmp(sa_slots[i]->state, "done") == 0;
            pthread_mutex_unlock(&sa_slots[i]->mu);
            if (running &&
                (!h->parent_session[0] || strcmp(sa_slots[i]->parent_session, h->parent_session) == 0)) {
                active++;
            }
            if (is_done && idle_evict == SA_LIVE_MAX) {
                idle_evict = i;
            }
        }
        if (active >= max_conc) {
            pthread_mutex_unlock(&sa_reg_mu);
            sa_errf(err, errcap, "too many concurrent subagents (%d >= subagents.maxConcurrent %d)", active, max_conc);
            sa_free_live(h);
            return -1;
        }
        if (slot_idx == SA_LIVE_MAX && idle_evict < SA_LIVE_MAX) {
            sa_live *old = sa_slots[idle_evict];
            sa_slots[idle_evict] = NULL;
            pthread_mutex_lock(&old->mu);
            old->shutdown_requested = 1;
            sa_pipe_signal(old->stop_pipe[1]);
            pthread_cond_broadcast(&old->cmd_cond);
            pthread_cond_broadcast(&old->cfg_cond);
            pthread_mutex_unlock(&old->mu);
            pthread_mutex_unlock(&sa_reg_mu);
            sa_join_if_needed(old);
            sa_release(old);
            pthread_mutex_lock(&sa_reg_mu);
            continue;
        }
        if (slot_idx == SA_LIVE_MAX) {
            pthread_mutex_unlock(&sa_reg_mu);
            sa_errf(err, errcap, "subagent handle table full");
            sa_free_live(h);
            return -1;
        }
        break;
    }
    {
        sa_slots[slot_idx] = h;
        sa_retain_locked(h); /* slot ref */
        sa_start_watcher_locked();
        if (pthread_create(&h->thread, NULL, sa_worker, h) != 0) {
            if (sa_slots[slot_idx] == h) {
                sa_slots[slot_idx] = NULL;
                h->refs--;
            }
            pthread_mutex_lock(&h->mu);
            h->terminated = 1;
            pthread_mutex_unlock(&h->mu);
            pthread_mutex_unlock(&sa_reg_mu);
            sa_release(h);
            sa_errf(err, errcap, "cannot start subagent worker thread");
            return -1;
        }
        h->thread_started = 1;
    }
    pthread_mutex_unlock(&sa_reg_mu);

    pthread_mutex_lock(&h->mu);
    while (!h->ready) {
        pthread_cond_wait(&h->ready_cond, &h->mu);
    }
    if (!h->ready_ok) {
        char rerr[PIC_ERR_CAP];
        int removed = 0;
        (void)snprintf(rerr, sizeof rerr, "%s", h->ready_err);
        pthread_mutex_unlock(&h->mu);
        pthread_mutex_lock(&sa_reg_mu);
        for (size_t i = 0; i < SA_LIVE_MAX; i++) {
            if (sa_slots[i] == h) {
                sa_slots[i] = NULL;
                removed = 1;
                break;
            }
        }
        pthread_mutex_unlock(&sa_reg_mu);
        sa_join_if_needed(h);
        if (removed) {
            sa_release(h);
        }
        sa_release(h);
        sa_errf(err, errcap, "%s", rerr);
        return -1;
    }
    pthread_mutex_unlock(&h->mu);
    sa_ev_emit_for(h, "idle");
    sa_release(h);
    return 0;
}

static int sa_steer_ex(const char *db_path, const char *id, const char *message, const pic_acp_image *images,
                       size_t nimages, int interrupt, int wait, int stop_on_perm, char *state_out, size_t state_cap,
                       char *canon_out, size_t canon_cap, char *err, size_t errcap) {
    sa_live *h;
    int target_turn = 0;
    char resolved[PIC_SUBAGENT_ID_CAP] = "";
    const char *msg_use = (message && *message) ? message : (nimages > 0 ? "[image]" : NULL);
    if (!id || !*id || !msg_use) {
        sa_errf(err, errcap, "steer requires subagent id and message");
        return -1;
    }
    message = msg_use;
    if (nimages > PIC_REQUEST_IMAGES) {
        sa_errf(err, errcap, "at most %d images go with a message", PIC_REQUEST_IMAGES);
        return -1;
    }
    if (sa_resolve_id(db_path, id, NULL, resolved, sizeof resolved, err, errcap) != 0) {
        return -1;
    }
    if (canon_out && canon_cap) {
        (void)snprintf(canon_out, canon_cap, "%s", resolved);
    }
    id = resolved;

    pthread_mutex_lock(&sa_reg_mu);
    h = sa_find_live_locked(id);
    if (h) {
        sa_retain_locked(h);
        pthread_mutex_lock(&h->mu);
        if (h->terminated) {
            pthread_mutex_unlock(&h->mu);
            pthread_mutex_unlock(&sa_reg_mu);
            sa_release(h);
            sa_errf(err, errcap, "subagent %s has terminated", id);
            return -1;
        }
        if (h->max_turns > 0 && h->total_turns >= h->max_turns) {
            pthread_mutex_unlock(&h->mu);
            pthread_mutex_unlock(&sa_reg_mu);
            sa_release(h);
            sa_errf(err, errcap, "subagent %s reached maxTurns (%ld)", id, h->max_turns);
            return -1;
        }
        if (interrupt) {
            if (sa_q_push_interrupt_ex_locked(h, message, images, nimages) != 0) {
                pthread_mutex_unlock(&h->mu);
                pthread_mutex_unlock(&sa_reg_mu);
                sa_release(h);
                sa_errf(err, errcap, "out of memory");
                return -1;
            }
            h->ctrl_backlog = 0;
            if (h->busy && !h->turn_finishing) {
                target_turn = h->completed_turns + 1;
                h->cancel_for_steer = 1;
                sa_pipe_signal(h->stop_pipe[1]);
                h->perm_wake_gen++;
                pthread_cond_broadcast(&h->perm_cond);
            } else if (h->busy && h->turn_finishing) {
                /* Turn N already returned from drv->prompt and will increment completed_turns,
                 * then this interrupting message will run as Turn N+1. */
                target_turn = h->completed_turns + 2;
            } else {
                target_turn = h->completed_turns + 1;
            }
        } else {
            if (h->prompt_q_count >= SA_QUEUE_MAX) {
                pthread_mutex_unlock(&h->mu);
                pthread_mutex_unlock(&sa_reg_mu);
                sa_release(h);
                sa_errf(err, errcap, "subagent %s message queue is full (%d messages waiting)", id, SA_QUEUE_MAX);
                return -1;
            }
            if (sa_q_push_back_ex_locked(h, message, images, nimages) != 0) {
                pthread_mutex_unlock(&h->mu);
                pthread_mutex_unlock(&sa_reg_mu);
                sa_release(h);
                sa_errf(err, errcap, "out of memory");
                return -1;
            }
            /* Non-interrupting queue: wait for current turn (unless cancelling for steer) + all queued turns. */
            target_turn = h->completed_turns + (h->busy && !h->cancel_for_steer ? 1 : 0) + (int)h->prompt_q_count;
        }
        if (sa_is_generic_portal_title_locked(h)) {
            char snippet[160];
            sa_make_title_snippet(message, snippet, sizeof snippet, 80);
            if (snippet[0]) {
                (void)snprintf(h->title, sizeof h->title, "%s", snippet);
            }
        }
        pthread_cond_broadcast(&h->cmd_cond);
        if (state_out && state_cap) {
            (void)snprintf(state_out, state_cap, "running");
        }
        pthread_mutex_unlock(&h->mu);
        pthread_mutex_unlock(&sa_reg_mu);

        if (wait) {
            sa_wait_for_turn(h, target_turn, stop_on_perm);
            if (state_out && state_cap) {
                pthread_mutex_lock(&h->mu);
                (void)snprintf(state_out, state_cap, "%s", h->state);
                pthread_mutex_unlock(&h->mu);
            }
        }
        sa_release(h);
        return 0;
    }
    pthread_mutex_unlock(&sa_reg_mu);

    if (wait) {
        sa_errf(err, errcap, "cannot wait on a subagent owned by another process; omit wait and inspect its state");
        return -1;
    }

    /* Cross-process steer/queue via pic_subagent_ctrl + OS-watched bell (e.g. CLI or TUI). */
    {
        pic_store s;
        sqlite3_stmt *q = NULL;
        char st[24] = "";
        long long now = sa_now_ms();
        int ok = 0;
        if (nimages > 0) {
            sa_errf(err, errcap, "subagent %s is not live in this process; images cannot be sent over cross-process control",
                    id);
            return -1;
        }
        if (sa_open_db(db_path, &s, err, errcap) != 0) {
            return -1;
        }
        if (sqlite3_prepare_v2(s.db, "SELECT state FROM pic_subagent WHERE id = ?1", -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                (void)snprintf(st, sizeof st, "%s", (const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        q = NULL;
        if (!st[0]) {
            pic_close(&s);
            sa_errf(err, errcap, "no subagent with id %s", id);
            return -1;
        }
        if (strcmp(st, "stopped") == 0 || strcmp(st, "failed") == 0) {
            pic_close(&s);
            sa_errf(err, errcap, "subagent %s is %s and cannot be steered", id, st);
            return -1;
        }
        if (pic_begin(&s) == 0) {
            int rejected = 0;
            if (!interrupt) {
                long queued = 0;
                if (sqlite3_prepare_v2(
                        s.db,
                        "SELECT count(*) FROM pic_subagent_ctrl"
                        " WHERE subagent_id = ?1 AND acked = 0 AND action = 'steer' AND interrupt = 0",
                        -1, &q, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                    if (sqlite3_step(q) == SQLITE_ROW) {
                        queued = (long)sqlite3_column_int64(q, 0);
                    }
                }
                sqlite3_finalize(q);
                q = NULL;
                if (queued >= SA_QUEUE_MAX) {
                    sa_errf(err, errcap, "subagent %s message queue is full (%d messages waiting)", id, SA_QUEUE_MAX);
                    rejected = 1;
                }
            }
            if (!rejected &&
                sqlite3_prepare_v2(
                    s.db,
                    "INSERT INTO pic_subagent_ctrl(subagent_id, action, message, interrupt, created_ms, acked)"
                    " VALUES(?1, 'steer', ?2, ?3, ?4, 0)",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 2, message, -1, SQLITE_STATIC);
                sqlite3_bind_int(q, 3, interrupt ? 1 : 0);
                sqlite3_bind_int64(q, 4, now);
                ok = sqlite3_step(q) == SQLITE_DONE;
            }
            sqlite3_finalize(q);
            q = NULL;
            if (ok &&
                sqlite3_prepare_v2(
                    s.db,
                    "UPDATE pic_subagent SET updated_ms = ?2,"
                    " title = CASE WHEN deliver_mode = 'portal' AND (coalesce(title, '') = '' OR substr(title, 1, 8) = 'Portal (')"
                    "              AND NULLIF(?3, '') IS NOT NULL THEN ?3 ELSE title END"
                    " WHERE id = ?1",
                    -1, &q, NULL) == SQLITE_OK) {
                char snippet[160];
                sa_make_title_snippet(message, snippet, sizeof snippet, 80);
                sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                sqlite3_bind_int64(q, 2, now);
                sqlite3_bind_text(q, 3, snippet, -1, SQLITE_STATIC);
                (void)sqlite3_step(q);
            }
            sqlite3_finalize(q);
            q = NULL;
            if (ok && pic_commit(&s) == 0) {
                ok = 1;
            } else {
                if (!rejected) {
                    sa_errf(err, errcap, "cannot queue steer: %s", sqlite3_errmsg(s.db));
                }
                pic_rollback(&s);
                ok = 0;
            }
        }
        pic_close(&s);
        if (ok) {
            sa_ctrl_bell_ring(db_path);
            if (state_out && state_cap) {
                (void)snprintf(state_out, state_cap, "%s", st);
            }
        }
        return ok ? 0 : -1;
    }
}

int pic_subagent_steer_images(const char *db_path, const char *id, const char *message, const pic_acp_image *images,
                              size_t nimages, int interrupt, int wait, char *state_out, size_t state_cap, char *err,
                              size_t errcap) {
    return sa_steer_ex(db_path, id, message, images, nimages, interrupt, wait, 0, state_out, state_cap, NULL, 0, err,
                       errcap);
}

int pic_subagent_steer(const char *db_path, const char *id, const char *message, int interrupt, int wait,
                       char *state_out, size_t state_cap, char *err, size_t errcap) {
    return sa_steer_ex(db_path, id, message, NULL, 0, interrupt, wait, 0, state_out, state_cap, NULL, 0, err, errcap);
}

static int sa_stop_ex(const char *db_path, const char *id, const char *action, char *state_out, size_t state_cap,
                      char *canon_out, size_t canon_cap, char *err, size_t errcap) {
    const char *act = (action && *action) ? action : "terminate";
    sa_live *h;
    int is_cancel;
    char resolved[PIC_SUBAGENT_ID_CAP] = "";
    if (!id || !*id) {
        sa_errf(err, errcap, "stop requires subagent id");
        return -1;
    }
    if (strcmp(act, "cancel") != 0 && strcmp(act, "terminate") != 0) {
        sa_errf(err, errcap, "invalid stop action '%s' (expected cancel or terminate)", act);
        return -1;
    }
    if (sa_resolve_id(db_path, id, NULL, resolved, sizeof resolved, err, errcap) != 0) {
        return -1;
    }
    if (canon_out && canon_cap) {
        (void)snprintf(canon_out, canon_cap, "%s", resolved);
    }
    id = resolved;
    is_cancel = strcmp(act, "cancel") == 0;

    pthread_mutex_lock(&sa_reg_mu);
    h = sa_find_live_locked(id);
    if (h) {
        if (is_cancel) {
            sa_retain_locked(h);
            pthread_mutex_lock(&h->mu);
            if (h->terminated) {
                if (state_out && state_cap) {
                    (void)snprintf(state_out, state_cap, "%s", h->state);
                }
                pthread_mutex_unlock(&h->mu);
                pthread_mutex_unlock(&sa_reg_mu);
                sa_release(h);
                return 0;
            }
            h->cancel_requested = 1;
            sa_q_clear_locked(h);
            sa_pipe_signal(h->stop_pipe[1]);
            h->perm_wake_gen++;
            pthread_cond_broadcast(&h->perm_cond);
            pthread_mutex_unlock(&h->mu);
            pthread_mutex_unlock(&sa_reg_mu);

            /* Pure event-driven wait for cancellation to settle to idle (ZERO timedwait). */
            pthread_mutex_lock(&h->mu);
            while (h->busy && !h->terminated && !pic_interrupted) {
                pthread_cond_wait(&h->turn_cond, &h->mu);
            }
            if (!h->terminated && !h->busy) {
                (void)snprintf(h->state, sizeof h->state, "idle");
            }
            if (state_out && state_cap) {
                (void)snprintf(state_out, state_cap, "%s", h->state);
            }
            pthread_mutex_unlock(&h->mu);
            sa_db_update_live(h, NULL, NULL, 0);
            sa_release(h);
            return 0;
        }
        /* Terminate: signal worker, remove from live registry (transferring slot ref), join, and release cleanly. */
        for (size_t i = 0; i < SA_LIVE_MAX; i++) {
            if (sa_slots[i] == h) {
                sa_slots[i] = NULL;
                break;
            }
        }
        pthread_mutex_lock(&h->mu);
        h->terminate_requested = 1;
        sa_q_clear_locked(h);
        sa_pipe_signal(h->stop_pipe[1]);
        h->perm_wake_gen++;
        pthread_cond_broadcast(&h->perm_cond);
        pthread_cond_broadcast(&h->cmd_cond);
        pthread_cond_broadcast(&h->cfg_cond);
        pthread_mutex_unlock(&h->mu);
        pthread_mutex_unlock(&sa_reg_mu);

        sa_join_if_needed(h);
        if (state_out && state_cap) {
            pthread_mutex_lock(&h->mu);
            (void)snprintf(state_out, state_cap, "%s", h->state);
            pthread_mutex_unlock(&h->mu);
        }
        sa_release(h);
        return 0;
    }
    pthread_mutex_unlock(&sa_reg_mu);

    /* Cross-process stop via pic_subagent_ctrl + state update + OS bell. */
    {
        pic_store s;
        sqlite3_stmt *q = NULL;
        char st[24] = "";
        long long now = sa_now_ms();
        int ok = 0;
        if (sa_open_db(db_path, &s, err, errcap) != 0) {
            return -1;
        }
        if (sqlite3_prepare_v2(s.db, "SELECT state FROM pic_subagent WHERE id = ?1", -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                (void)snprintf(st, sizeof st, "%s", (const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        q = NULL;
        if (!st[0]) {
            pic_close(&s);
            sa_errf(err, errcap, "no subagent with id %s", id);
            return -1;
        }
        if (pic_begin(&s) == 0) {
            const char *new_st = is_cancel ? "idle" : "stopped";
            if (sqlite3_prepare_v2(
                    s.db,
                    "INSERT INTO pic_subagent_ctrl(subagent_id, action, message, interrupt, created_ms, acked)"
                    " VALUES(?1, ?2, NULL, 1, ?3, 0)",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 2, act, -1, SQLITE_STATIC);
                sqlite3_bind_int64(q, 3, now);
                ok = sqlite3_step(q) == SQLITE_DONE;
            }
            sqlite3_finalize(q);
            q = NULL;
            if (ok &&
                sqlite3_prepare_v2(
                    s.db,
                    "UPDATE pic_subagent SET state = CASE WHEN state IN ('running','requires_action','idle') THEN ?2 ELSE state END,"
                    " updated_ms = ?3, finished_ms = CASE WHEN ?4 != 0 THEN ?3 ELSE finished_ms END WHERE id = ?1",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 2, new_st, -1, SQLITE_STATIC);
                sqlite3_bind_int64(q, 3, now);
                sqlite3_bind_int(q, 4, is_cancel ? 0 : 1);
                ok = sqlite3_step(q) == SQLITE_DONE;
            }
            sqlite3_finalize(q);
            q = NULL;
            if (ok && pic_commit(&s) == 0) {
                ok = 1;
            } else {
                sa_errf(err, errcap, "cannot stop subagent: %s", sqlite3_errmsg(s.db));
                pic_rollback(&s);
                ok = 0;
            }
        }
        pic_close(&s);
        if (ok) {
            sa_ctrl_bell_ring(db_path);
            if (state_out && state_cap) {
                (void)snprintf(state_out, state_cap, "%s",
                               (strcmp(st, "done") == 0 || strcmp(st, "failed") == 0) ? st
                               : is_cancel                                            ? "idle"
                                                                                      : "stopped");
            }
        }
        return ok ? 0 : -1;
    }
}

int pic_subagent_stop(const char *db_path, const char *id, const char *action, char *state_out, size_t state_cap,
                      char *err, size_t errcap) {
    return sa_stop_ex(db_path, id, action, state_out, state_cap, NULL, 0, err, errcap);
}

static int sa_permission_ex(const char *db_path, const char *id, const char *decision, const char *option_id,
                            const char *by, char *canon_out, size_t canon_cap, char *err, size_t errcap) {
    sa_live *h;
    const char *who = (by && *by) ? by : "rpc";
    char resolved[PIC_SUBAGENT_ID_CAP] = "";
    if (!id || !*id || !decision || !*decision) {
        sa_errf(err, errcap, "permission decision requires id and decision (allow, allow_always, or deny)");
        return -1;
    }
    if (strcmp(decision, "allow") != 0 && strcmp(decision, "allow_always") != 0 && strcmp(decision, "deny") != 0) {
        sa_errf(err, errcap, "invalid decision '%s' (expected allow, allow_always, or deny)", decision);
        return -1;
    }
    if (sa_resolve_id(db_path, id, NULL, resolved, sizeof resolved, err, errcap) != 0) {
        return -1;
    }
    if (canon_out && canon_cap) {
        (void)snprintf(canon_out, canon_cap, "%s", resolved);
    }
    id = resolved;

    /* Live handle in this process: settle pic_ask in SQLite FIRST (strict atomic first-writer-wins
     * with human /asks answers) before setting perm_decided and waking perm_cond. */
    pthread_mutex_lock(&sa_reg_mu);
    h = sa_find_live_locked(id);
    if (h) {
        sa_retain_locked(h);
    }
    pthread_mutex_unlock(&sa_reg_mu);
    if (h) {
        char ask_id[PIC_ASK_ID_LEN + 1] = "";
        char st[24] = "";
        long long pseq = 0;
        int waiting = 0, already = 0;
        pthread_mutex_lock(&h->mu);
        waiting = h->perm_waiting;
        already = h->perm_decided;
        pseq = h->perm_seq;
        (void)snprintf(st, sizeof st, "%s", h->state);
        if (waiting && !already) {
            (void)snprintf(ask_id, sizeof ask_id, "%s", h->pending_ask_id);
        }
        pthread_mutex_unlock(&h->mu);

        if (!waiting) {
            sa_release(h);
            sa_errf(err, errcap, "subagent %s has no pending permission request (state: %s)", id, st);
            return -1;
        }
        if (already) {
            sa_release(h);
            sa_errf(err, errcap, "permission request for subagent %s was already decided", id);
            return -1;
        }
        if (ask_id[0]) {
            pic_store s;
            const char *val = strcmp(decision, "allow") == 0          ? "\"Allow\""
                              : strcmp(decision, "allow_always") == 0 ? "\"" PIC_PERM_ALWAYS "\""
                                                                      : "\"Deny\"";
            int rc;
            if (sa_open_db(h->db_path, &s, err, errcap) != 0) {
                sa_release(h);
                return -1;
            }
            rc = pic_ask_answer(&s, ask_id, val, strcmp(who, "terminal") == 0 ? "terminal" : "rpc", NULL);
            if (rc != PIC_ASK_ANSWERED) {
                char serr[PIC_ERR_CAP] = "";
                if (s.err[0]) {
                    (void)snprintf(serr, sizeof serr, "%s", s.err);
                }
                pic_close(&s);
                /* Wake worker promptly so it reads the already-settled pic_ask answer from SQLite. */
                pthread_mutex_lock(&h->mu);
                h->perm_wake_gen++;
                pthread_cond_broadcast(&h->perm_cond);
                pthread_mutex_unlock(&h->mu);
                sa_release(h);
                if (rc == PIC_ASK_ALREADY) {
                    sa_errf(err, errcap, "permission request for subagent %s was already decided", id);
                } else if (rc == PIC_ASK_EXPIRED) {
                    sa_errf(err, errcap, "permission request for subagent %s expired", id);
                } else {
                    sa_errf(err, errcap, "%s", serr[0] ? serr : "cannot answer permission request");
                }
                return -1;
            }
            pic_close(&s);
        }
        pthread_mutex_lock(&h->mu);
        if (h->perm_waiting && h->perm_seq == pseq && !h->perm_decided) {
            h->perm_decided = 1;
            h->perm_ask_settled = ask_id[0] ? 1 : 0;
            (void)snprintf(h->perm_decision, sizeof h->perm_decision, "%s", decision);
            (void)snprintf(h->perm_option_id, sizeof h->perm_option_id, "%s", option_id ? option_id : "");
            (void)snprintf(h->perm_by, sizeof h->perm_by, "%s", who);
            h->perm_wake_gen++;
            pthread_cond_broadcast(&h->perm_cond);
            pthread_mutex_unlock(&h->mu);
            sa_release(h);
            return 0;
        }
        pthread_mutex_unlock(&h->mu);
        sa_release(h);
        if (ask_id[0]) {
            /* This caller already won atomic pic_ask arbitration; worker polled and consumed it first. */
            return 0;
        }
        sa_errf(err, errcap, "permission request for subagent %s was already decided", id);
        return -1;
    }

    /* Out-of-process path (first-writer-wins via durable pic_ask). */
    {
        pic_store s;
        sqlite3_stmt *q = NULL;
        char ask_id[PIC_ASK_ID_LEN + 1] = "", st[24] = "";
        int rc;
        if (sa_open_db(db_path, &s, err, errcap) != 0) {
            return -1;
        }
        if (sqlite3_prepare_v2(s.db, "SELECT state, coalesce(pending_ask_id, '') FROM pic_subagent WHERE id = ?1", -1,
                               &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                (void)snprintf(st, sizeof st, "%s", (const char *)sqlite3_column_text(q, 0));
                (void)snprintf(ask_id, sizeof ask_id, "%s", (const char *)sqlite3_column_text(q, 1));
            }
        }
        sqlite3_finalize(q);
        if (!st[0]) {
            pic_close(&s);
            sa_errf(err, errcap, "no subagent with id %s", id);
            return -1;
        }
        if (!ask_id[0]) {
            pic_close(&s);
            sa_errf(err, errcap, "subagent %s has no pending permission request (state: %s)", id, st);
            return -1;
        }
        {
            const char *val = strcmp(decision, "allow") == 0          ? "\"Allow\""
                              : strcmp(decision, "allow_always") == 0 ? "\"" PIC_PERM_ALWAYS "\""
                                                                      : "\"Deny\"";
            rc = pic_ask_answer(&s, ask_id, val, strcmp(who, "terminal") == 0 ? "terminal" : "rpc", NULL);
            if (rc == PIC_ASK_ANSWERED) {
                pic_close(&s);
                sa_ctrl_bell_ring(db_path);
                return 0;
            }
            if (rc == PIC_ASK_ALREADY) {
                pic_close(&s);
                sa_errf(err, errcap, "permission request for subagent %s was already decided", id);
                return -1;
            }
            if (rc == PIC_ASK_EXPIRED) {
                pic_close(&s);
                sa_errf(err, errcap, "permission request for subagent %s expired", id);
                return -1;
            }
            sa_errf(err, errcap, "%s", s.err[0] ? s.err : "cannot answer permission request");
            pic_close(&s);
            return -1;
        }
    }
}

int pic_subagent_permission(const char *db_path, const char *id, const char *decision, const char *option_id,
                            const char *by, char *err, size_t errcap) {
    return sa_permission_ex(db_path, id, decision, option_id, by, NULL, 0, err, errcap);
}

static int sa_cfg_text_ok(const char *s, size_t max_len) {
    size_t n = strlen(s);
    if (n == 0 || n >= max_len) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) {
            return 0;
        }
        if (c == 0xc2 && i + 1 < n && (unsigned char)s[i + 1] >= 0x80 && (unsigned char)s[i + 1] <= 0x9f) {
            return 0;
        }
    }
    return 1;
}

int pic_subagent_configure(const char *db_path, const char *id, const char *model, const char *thinking,
                           const char *permission_mode, pic_sub_config_out *out, char *err, size_t errcap) {
    char resolved[PIC_SUBAGENT_ID_CAP] = "";
    const char *norm_perm = NULL;
    sa_live *h;
    int done, crc;
    if (err && errcap) {
        err[0] = '\0';
    }
    if (out) {
        memset(out, 0, sizeof *out);
    }
    if (!id || !*id) {
        sa_errf(err, errcap, "configure_subagent requires subagentId");
        return -1;
    }
    if ((!model || !*model) && (!thinking || !*thinking) && (!permission_mode || !*permission_mode)) {
        sa_errf(err, errcap, "configure_subagent requires at least one of model, thinking, or permissionMode");
        return -1;
    }
    if (model && *model && !sa_cfg_text_ok(model, sizeof h->cfg_model)) {
        sa_errf(err, errcap, "invalid model");
        return -1;
    }
    if (thinking && *thinking && !sa_cfg_text_ok(thinking, sizeof h->cfg_thinking)) {
        sa_errf(err, errcap, "invalid thinking level");
        return -1;
    }
    if (permission_mode && *permission_mode) {
        if (strcmp(permission_mode, "ask-all") == 0) {
            norm_perm = "ask-user";
        } else if (strcmp(permission_mode, "allow") == 0 || strcmp(permission_mode, "ask-user") == 0 ||
                   strcmp(permission_mode, "ask-edits") == 0 || strcmp(permission_mode, "ask-parent") == 0 ||
                   strcmp(permission_mode, "read-only") == 0) {
            norm_perm = permission_mode;
        } else {
            sa_errf(err, errcap,
                    "invalid permissionMode '%s' (expected allow, ask-user, ask-edits, ask-parent, or read-only)",
                    permission_mode);
            return -1;
        }
    }
    if (sa_resolve_id(db_path, id, NULL, resolved, sizeof resolved, err, errcap) != 0) {
        return -1;
    }

    pthread_mutex_lock(&sa_reg_mu);
    h = sa_find_live_locked(resolved);
    if (!h) {
        pthread_mutex_unlock(&sa_reg_mu);
        sa_errf(err, errcap, "subagent %s is not live in this process", resolved);
        return -1;
    }
    sa_retain_locked(h);
    pthread_mutex_lock(&h->mu);
    pthread_mutex_unlock(&sa_reg_mu);

    if (h->terminated || h->terminate_requested || h->shutdown_requested) {
        pthread_mutex_unlock(&h->mu);
        sa_release(h);
        sa_errf(err, errcap, "subagent %s has terminated", resolved);
        return -1;
    }
    if (!h->ready || !h->ready_ok) {
        pthread_mutex_unlock(&h->mu);
        sa_release(h);
        sa_errf(err, errcap, "subagent %s is still starting", resolved);
        return -1;
    }
    if (h->busy || h->prompt_q_count > 0) {
        pthread_mutex_unlock(&h->mu);
        sa_release(h);
        sa_errf(err, errcap, "subagent is busy; wait for the turn to finish or cancel first");
        return -1;
    }
    if (h->cfg_active) {
        pthread_mutex_unlock(&h->mu);
        sa_release(h);
        sa_errf(err, errcap, "configuration change already in progress");
        return -1;
    }

    h->cfg_active = 1;
    h->cfg_done = 0;
    h->cfg_rc = -1;
    h->cfg_err[0] = '\0';
    (void)snprintf(h->cfg_model, sizeof h->cfg_model, "%s", model ? model : "");
    (void)snprintf(h->cfg_thinking, sizeof h->cfg_thinking, "%s", thinking ? thinking : "");
    (void)snprintf(h->cfg_perm, sizeof h->cfg_perm, "%s", norm_perm ? norm_perm : "");
    h->cfg_pending = 1;
    pthread_cond_signal(&h->cmd_cond);

    while (!h->cfg_done && !h->terminated) {
        pthread_cond_wait(&h->cfg_cond, &h->mu);
    }
    done = h->cfg_done;
    crc = h->cfg_rc;
    if (!done || h->terminated) {
        sa_errf(err, errcap, "subagent %s terminated before configuration completed", resolved);
        crc = -1;
    } else if (crc != 0) {
        sa_errf(err, errcap, "%s", h->cfg_err[0] ? h->cfg_err : "harness refused configuration change");
    } else if (out) {
        (void)snprintf(out->id, sizeof out->id, "%s", h->id);
        (void)snprintf(out->model, sizeof out->model, "%s", h->model);
        (void)snprintf(out->thinking, sizeof out->thinking, "%s", h->thinking);
        (void)snprintf(out->permission_mode, sizeof out->permission_mode, "%s", h->permission_mode);
        (void)snprintf(out->available_models, sizeof out->available_models, "%s", h->available_models);
        (void)snprintf(out->available_efforts, sizeof out->available_efforts, "%s", h->available_efforts);
    }
    h->cfg_active = 0;
    h->cfg_done = 0;
    pthread_mutex_unlock(&h->mu);
    sa_release(h);
    return crc == 0 ? 0 : -1;
}

/* ---- 5 parent-operator tools --------------------------------------------------------------- */

static const char sa_agent_schema[] =
    "{\"name\":\"agent\",\"description\":\"Delegate a task to a subagent (pic) or subharness (external ACP harness). "
    "Supports fresh or forked context, permission modes (read-only default, ask-parent, ask-user, allow), and "
    "event-driven delivery back to this conversation (follow_up default queues reports automatically; steer "
    "interrupts; wait blocks). Do NOT call agent_inspect just to wait for completion in follow_up or steer mode — "
    "reports arrive automatically as queued follow-ups.\",\"input_schema\":{\"type\":\"object\","
    "\"properties\":{"
    "\"task\":{\"type\":\"string\",\"description\":\"The task prompt for the subagent\"},"
    "\"name\":{\"type\":\"string\",\"description\":\"Optional short slug name hint (e.g. acp-exports)\"},"
    "\"as\":{\"type\":\"string\",\"description\":\"Optional agent definition name from .pic/agents, .claude/agents, or ~/.pic/agents\"},"
    "\"harness\":{\"type\":\"string\",\"description\":\"Optional ACP harness name (default: subagents.defaultHarness, usually 'pic')\"},"
    "\"model\":{\"type\":\"string\",\"description\":\"Optional provider/model override\"},"
    "\"thinking\":{\"type\":\"string\",\"description\":\"Optional thinking level override\"},"
    "\"context\":{\"type\":\"string\",\"enum\":[\"fresh\",\"fork\"],\"description\":\"fresh (default) or fork this conversation\"},"
    "\"permissionMode\":{\"type\":\"string\",\"enum\":[\"read-only\",\"ask-parent\",\"ask-user\",\"allow\"],"
    "\"description\":\"Subagent permission policy (default: read-only)\"},"
    "\"mode\":{\"type\":\"string\",\"enum\":[\"follow_up\",\"steer\",\"wait\"],"
    "\"description\":\"follow_up (default) returns immediately and queues reports automatically; steer interrupts; wait blocks for result\"},"
    "\"systemPrompt\":{\"type\":\"string\",\"description\":\"Optional inline custom system prompt instructions\"},"
    "\"systemPromptMode\":{\"type\":\"string\",\"enum\":[\"append\",\"override\"],"
    "\"description\":\"append (default) appends to system prompt; override replaces with systemPrompt alone\"},"
    "\"maxTurns\":{\"type\":\"integer\",\"description\":\"Optional maximum turns for this subagent\"},"
    "\"maxSpend\":{\"type\":\"number\",\"description\":\"Optional USD spend cap for this subagent tree\"},"
    "\"title\":{\"type\":\"string\",\"description\":\"Optional short display title\"}},"
    "\"required\":[\"task\"]}}";

static const char sa_inspect_schema[] =
    "{\"name\":\"agent_inspect\",\"description\":\"Inspect one subagent by id (live state, streamed output with "
    "optional byte offset/limit pagination, tool calls, mirrored descendants, pending permission request, tokens and "
    "cost) or list all subagents for this conversation when id is omitted.\",\"input_schema\":{\"type\":\"object\","
    "\"properties\":{"
    "\"id\":{\"type\":\"string\",\"description\":\"Subagent id to inspect; omit to list all subagents\"},"
    "\"offset\":{\"type\":\"integer\",\"description\":\"Byte offset into output_text (default 0)\"},"
    "\"limit\":{\"type\":\"integer\",\"description\":\"Maximum output bytes to return (default 51200)\"}}}}";

static const char sa_steer_schema[] =
    "{\"name\":\"agent_steer\",\"description\":\"Send a message to a live subagent on its existing ACP session, "
    "either interrupting the current turn immediately (delivery='interrupt', default) or queueing behind the current "
    "turn in FIFO order (delivery='queue').\",\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"id\":{\"type\":\"string\",\"description\":\"Subagent id\"},"
    "\"message\":{\"type\":\"string\",\"description\":\"Message to send to the subagent\"},"
    "\"delivery\":{\"type\":\"string\",\"enum\":[\"interrupt\",\"queue\"],"
    "\"description\":\"interrupt (default) cancels any running turn and runs immediately; queue appends to FIFO queue\"},"
    "\"interrupt\":{\"type\":\"boolean\",\"description\":\"Legacy alias for delivery: true='interrupt', false='queue'\"},"
    "\"wait\":{\"type\":\"boolean\",\"description\":\"Block until the steered/queued turn finishes (default false)\"}},"
    "\"required\":[\"id\",\"message\"]}}";

static const char sa_stop_schema[] =
    "{\"name\":\"agent_stop\",\"description\":\"Cancel a running turn (keeping session idle and steerable) or "
    "permanently terminate a subagent.\",\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"id\":{\"type\":\"string\",\"description\":\"Subagent id\"},"
    "\"action\":{\"type\":\"string\",\"enum\":[\"cancel\",\"terminate\"],"
    "\"description\":\"cancel keeps session alive; terminate (default) closes it permanently\"}},"
    "\"required\":[\"id\"]}}";

static const char sa_perm_schema[] =
    "{\"name\":\"agent_permission\",\"description\":\"Approve or deny a subagent's pending permission request "
    "(first-writer-wins with human /asks).\",\"input_schema\":{\"type\":\"object\",\"properties\":{"
    "\"id\":{\"type\":\"string\",\"description\":\"Subagent id\"},"
    "\"decision\":{\"type\":\"string\",\"enum\":[\"allow\",\"allow_always\",\"deny\"],"
    "\"description\":\"Permission decision\"},"
    "\"optionId\":{\"type\":\"string\",\"description\":\"Optional explicit ACP optionId to select\"}},"
    "\"required\":[\"id\",\"decision\"]}}";

static int sa_tools_default(void) { return sa_setting_enabled(); }

/* Resolves parent_session for the calling tool effect from hooks->journal + hooks->effect. */
static int sa_parent_session_of(const pic_tool_hooks *hooks, char *sid_out, size_t sid_cap, char *err, size_t errcap) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    sid_out[0] = '\0';
    if (!hooks || !hooks->journal || !*hooks->journal) {
        sa_errf(err, errcap, "agent tools run only inside a pic conversation");
        return -1;
    }
    if (sa_open_db(hooks->journal, &s, err, errcap) != 0) {
        return -1;
    }
    if (hooks->effect > 0 &&
        sqlite3_prepare_v2(
            s.db,
            "SELECT u.session_id FROM pic_effect f JOIN pic_entry e ON e.seq = f.entry_seq"
            " JOIN pic_submission u ON u.id = e.submission_id WHERE f.id = ?1",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, hooks->effect);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            (void)snprintf(sid_out, sid_cap, "%s", (const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    pic_close(&s);
    if (!sid_out[0]) {
        sa_errf(err, errcap, "cannot determine parent conversation for this tool call");
        return -1;
    }
    return 0;
}

/* Resolves subagent ID (exact, unique suffix, or unique prefix) and verifies it belongs to
 * calling parent conversation SID (LLM tool boundary). Writes canonical ID into RESOLVED_OUT. */
static int sa_check_parent_owner(const char *db_path, const char *id, const char *sid, char *resolved_out,
                                 size_t resolved_cap, char *err, size_t errcap) {
    char canon[PIC_SUBAGENT_ID_CAP] = "";
    if (resolved_out && resolved_cap) {
        resolved_out[0] = '\0';
    }
    if (!sid || !*sid) {
        sa_errf(err, errcap, "missing parent conversation");
        return -1;
    }
    if (sa_resolve_id(db_path, id, sid, canon, sizeof canon, err, errcap) == 0) {
        if (resolved_out && resolved_cap) {
            (void)snprintf(resolved_out, resolved_cap, "%s", canon);
        }
        return 0;
    }
    /* If caller passed an exact canonical ID belonging to another conversation, report ownership
     * mismatch cleanly without ever resolving cross-session suffixes or prefixes. */
    if (id && *id && sa_check_id(id) && db_path && *db_path && access(db_path, R_OK) == 0) {
        pic_store s;
        int tbl = 0, has_new = 0;
        if (sa_open_db_ro(db_path, &s, &tbl, &has_new, NULL, 0) == 0) {
            if (tbl) {
                sqlite3_stmt *q = NULL;
                if (sqlite3_prepare_v2(s.db, "SELECT parent_session FROM pic_subagent WHERE id = ?1", -1, &q, NULL) ==
                    SQLITE_OK) {
                    sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                    if (sqlite3_step(q) == SQLITE_ROW) {
                        const char *owner = (const char *)sqlite3_column_text(q, 0);
                        if (!owner || strcmp(owner, sid) != 0) {
                            sa_errf(err, errcap, "subagent %s does not belong to this conversation", id);
                        }
                    }
                }
                sqlite3_finalize(q);
            }
            pic_close(&s);
        }
    }
    return -1;
}

static char *sa_tool_run(void *state, const char *workspace, const char *tool, const pic_tool_args *args,
                         const pic_tool_hooks *hooks, int *is_error) {
    sqlite3 *mem = NULL;
    char sid[64] = "", err[PIC_ERR_CAP] = "";
    char *res = NULL;
    (void)state;
    *is_error = 0;
    if (!hooks || !hooks->started || hooks->started(hooks->ctx, NULL, 0) != 0) {
        return NULL;
    }
    if (args && args->bad_input) {
        return sa_fmt(is_error, 1, "%s", args->bad_input);
    }
    if (sa_parent_session_of(hooks, sid, sizeof sid, err, sizeof err) != 0) {
        return sa_fmt(is_error, 1, "%s", err);
    }
    if (sqlite3_open(":memory:", &mem) != SQLITE_OK) {
        return sa_fmt(is_error, 1, "out of memory");
    }

    if (strcmp(tool, "agent") == 0) {
        char *task = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.task') WHEN 'text' THEN json_extract(?1,'$.task') END",
                                 hooks->input, NULL, NULL);
        char *name = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.name') WHEN 'text' THEN json_extract(?1,'$.name') END",
                                 hooks->input, NULL, NULL);
        char *as_role = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.as') WHEN 'text' THEN json_extract(?1,'$.as') END",
                                    hooks->input, NULL, NULL);
        char *harness = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.harness') WHEN 'text' THEN json_extract(?1,'$.harness') END", hooks->input,
            NULL, NULL);
        char *model = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.model') WHEN 'text' THEN json_extract(?1,'$.model') END", hooks->input,
            NULL, NULL);
        char *thinking = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.thinking') WHEN 'text' THEN json_extract(?1,'$.thinking') END",
            hooks->input, NULL, NULL);
        char *context = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.context') WHEN 'text' THEN json_extract(?1,'$.context') END", hooks->input,
            NULL, NULL);
        char *pmode = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.permissionMode') WHEN 'text' THEN json_extract(?1,'$.permissionMode') END",
            hooks->input, NULL, NULL);
        char *dmode = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.mode') WHEN 'text' THEN json_extract(?1,'$.mode') END", hooks->input, NULL,
            NULL);
        char *title = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.title') WHEN 'text' THEN json_extract(?1,'$.title') END", hooks->input,
            NULL, NULL);
        char *sp = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.systemPrompt') WHEN 'text' THEN json_extract(?1,'$.systemPrompt') END",
            hooks->input, NULL, NULL);
        char *spm = sa_sql_text(
            mem,
            "SELECT CASE json_type(?1,'$.systemPromptMode') WHEN 'text' THEN json_extract(?1,'$.systemPromptMode') END",
            hooks->input, NULL, NULL);
        char *mt_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.maxTurns')", hooks->input, NULL, NULL);
        char *ms_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.maxSpend')", hooks->input, NULL, NULL);
        char sub_id[PIC_SUBAGENT_ID_CAP] = "";
        pic_sub_spawn_opts opts;
        int bad_num = 0;

        memset(&opts, 0, sizeof opts);
        opts.db_path = hooks->journal;
        opts.workspace = workspace;
        opts.parent_session = sid;
        opts.parent_effect = hooks->effect;
        opts.task = task;
        opts.name = name;
        opts.as_role = as_role;
        opts.harness = harness;
        opts.model = model;
        opts.thinking = thinking;
        opts.context_mode = context;
        opts.permission_mode = pmode;
        opts.deliver_mode = dmode;
        opts.title = title;
        opts.system_prompt = sp;
        opts.system_prompt_mode = spm;
        if (mt_s && *mt_s) {
            char *ep = NULL;
            long n;
            errno = 0;
            n = strtol(mt_s, &ep, 10);
            if (errno || !ep || *ep || n <= 0 || n > 1000000) {
                sa_errf(err, sizeof err, "invalid maxTurns '%s' (expected positive integer)", mt_s);
                bad_num = 1;
            } else {
                opts.max_turns = n;
            }
        }
        if (!bad_num && ms_s && *ms_s) {
            char *ep = NULL;
            double d;
            errno = 0;
            d = strtod(ms_s, &ep);
            if (errno || !ep || *ep || !isfinite(d) || d <= 0.0) {
                sa_errf(err, sizeof err, "invalid maxSpend '%s' (expected positive finite number)", ms_s);
                bad_num = 1;
            } else {
                opts.max_spend = d;
            }
        }

        if (bad_num) {
            res = sa_fmt(is_error, 1, "%s", err);
        } else if (!task || !*task) {
            res = sa_fmt(is_error, 1, "agent requires a non-empty task string");
        } else if (pic_subagent_spawn(&opts, sub_id, sizeof sub_id, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err[0] ? err : "failed to spawn subagent");
        } else {
            char *info = pic_subagent_inspect_json(hooks->journal, sub_id, 0, PIC_SUBAGENT_INLINE_CAP, err, sizeof err);
            char *k_str = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.kind')", info, NULL, NULL) : NULL;
            const char *eff_kind = (k_str && *k_str) ? k_str : sa_kind_for(harness && *harness ? harness : "pic");
            const char *eff_mode = (dmode && *dmode) ? dmode : "follow_up";
            if (strcmp(eff_mode, "wait") == 0) {
                char *out_txt = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.output')", info, NULL, NULL) : NULL;
                char *st = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.state')", info, NULL, NULL) : NULL;
                char *hm = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.hasMore')", info, NULL, NULL) : NULL;
                char *em = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.error')", info, NULL, NULL) : NULL;
                int has_more = hm && (strcmp(hm, "1") == 0 || strcmp(hm, "true") == 0);
                if (st && strcmp(st, "failed") == 0) {
                    res = sa_fmt(is_error, 1, "%s %s failed: %s", eff_kind, sub_id, em && *em ? em : "unknown error");
                } else if (has_more) {
                    res = sa_fmt(is_error, 0,
                                 "[%s %s \xc2\xb7 %s]\n%s\n[Output truncated at 50 KB; full output saved — call "
                                 "agent_inspect(id=\"%s\", offset=%u) to read.]",
                                 eff_kind, sub_id, st ? st : "done", out_txt ? out_txt : "", sub_id,
                                 PIC_SUBAGENT_INLINE_CAP);
                } else {
                    res = sa_fmt(is_error, 0, "[%s %s \xc2\xb7 %s]\n%s", eff_kind, sub_id, st ? st : "done",
                                 out_txt && *out_txt ? out_txt : "(no output)");
                }
                free(out_txt);
                free(st);
                free(hm);
                free(em);
            } else {
                res = sa_fmt(
                    is_error, 0,
                    "Started %s %s (mode=%s, state=running). Do NOT call agent_inspect just to wait for completion — "
                    "its report will arrive automatically as a queued follow-up. End your turn if waiting, or continue "
                    "other work.",
                    eff_kind, sub_id, eff_mode);
            }
            free(k_str);
            free(info);
        }
        free(task);
        free(name);
        free(as_role);
        free(harness);
        free(model);
        free(thinking);
        free(context);
        free(pmode);
        free(dmode);
        free(title);
        free(sp);
        free(spm);
        free(mt_s);
        free(ms_s);
    } else if (strcmp(tool, "agent_inspect") == 0) {
        char *id = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.id') WHEN 'text' THEN json_extract(?1,'$.id') END",
                               hooks->input, NULL, NULL);
        char *off_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.offset')", hooks->input, NULL, NULL);
        char *lim_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.limit')", hooks->input, NULL, NULL);
        long off_l = off_s ? strtol(off_s, NULL, 10) : 0;
        long lim_l = lim_s ? strtol(lim_s, NULL, 10) : (long)PIC_SUBAGENT_INLINE_CAP;
        size_t off = off_l > 0 ? (size_t)off_l : 0;
        size_t lim = lim_l > 0 ? (size_t)lim_l : PIC_SUBAGENT_INLINE_CAP;
        if (id && *id) {
            char canon[PIC_SUBAGENT_ID_CAP] = "";
            if (sa_check_parent_owner(hooks->journal, id, sid, canon, sizeof canon, err, sizeof err) != 0) {
                res = sa_fmt(is_error, 1, "%s", err);
            } else {
                char *json = pic_subagent_inspect_json(hooks->journal, canon, off, lim, err, sizeof err);
                res = json ? json : sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot inspect subagent");
            }
        } else {
            char *json = pic_subagent_list_json(hooks->journal, sid, 0, err, sizeof err);
            res = json ? json : sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot list subagents");
        }
        free(id);
        free(off_s);
        free(lim_s);
    } else if (strcmp(tool, "agent_steer") == 0) {
        char *id = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.id') WHEN 'text' THEN json_extract(?1,'$.id') END",
                               hooks->input, NULL, NULL);
        char *msg = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.message') WHEN 'text' THEN json_extract(?1,'$.message') END", hooks->input,
            NULL, NULL);
        char *deliv = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.delivery') WHEN 'text' THEN json_extract(?1,'$.delivery') END",
            hooks->input, NULL, NULL);
        char *intr_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.interrupt')", hooks->input, NULL, NULL);
        char *wait_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.wait')", hooks->input, NULL, NULL);
        int intr = 1;
        int bad_deliv = 0;
        int wait = wait_s && (strcmp(wait_s, "1") == 0 || strcmp(wait_s, "true") == 0);
        char st[24] = "", canon[PIC_SUBAGENT_ID_CAP] = "";
        if (deliv && *deliv) {
            if (strcmp(deliv, "queue") == 0) {
                intr = 0;
            } else if (strcmp(deliv, "interrupt") == 0) {
                intr = 1;
            } else {
                bad_deliv = 1;
            }
        } else if (intr_s && (strcmp(intr_s, "0") == 0 || strcmp(intr_s, "false") == 0)) {
            intr = 0;
        }
        if (bad_deliv) {
            res = sa_fmt(is_error, 1, "invalid delivery '%s' (expected queue or interrupt)", deliv);
        } else if (sa_check_parent_owner(hooks->journal, id, sid, canon, sizeof canon, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err);
        } else {
            if (pic_subagent_steer(hooks->journal, canon, msg, intr, wait, st, sizeof st, err, sizeof err) != 0) {
                res = sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot steer subagent");
            } else if (wait) {
                char *info =
                    pic_subagent_inspect_json(hooks->journal, canon, 0, PIC_SUBAGENT_INLINE_CAP, err, sizeof err);
                char *out_txt = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.output')", info, NULL, NULL) : NULL;
                res = sa_fmt(is_error, 0, "[%s %s \xc2\xb7 %s]\n%s", canon, intr ? "steered" : "queued",
                             st[0] ? st : "done", out_txt && *out_txt ? out_txt : "(no output)");
                free(out_txt);
                free(info);
            } else {
                res = sa_fmt(is_error, 0, "%s %s (delivery=%s, interrupt=%s, state=%s).",
                             intr ? "Steered" : "Queued message for", canon, intr ? "interrupt" : "queue",
                             intr ? "true" : "false", st[0] ? st : "running");
            }
        }
        free(id);
        free(msg);
        free(deliv);
        free(intr_s);
        free(wait_s);
    } else if (strcmp(tool, "agent_stop") == 0) {
        char *id = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.id') WHEN 'text' THEN json_extract(?1,'$.id') END",
                               hooks->input, NULL, NULL);
        char *act = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.action') WHEN 'text' THEN json_extract(?1,'$.action') END", hooks->input,
            NULL, NULL);
        char st[24] = "", canon[PIC_SUBAGENT_ID_CAP] = "";
        if (sa_check_parent_owner(hooks->journal, id, sid, canon, sizeof canon, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err);
        } else if (pic_subagent_stop(hooks->journal, canon, act ? act : "terminate", st, sizeof st, err, sizeof err) !=
                   0) {
            res = sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot stop subagent");
        } else {
            res = sa_fmt(is_error, 0, "Subagent %s %s (state=%s).", canon,
                         act && strcmp(act, "cancel") == 0 ? "cancelled" : "terminated", st);
        }
        free(id);
        free(act);
    } else if (strcmp(tool, "agent_permission") == 0) {
        char *id = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.id') WHEN 'text' THEN json_extract(?1,'$.id') END",
                               hooks->input, NULL, NULL);
        char *dec = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.decision') WHEN 'text' THEN json_extract(?1,'$.decision') END",
            hooks->input, NULL, NULL);
        char *opt = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.optionId') WHEN 'text' THEN json_extract(?1,'$.optionId') END",
            hooks->input, NULL, NULL);
        char canon[PIC_SUBAGENT_ID_CAP] = "";
        if (sa_check_parent_owner(hooks->journal, id, sid, canon, sizeof canon, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err);
        } else if (pic_subagent_permission(hooks->journal, canon, dec, opt, "agent", err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot decide subagent permission");
        } else {
            res = sa_fmt(is_error, 0, "Applied permission decision '%s' to %s.", dec, canon);
        }
        free(id);
        free(dec);
        free(opt);
    } else {
        res = sa_fmt(is_error, 1, "unknown subagent tool %s", tool);
    }

    sqlite3_close(mem);
    return res ? res : sa_fmt(is_error, 1, "out of memory");
}

/* sequential = 1 keeps every subagent tool in-process (never forked into a dying toolpar child). */
static const pic_tool_def sa_tools[] = {
    {"agent", sa_agent_schema, 0, 1, PIC_TIER_BUNDLED, 1, sa_tools_default, sa_tool_run, NULL, 0},
    {"agent_inspect", sa_inspect_schema, 1, 1, PIC_TIER_BUNDLED, 1, sa_tools_default, sa_tool_run, NULL, 1},
    {"agent_steer", sa_steer_schema, 0, 1, PIC_TIER_BUNDLED, 1, sa_tools_default, sa_tool_run, NULL, 0},
    {"agent_stop", sa_stop_schema, 0, 1, PIC_TIER_BUNDLED, 1, sa_tools_default, sa_tool_run, NULL, 0},
    {"agent_permission", sa_perm_schema, 0, 1, PIC_TIER_BUNDLED, 1, sa_tools_default, sa_tool_run, NULL, 0},
};

void pic_subagent_register_tools(void) {
    sa_wire_push_event();
    pic_ask_on_settle(sa_on_ask_settle, NULL);
    for (size_t i = 0; i < sizeof sa_tools / sizeof sa_tools[0]; i++) {
        (void)pic_tool_register(&sa_tools[i]);
    }
}

/* ---- 6 RPC commands ------------------------------------------------------------------------ */

static int sa_rpc_spawn(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *harness = NULL, *task = NULL, *name = NULL, *title = NULL, *as_role = NULL, *model = NULL;
    char *thinking = NULL, *context = NULL, *pmode = NULL, *dmode = NULL, *sp = NULL, *spm = NULL;
    char *portal_s = NULL, *mt_s = NULL, *ms_s = NULL;
    char sub_id[PIC_SUBAGENT_ID_CAP] = "";
    pic_sub_spawn_opts opts;
    int rc = -1, portal = 0, bad_num = 0;

    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        harness = sa_sql_text(mem,
                              "SELECT CASE json_type(?1,'$.harness') WHEN 'text' THEN json_extract(?1,'$.harness') END",
                              c->line, NULL, NULL);
        task = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.task') WHEN 'text' THEN json_extract(?1,'$.task') END",
                           c->line, NULL, NULL);
        name = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.name') WHEN 'text' THEN json_extract(?1,'$.name') END",
                           c->line, NULL, NULL);
        title = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.title') WHEN 'text' THEN json_extract(?1,'$.title') END",
                            c->line, NULL, NULL);
        as_role = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.as') WHEN 'text' THEN json_extract(?1,'$.as') END",
                              c->line, NULL, NULL);
        model = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.model') WHEN 'text' THEN json_extract(?1,'$.model') END",
                            c->line, NULL, NULL);
        thinking = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.thinking') WHEN 'text' THEN json_extract(?1,'$.thinking') END", c->line,
            NULL, NULL);
        context = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.context') WHEN 'text' THEN json_extract(?1,'$.context') END", c->line,
            NULL, NULL);
        pmode = sa_sql_text(
            mem,
            "SELECT CASE json_type(?1,'$.permissionMode') WHEN 'text' THEN json_extract(?1,'$.permissionMode') END",
            c->line, NULL, NULL);
        dmode = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.mode') WHEN 'text' THEN json_extract(?1,'$.mode') END",
                            c->line, NULL, NULL);
        sp = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.systemPrompt') WHEN 'text' THEN json_extract(?1,'$.systemPrompt') END",
            c->line, NULL, NULL);
        spm = sa_sql_text(
            mem,
            "SELECT CASE json_type(?1,'$.systemPromptMode') WHEN 'text' THEN json_extract(?1,'$.systemPromptMode') END",
            c->line, NULL, NULL);
        portal_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.portal')", c->line, NULL, NULL);
        mt_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.maxTurns')", c->line, NULL, NULL);
        ms_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.maxSpend')", c->line, NULL, NULL);
        sqlite3_close(mem);
    }

    {
        int explicit_portal_true = portal_s && (strcmp(portal_s, "1") == 0 || strcmp(portal_s, "true") == 0);
        int explicit_portal_false = portal_s && (strcmp(portal_s, "0") == 0 || strcmp(portal_s, "false") == 0);
        int explicit_non_portal_mode = dmode && *dmode && strcmp(dmode, "portal") != 0;
        if (explicit_portal_true && explicit_non_portal_mode) {
            sa_errf(c->err, sizeof c->err, "portal: true cannot be combined with mode '%s'", dmode);
            bad_num = 1;
        } else if (explicit_portal_false && dmode && strcmp(dmode, "portal") == 0) {
            sa_errf(c->err, sizeof c->err, "portal: false cannot be combined with mode 'portal'");
            bad_num = 1;
        }
        portal = explicit_portal_true || (dmode && strcmp(dmode, "portal") == 0) ||
                 (!explicit_portal_false && !explicit_non_portal_mode && (!task || !*task));
    }

    memset(&opts, 0, sizeof opts);
    opts.db_path = c->db;
    opts.workspace = c->workspace;
    opts.parent_session = c->session ? c->session : "";
    opts.task = task;
    opts.name = name;
    opts.title = title;
    opts.as_role = as_role;
    opts.harness = harness;
    opts.model = model;
    opts.thinking = thinking;
    opts.context_mode = context;
    opts.permission_mode = pmode;
    opts.deliver_mode = dmode ? dmode : (portal ? "portal" : "follow_up");
    opts.system_prompt = sp;
    opts.system_prompt_mode = spm;
    opts.portal = portal;

    if (mt_s && *mt_s) {
        char *ep = NULL;
        long n;
        errno = 0;
        n = strtol(mt_s, &ep, 10);
        if (errno || !ep || *ep || n <= 0 || n > 1000000) {
            sa_errf(c->err, sizeof c->err, "invalid maxTurns '%s' (expected positive integer)", mt_s);
            bad_num = 1;
        } else {
            opts.max_turns = n;
        }
    }
    if (!bad_num && ms_s && *ms_s) {
        char *ep = NULL;
        double d;
        errno = 0;
        d = strtod(ms_s, &ep);
        if (errno || !ep || *ep || !isfinite(d) || d <= 0.0) {
            sa_errf(c->err, sizeof c->err, "invalid maxSpend '%s' (expected positive finite number)", ms_s);
            bad_num = 1;
        } else {
            opts.max_spend = d;
        }
    }

    if (!bad_num && pic_subagent_spawn(&opts, sub_id, sizeof sub_id, c->err, sizeof c->err) == 0) {
        char *obj = pic_subagent_inspect_json(c->db, sub_id, 0, PIC_SUBAGENT_INLINE_CAP, c->err, sizeof c->err);
        if (obj) {
            sqlite3_str *t = sqlite3_str_new(NULL);
            char *res;
            sqlite3_str_appendall(t, "{\"id\":");
            pic_rpc_quote(t, sub_id);
            sqlite3_str_appendall(t, ",\"subagent\":");
            sqlite3_str_appendall(t, obj);
            sqlite3_str_appendall(t, "}");
            res = sqlite3_str_finish(t);
            c->data = res ? strdup(res) : NULL;
            sqlite3_free(res);
            free(obj);
            rc = c->data ? 0 : -1;
        }
    }

    free(harness);
    free(task);
    free(name);
    free(title);
    free(as_role);
    free(model);
    free(thinking);
    free(context);
    free(pmode);
    free(dmode);
    free(sp);
    free(spm);
    free(portal_s);
    free(mt_s);
    free(ms_s);
    return rc;
}

static int sa_rpc_get(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *sess = NULL, *all_s = NULL, *arr = NULL;
    int all = 0;
    const char *use_sess;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        sess = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.session') WHEN 'text' THEN json_extract(?1,'$.session') END",
                           c->line, NULL, NULL);
        all_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.all')", c->line, NULL, NULL);
        all = all_s && (strcmp(all_s, "1") == 0 || strcmp(all_s, "true") == 0);
        sqlite3_close(mem);
    }
    use_sess = (sess && *sess) ? sess : (c->session && *c->session ? c->session : NULL);
    arr = pic_subagent_list_json(c->db, use_sess, all || !use_sess, c->err, sizeof c->err);
    free(sess);
    free(all_s);
    if (!arr) {
        return -1;
    }
    c->data = sa_fmt(NULL, 0, "{\"subagents\":%s}", arr);
    free(arr);
    return c->data ? 0 : -1;
}

static char *sa_rpc_subagent_id(sqlite3 *mem, const char *line) {
    return sa_sql_text(mem,
                       "SELECT CASE json_type(?1,'$.subagentId') WHEN 'text' THEN json_extract(?1,'$.subagentId') END",
                       line, NULL, NULL);
}

static int sa_rpc_inspect(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL, *off_s = NULL, *lim_s = NULL, *obj = NULL;
    size_t off = 0, lim = PIC_SUBAGENT_INLINE_CAP;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_rpc_subagent_id(mem, c->line);
        off_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.offset')", c->line, NULL, NULL);
        lim_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.limit')", c->line, NULL, NULL);
        sqlite3_close(mem);
    }
    if (off_s) {
        long v = strtol(off_s, NULL, 10);
        if (v > 0) {
            off = (size_t)v;
        }
    }
    if (lim_s) {
        long v = strtol(lim_s, NULL, 10);
        if (v > 0) {
            lim = (size_t)v;
        }
    }
    obj = pic_subagent_inspect_json(c->db, id, off, lim, c->err, sizeof c->err);
    free(id);
    free(off_s);
    free(lim_s);
    if (!obj) {
        return -1;
    }
    c->data = sa_fmt(NULL, 0, "{\"subagent\":%s}", obj);
    free(obj);
    return c->data ? 0 : -1;
}

static void sa_free_acp_images(sa_img_owned *owned, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(owned[i].mime);
        free(owned[i].data_b64);
    }
    free(owned);
}

static int sa_rpc_parse_images(sqlite3 *mem, const char *line, sa_img_owned **owned_out, size_t *n_out, char *err,
                               size_t errcap) {
    sqlite3_stmt *q = NULL;
    sa_img_owned *owned = NULL;
    size_t n = 0;
    char *blk = NULL, *ar = NULL;
    int blocked = 0, auto_resize = 1;
    *owned_out = NULL;
    *n_out = 0;
    if (!mem || !line) {
        return 0;
    }
    if (sqlite3_prepare_v2(mem, "SELECT json_type(?1, '$.images')", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, line, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *ty = (const char *)sqlite3_column_text(q, 0);
            if (!ty || strcmp(ty, "null") == 0) {
                sqlite3_finalize(q);
                return 0;
            }
            if (strcmp(ty, "array") != 0) {
                sqlite3_finalize(q);
                sa_errf(err, errcap, "images must be an array");
                return -1;
            }
        }
    }
    sqlite3_finalize(q);
    q = NULL;

    blk = pic_setting("images.blockImages");
    ar = pic_setting("images.autoResize");
    blocked = blk && strcmp(blk, "true") == 0;
    auto_resize = !ar || strcmp(ar, "false") != 0;
    free(blk);
    free(ar);

    if (sqlite3_prepare_v2(mem,
                           "SELECT json_extract(value, '$.mimeType'), json_extract(value, '$.data')"
                           " FROM json_each(?1, '$.images') WHERE json_type(value) = 'object'",
                           -1, &q, NULL) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_text(q, 1, line, -1, SQLITE_STATIC);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *decl_mime = (const char *)sqlite3_column_text(q, 0);
        const char *b64 = (const char *)sqlite3_column_text(q, 1);
        size_t blen, raw_len;
        unsigned char *raw = NULL;
        pic_image_result pr;
        char why[160] = "";
        int irc;
        char *out_b64 = NULL, *out_mime = NULL;
        sa_img_owned *grown;
        if (blocked) {
            sa_errf(err, errcap, "%s", PIC_IMAGE_BLOCKED);
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        if (n >= PIC_REQUEST_IMAGES) {
            sa_errf(err, errcap, "at most %d images go with a message", PIC_REQUEST_IMAGES);
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        if (!b64 || !*b64) {
            sa_errf(err, errcap, "image entry is missing base64 data");
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        blen = strlen(b64);
        raw = malloc((blen / 4) * 3 + 4);
        if (!raw) {
            sa_errf(err, errcap, "out of memory");
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        raw_len = pic_base64_decode(b64, blen, raw);
        if (raw_len == (size_t)-1 || raw_len == 0) {
            free(raw);
            sa_errf(err, errcap, "image entry has invalid base64 data");
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        memset(&pr, 0, sizeof pr);
        irc = pic_image_process(raw, raw_len, (decl_mime && *decl_mime) ? decl_mime : NULL, auto_resize, &pr, why,
                                sizeof why);
        if (irc != PIC_IMAGE_OK) {
            pic_image_result_free(&pr);
            free(raw);
            sa_errf(err, errcap, "%s", why[0] ? why : "invalid image");
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        out_mime = strdup(pr.mime ? pr.mime : "image/png");
        if (pr.owned) {
            out_b64 = malloc(4 * ((pr.len + 2) / 3) + 1);
            if (out_b64) {
                (void)pic_base64_encode(pr.data, pr.len, out_b64);
            }
        } else {
            out_b64 = strdup(b64);
        }
        pic_image_result_free(&pr);
        free(raw);
        if (!out_mime || !out_b64) {
            free(out_mime);
            free(out_b64);
            sa_errf(err, errcap, "out of memory");
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        grown = realloc(owned, (n + 1) * sizeof *owned);
        if (!grown) {
            free(out_mime);
            free(out_b64);
            sa_errf(err, errcap, "out of memory");
            sqlite3_finalize(q);
            sa_free_acp_images(owned, n);
            return -1;
        }
        owned = grown;
        owned[n].mime = out_mime;
        owned[n].data_b64 = out_b64;
        n++;
    }
    sqlite3_finalize(q);
    *owned_out = owned;
    *n_out = n;
    return 0;
}

static int sa_rpc_steer(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL, *msg = NULL, *deliv = NULL, *intr_s = NULL, *wait_ty = NULL;
    sa_img_owned *img_owned = NULL;
    size_t nimages = 0;
    pic_acp_image imgs[PIC_REQUEST_IMAGES];
    int intr = 1, wait_flag = 0, rc = -1, img_rc = 0;
    char st[24] = "", canon[PIC_SUBAGENT_ID_CAP] = "";
    sqlite3_str *t;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_rpc_subagent_id(mem, c->line);
        msg = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.message') WHEN 'text' THEN json_extract(?1,'$.message') END",
                          c->line, NULL, NULL);
        deliv = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.delivery') WHEN 'text' THEN json_extract(?1,'$.delivery') END", c->line,
            NULL, NULL);
        intr_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.interrupt')", c->line, NULL, NULL);
        wait_ty = sa_sql_text(mem, "SELECT json_type(?1,'$.wait')", c->line, NULL, NULL);
        img_rc = sa_rpc_parse_images(mem, c->line, &img_owned, &nimages, c->err, sizeof c->err);
        sqlite3_close(mem);
    }
    if (img_rc != 0) {
        goto done;
    }
    for (size_t i = 0; i < nimages; i++) {
        imgs[i].mime = img_owned[i].mime;
        imgs[i].data_b64 = img_owned[i].data_b64;
    }
    if (deliv && *deliv) {
        if (strcmp(deliv, "queue") == 0) {
            intr = 0;
        } else if (strcmp(deliv, "interrupt") == 0) {
            intr = 1;
        } else {
            sa_errf(c->err, sizeof c->err, "invalid delivery '%s' (expected queue or interrupt)", deliv);
            goto done;
        }
    } else if (intr_s && (strcmp(intr_s, "0") == 0 || strcmp(intr_s, "false") == 0)) {
        intr = 0;
    }
    if (wait_ty && strcmp(wait_ty, "null") != 0) {
        if (strcmp(wait_ty, "true") == 0) {
            wait_flag = 1;
        } else if (strcmp(wait_ty, "false") == 0) {
            wait_flag = 0;
        } else {
            sa_errf(c->err, sizeof c->err, "wait must be a boolean");
            goto done;
        }
    }
    if (wait_flag && pic_rpc_is_running()) {
        sa_errf(c->err, sizeof c->err,
                "wait:true is only allowed when idle; omit wait and listen for subagent_update events");
        goto done;
    }
    rc = sa_steer_ex(c->db, id, msg, nimages ? imgs : NULL, nimages, intr, wait_flag, wait_flag, st, sizeof st, canon,
                     sizeof canon, c->err, sizeof c->err);
    if (rc == 0) {
        int settled = wait_flag && (strcmp(st, "idle") == 0 || strcmp(st, "done") == 0 ||
                                    strcmp(st, "stopped") == 0 || strcmp(st, "failed") == 0);
        char *res;
        t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, canon);
        sqlite3_str_appendf(t, ",\"queued\":%s", settled ? "false" : "true");
        if (wait_flag) {
            sqlite3_str_appendall(t, ",\"waited\":true");
        }
        sqlite3_str_appendall(t, ",\"delivery\":");
        pic_rpc_quote(t, intr ? "interrupt" : "queue");
        sqlite3_str_appendall(t, ",\"state\":");
        pic_rpc_quote(t, st[0] ? st : "running");
        sqlite3_str_appendall(t, "}");
        res = sqlite3_str_finish(t);
        c->data = res ? strdup(res) : NULL;
        sqlite3_free(res);
    }
done:
    sa_free_acp_images(img_owned, nimages);
    free(id);
    free(msg);
    free(deliv);
    free(intr_s);
    free(wait_ty);
    return rc == 0 && c->data ? 0 : -1;
}

static int sa_rpc_stop(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL, *act = NULL;
    char st[24] = "", canon[PIC_SUBAGENT_ID_CAP] = "";
    int rc = -1;
    sqlite3_str *t;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_rpc_subagent_id(mem, c->line);
        act = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.action') WHEN 'text' THEN json_extract(?1,'$.action') END",
                          c->line, NULL, NULL);
        sqlite3_close(mem);
    }
    rc = sa_stop_ex(c->db, id, act ? act : "terminate", st, sizeof st, canon, sizeof canon, c->err, sizeof c->err);
    if (rc == 0) {
        char *res;
        t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, canon);
        sqlite3_str_appendall(t, ",\"action\":");
        pic_rpc_quote(t, act ? act : "terminate");
        sqlite3_str_appendall(t, ",\"state\":");
        pic_rpc_quote(t, st);
        sqlite3_str_appendall(t, "}");
        res = sqlite3_str_finish(t);
        c->data = res ? strdup(res) : NULL;
        sqlite3_free(res);
    }
    free(id);
    free(act);
    return rc == 0 && c->data ? 0 : -1;
}

static int sa_rpc_permission(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL, *dec = NULL, *opt = NULL, *by = NULL;
    char canon[PIC_SUBAGENT_ID_CAP] = "";
    int rc = -1;
    sqlite3_str *t;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_rpc_subagent_id(mem, c->line);
        dec = sa_sql_text(mem,
                          "SELECT CASE json_type(?1,'$.decision') WHEN 'text' THEN json_extract(?1,'$.decision') END",
                          c->line, NULL, NULL);
        opt = sa_sql_text(mem,
                          "SELECT CASE json_type(?1,'$.optionId') WHEN 'text' THEN json_extract(?1,'$.optionId') END",
                          c->line, NULL, NULL);
        by = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.by') WHEN 'text' THEN json_extract(?1,'$.by') END", c->line,
                         NULL, NULL);
        sqlite3_close(mem);
    }
    rc = sa_permission_ex(c->db, id, dec, opt, by ? by : "rpc", canon, sizeof canon, c->err, sizeof c->err);
    if (rc == 0) {
        char *res;
        t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, canon);
        sqlite3_str_appendall(t, ",\"decision\":");
        pic_rpc_quote(t, dec);
        sqlite3_str_appendall(t, ",\"applied\":true}");
        res = sqlite3_str_finish(t);
        c->data = res ? strdup(res) : NULL;
        sqlite3_free(res);
    }
    free(id);
    free(dec);
    free(opt);
    free(by);
    return rc == 0 && c->data ? 0 : -1;
}

static char *sa_sql_text_strict(sqlite3 *db, const char *sql, const char *a, int *has_nul) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (has_nul) {
        *has_nul = 0;
    }
    if (!db || sqlite3_prepare_v2(db, sql, -1, &q, NULL) != SQLITE_OK) {
        return NULL;
    }
    if (a) {
        sqlite3_bind_text(q, 1, a, -1, SQLITE_STATIC);
    } else {
        sqlite3_bind_null(q, 1);
    }
    if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_TEXT) {
        const char *s = (const char *)sqlite3_column_text(q, 0);
        int nbytes = sqlite3_column_bytes(q, 0);
        if (s && nbytes >= 0) {
            if (memchr(s, '\0', (size_t)nbytes) != NULL) {
                if (has_nul) {
                    *has_nul = 1;
                }
            } else {
                out = malloc((size_t)nbytes + 1);
                if (out) {
                    memcpy(out, s, (size_t)nbytes);
                    out[nbytes] = '\0';
                }
            }
        }
    }
    sqlite3_finalize(q);
    return out;
}

static int sa_rpc_configure(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL, *model = NULL, *thinking = NULL, *pmode = NULL;
    int id_nul = 0, m_nul = 0, t_nul = 0, p_nul = 0;
    pic_sub_config_out out;
    int rc = -1;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_sql_text_strict(
            mem, "SELECT CASE json_type(?1,'$.subagentId') WHEN 'text' THEN json_extract(?1,'$.subagentId') END",
            c->line, &id_nul);
        model = sa_sql_text_strict(
            mem, "SELECT CASE json_type(?1,'$.model') WHEN 'text' THEN json_extract(?1,'$.model') END", c->line,
            &m_nul);
        thinking = sa_sql_text_strict(
            mem, "SELECT CASE json_type(?1,'$.thinking') WHEN 'text' THEN json_extract(?1,'$.thinking') END", c->line,
            &t_nul);
        pmode = sa_sql_text_strict(
            mem,
            "SELECT CASE json_type(?1,'$.permissionMode') WHEN 'text' THEN json_extract(?1,'$.permissionMode') END",
            c->line, &p_nul);
        sqlite3_close(mem);
    }
    if (id_nul || m_nul || t_nul || p_nul) {
        sa_errf(c->err, sizeof c->err, "configure_subagent parameters cannot contain NUL bytes");
        free(id);
        free(model);
        free(thinking);
        free(pmode);
        return -1;
    }
    rc = pic_subagent_configure(c->db, id, model, thinking, pmode, &out, c->err, sizeof c->err);
    if (rc == 0) {
        sqlite3_str *t = sqlite3_str_new(NULL);
        char *res;
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, out.id);
        sqlite3_str_appendall(t, ",\"model\":");
        if (out.model[0]) {
            pic_rpc_quote(t, out.model);
        } else {
            sqlite3_str_appendall(t, "null");
        }
        sqlite3_str_appendall(t, ",\"thinking\":");
        if (out.thinking[0]) {
            pic_rpc_quote(t, out.thinking);
        } else {
            sqlite3_str_appendall(t, "null");
        }
        sqlite3_str_appendall(t, ",\"permissionMode\":");
        pic_rpc_quote(t, out.permission_mode[0] ? out.permission_mode : "read-only");
        sqlite3_str_appendall(t, ",\"availableModels\":");
        pic_rpc_quote(t, out.available_models);
        sqlite3_str_appendall(t, ",\"availableEfforts\":");
        pic_rpc_quote(t, out.available_efforts);
        sqlite3_str_appendall(t, "}");
        res = sqlite3_str_finish(t);
        c->data = res ? strdup(res) : NULL;
        sqlite3_free(res);
    }
    free(id);
    free(model);
    free(thinking);
    free(pmode);
    return rc == 0 && c->data ? 0 : -1;
}

static int sa_rpc_resume(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL;
    int id_nul = 0;
    char canon[PIC_SUBAGENT_ID_CAP] = "";
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_sql_text_strict(
            mem, "SELECT CASE json_type(?1,'$.subagentId') WHEN 'text' THEN json_extract(?1,'$.subagentId') END",
            c->line, &id_nul);
        sqlite3_close(mem);
    }
    if (id_nul) {
        sa_errf(c->err, sizeof c->err, "resume_subagent subagentId cannot contain NUL bytes");
        free(id);
        return -1;
    }
    if (!id || !*id) {
        sa_errf(c->err, sizeof c->err, "resume_subagent requires subagentId");
        free(id);
        return -1;
    }
    if (pic_subagent_resume(c->db, c->workspace, id, canon, sizeof canon, c->err, sizeof c->err) != 0) {
        free(id);
        return -1;
    }
    free(id);
    {
        char *obj = pic_subagent_inspect_json(c->db, canon, 0, PIC_SUBAGENT_INLINE_CAP, c->err, sizeof c->err);
        sqlite3_str *t;
        char *res;
        if (!obj) {
            return -1;
        }
        t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, canon);
        sqlite3_str_appendf(t, ",\"subagent\":%s}", obj);
        free(obj);
        res = sqlite3_str_finish(t);
        c->data = res ? strdup(res) : NULL;
        sqlite3_free(res);
        return c->data ? 0 : -1;
    }
}

const pic_rpc_command pic_spawn_subagent_rpc = {"spawn_subagent",
                                                "spawn a live subagent or interactive Portal Mode subharness",
                                                PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, sa_rpc_spawn};
const pic_rpc_command pic_resume_subagent_rpc = {"resume_subagent",
                                                 "reattach a persisted subagent or portal session via ACP",
                                                 PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, sa_rpc_resume};
const pic_rpc_command pic_get_subagents_rpc = {"get_subagents", "list subagents for this conversation (or all: true)",
                                               PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, sa_rpc_get};
const pic_rpc_command pic_inspect_subagent_rpc = {"inspect_subagent",
                                                  "inspect one subagent by id (optional offset and limit)",
                                                  PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, sa_rpc_inspect};
const pic_rpc_command pic_steer_subagent_rpc = {"steer_subagent",
                                                "interrupt and send a steering message to a live subagent",
                                                PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, sa_rpc_steer};
const pic_rpc_command pic_stop_subagent_rpc = {"stop_subagent", "cancel or terminate a subagent",
                                               PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, sa_rpc_stop};
const pic_rpc_command pic_decide_subagent_permission_rpc = {"decide_subagent_permission",
                                                            "approve or deny a subagent's pending permission request",
                                                            PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE,
                                                            sa_rpc_permission};
const pic_rpc_command pic_configure_subagent_rpc = {"configure_subagent",
                                                    "change model, thinking level, or permission mode on a live idle subagent",
                                                    PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, sa_rpc_configure};
