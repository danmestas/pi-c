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
#define SA_EV_QUEUE_CAP 256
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
    "  ctrl_ack_seq INTEGER NOT NULL DEFAULT 0);"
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

static int sa_ensure_table(sqlite3 *db) {
    return db && sqlite3_exec(db, sa_table_sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

/* Opens DB_PATH narrowly on the calling thread, sets busy_timeout, and ensures pic_subagent exists. */
static int sa_open_db(const char *db_path, pic_store *s, char *err, size_t errcap) {
    if (!db_path || !*db_path) {
        sa_errf(err, errcap, "missing journal path");
        return -1;
    }
    if (pic_open_narrow(s, db_path) != 0) {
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

static void sa_gen_id(char *out, size_t cap) {
    static pthread_mutex_t id_mu = PTHREAD_MUTEX_INITIALIZER;
    static unsigned long long seq = 0;
    unsigned char raw[4];
    if (pic_platform_get()->entropy(raw, sizeof raw) == 0) {
        (void)snprintf(out, cap, "sa-%02x%02x%02x%02x", raw[0], raw[1], raw[2], raw[3]);
        return;
    }
    pthread_mutex_lock(&id_mu);
    seq++;
    (void)snprintf(out, cap, "sa-%08llx", seq);
    pthread_mutex_unlock(&id_mu);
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

static int sa_acp_prompt(void *ac, const char *session_id, const char *prompt_text, const pic_acp_callbacks *cb,
                         int stop_fd, pic_acp_prompt_result *out_result, char *err, size_t errcap) {
    return pic_acp_prompt((pic_acp_conn *)ac, session_id, prompt_text, cb, stop_fd, out_result, err, errcap);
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

static const pic_sub_driver sa_default_acp_driver = {
    .name = "acp",
    .open = sa_acp_open,
    .session_new = sa_acp_session_new,
    .prompt = sa_acp_prompt,
    .cancel = sa_acp_cancel,
    .close = sa_acp_close,
    .supports_system_prompt = sa_acp_supports_sys,
    .prepend_preamble = sa_acp_prepend,
    .agent_name = sa_acp_aname,
    .agent_version = sa_acp_aver,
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

char *pic_sub_compose_prompt(int terse, const char *role_body) {
    int has_body = role_body && *role_body;
    if (!terse && !has_body) {
        return NULL;
    }
    if (terse && !has_body) {
        return strdup(pic_subagent_terse_prompt);
    }
    if (!terse) {
        return strdup(role_body);
    }
    {
        size_t n = strlen(pic_subagent_terse_prompt) + 2 + strlen(role_body) + 1;
        char *out = malloc(n);
        if (out) {
            (void)snprintf(out, n, "%s\n\n%s", pic_subagent_terse_prompt, role_body);
        }
        return out;
    }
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
    int used;
    char id[PIC_SUBAGENT_ID_CAP];
    char parent_session[64];
    long long parent_effect;
    char db_path[PATH_MAX];
    char workspace[PATH_MAX];
    char harness[64];
    char protocol[32];
    char role_name[68];
    char model[160];
    char thinking[32];
    char context_mode[16];
    char permission_mode[16];
    char deliver_mode[16];
    char title[160];
    char agent_name[128];
    char child_session_id[128];
    char state[24];
    long max_turns;
    double max_spend;
    int timeout_ms;
    int depth;
    const pic_sub_driver *drv;
    char *system_prompt; /* composed terse + role body */
    char *initial_task;

    /* Synchronization & worker lifecycle */
    pthread_mutex_t mu;
    pthread_cond_t ready_cond;
    pthread_cond_t cmd_cond;
    pthread_cond_t turn_cond;
    pthread_cond_t perm_cond;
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
    char *prompt_q[SA_QUEUE_MAX];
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

    /* Live permission wait state (protected by mu) */
    int perm_waiting;
    int perm_decided;
    int perm_ask_settled;
    uint64_t perm_wake_gen;
    char perm_decision[24];
    char perm_option_id[128];
    char perm_by[24];
    char pending_ask_id[PIC_ASK_ID_LEN + 1];
    long long pending_ask_expires_ms;
    long long perm_seq;

    /* Streaming accumulators (protected by mu) */
    char *out_buf;
    size_t out_len;
    size_t out_cap;
    int out_truncated;
    char tool_summary[SA_TOOLS_SUMMARY_CAP];
    sa_descendant descendants[SA_DESCENDANTS_MAX];
    size_t ndescendants;
    long long input_tokens;
    long long output_tokens;
    double cost_usd;
    int has_cost;
    long long last_flush_ms;
    long long last_ctrl_ack;
    int stop_hook_fired;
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

static void sa_q_clear_locked(sa_live *h) {
    for (size_t i = 0; i < h->prompt_q_count; i++) {
        size_t idx = (h->prompt_q_head + i) % SA_QUEUE_MAX;
        free(h->prompt_q[idx]);
        h->prompt_q[idx] = NULL;
    }
    h->prompt_q_head = 0;
    h->prompt_q_count = 0;
}

static int sa_q_push_back_locked(sa_live *h, const char *msg) {
    char *copy;
    if (!msg || h->prompt_q_count >= SA_QUEUE_MAX) {
        return -1;
    }
    copy = strdup(msg);
    if (!copy) {
        return -1;
    }
    h->prompt_q[(h->prompt_q_head + h->prompt_q_count) % SA_QUEUE_MAX] = copy;
    h->prompt_q_count++;
    return 0;
}

static int sa_q_push_interrupt_locked(sa_live *h, const char *msg) {
    char *copy;
    if (!msg) {
        return -1;
    }
    copy = strdup(msg);
    if (!copy) {
        return -1;
    }
    sa_q_clear_locked(h);
    h->prompt_q[0] = copy;
    h->prompt_q_head = 0;
    h->prompt_q_count = 1;
    return 0;
}

static char *sa_q_pop_front_locked(sa_live *h) {
    char *out;
    if (h->prompt_q_count == 0) {
        return NULL;
    }
    out = h->prompt_q[h->prompt_q_head];
    h->prompt_q[h->prompt_q_head] = NULL;
    h->prompt_q_head = (h->prompt_q_head + 1) % SA_QUEUE_MAX;
    h->prompt_q_count--;
    return out;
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

void pic_subagent_event_drain(pic_store *s) {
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
        if (s && s->events) {
            pic_ev_subagent_update(s, batch[i]);
        }
        free(batch[i]);
    }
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
static void sa_ev_emit_for(sa_live *h, const char *state_override) {
    char id[PIC_SUBAGENT_ID_CAP], psess[64], harness[64], title[160], st[24];
    int running = 0, pending_perm = 0;
    sqlite3_str *t;
    char *json;
    if (!h) {
        return;
    }
    pthread_mutex_lock(&sa_reg_mu);
    pthread_mutex_lock(&h->mu);
    (void)snprintf(id, sizeof id, "%s", h->id);
    (void)snprintf(psess, sizeof psess, "%s", h->parent_session);
    (void)snprintf(harness, sizeof harness, "%s", h->harness);
    (void)snprintf(title, sizeof title, "%s", h->title);
    (void)snprintf(st, sizeof st, "%s", (state_override && *state_override) ? state_override : h->state);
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
    sqlite3_str_appendall(t, ",\"harness\":");
    pic_rpc_quote(t, harness);
    sqlite3_str_appendall(t, ",\"title\":");
    pic_rpc_quote(t, title);
    sqlite3_str_appendall(t, ",\"state\":");
    pic_rpc_quote(t, st);
    sqlite3_str_appendf(t, ",\"running\":%d,\"pendingPerm\":%d}", running, pending_perm);
    json = sqlite3_str_finish(t);
    if (json) {
        sa_ev_push_json(json);
        sqlite3_free(json);
    }
}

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
           strcmp(s, "allow") == 0;
}

static int sa_valid_deliver_mode(const char *s) {
    return !s || !*s || strcmp(s, "wait") == 0 || strcmp(s, "follow_up") == 0 || strcmp(s, "steer") == 0;
}

static const char *sa_acp_perm_for_sub(const char *sub_perm) {
    if (!sub_perm || strcmp(sub_perm, "read-only") == 0) {
        return "read-only";
    }
    if (strcmp(sub_perm, "allow") == 0) {
        return "allow";
    }
    return "ask-all";
}

/* ---- DB persistence helpers (always open short-lived narrow store on caller thread) -------- */

static void sa_db_update_live(sa_live *h, const char *state, const char *err_msg, int set_finished) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    char *out_copy = NULL, *desc_json = NULL, tool_copy[SA_TOOLS_SUMMARY_CAP];
    int out_trunc = 0, turns = 0, has_cost = 0;
    long long in_tok = 0, out_tok = 0, now = sa_now_ms();
    double cost = 0.0;
    char child_sid[128], aname[128], st_copy[24];
    sqlite3_str *ds = sqlite3_str_new(NULL);

    pthread_mutex_lock(&h->mu);
    if (state && *state) {
        (void)snprintf(h->state, sizeof h->state, "%s", state);
    }
    (void)snprintf(st_copy, sizeof st_copy, "%s", h->state);
    (void)snprintf(child_sid, sizeof child_sid, "%s", h->child_session_id);
    (void)snprintf(aname, sizeof aname, "%s", h->agent_name);
    (void)snprintf(tool_copy, sizeof tool_copy, "%s", h->tool_summary);
    out_copy = h->out_buf ? strdup(h->out_buf) : strdup("");
    out_trunc = h->out_truncated;
    turns = h->total_turns;
    in_tok = h->input_tokens;
    out_tok = h->output_tokens;
    cost = h->cost_usd;
    has_cost = h->has_cost;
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
                    " descendants_json = ?8, error = CASE WHEN ?9 IS NOT NULL THEN ?9 ELSE error END,"
                    " turns = ?10, input_tokens = ?11, output_tokens = ?12, cost_usd = ?13, has_cost = ?14,"
                    " updated_ms = ?15, finished_ms = CASE WHEN ?16 != 0 THEN ?15 ELSE finished_ms END"
                    " WHERE id = ?1",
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
                sqlite3_bind_int(q, 16, set_finished ? 1 : 0);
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
    sqlite3_free(desc_json);
    sa_ev_emit_for(h, st_copy);
}

static void sa_db_set_pending_perm(sa_live *h, const char *perm_json, const char *ask_id, const char *state) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    pthread_mutex_lock(&h->mu);
    (void)snprintf(h->state, sizeof h->state, "%s", state);
    pthread_mutex_unlock(&h->mu);
    if (sa_open_db(h->db_path, &s, NULL, 0) == 0) {
        if (pic_begin(&s) == 0) {
            if (sqlite3_prepare_v2(
                    s.db,
                    "UPDATE pic_subagent SET state = ?2, pending_perm_json = ?3, pending_ask_id = ?4, updated_ms = ?5"
                    " WHERE id = ?1",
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
                sqlite3_bind_int64(q, 5, sa_now_ms());
                (void)sqlite3_step(q);
            }
            sqlite3_finalize(q);
            if (pic_commit(&s) != 0) {
                pic_rollback(&s);
            }
        }
        pic_close(&s);
    }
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
    char sender[96], got_key[128], got_state[24];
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
    if (now - h->last_flush_ms >= 200) {
        h->last_flush_ms = now;
        flush = 1;
    }
    pthread_mutex_unlock(&h->mu);
    free(clean);
    if (flush) {
        sa_db_update_live(h, NULL, NULL, 0);
    }
}

static void sa_on_tool(void *ctx, const pic_acp_tool_event *ev) {
    sa_live *h = ctx;
    char c_title[180] = "", c_kind[64] = "", c_status[64] = "", entry[256];
    const char *label;
    if (!h || !ev) {
        return;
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
    label = c_title[0] ? c_title : c_kind[0] ? c_kind : "tool";
    (void)snprintf(entry, sizeof entry, "%s%s%s%s", label, c_status[0] ? " (" : "", c_status, c_status[0] ? ")" : "");
    pthread_mutex_lock(&h->mu);
    {
        size_t cur = strlen(h->tool_summary);
        size_t elen = strlen(entry);
        if (cur == 0) {
            (void)snprintf(h->tool_summary, sizeof h->tool_summary, "%s", entry);
        } else if (cur + elen + 3 < sizeof h->tool_summary) {
            (void)snprintf(h->tool_summary + cur, sizeof h->tool_summary - cur, "; %s", entry);
        } else {
            /* Keep UTF-8-aligned tail of tool summary when buffer fills. */
            size_t keep = sizeof h->tool_summary / 2;
            if (keep < cur) {
                size_t start = cur - keep;
                while (start < cur && ((unsigned char)h->tool_summary[start] & 0xc0) == 0x80) {
                    start++;
                }
                keep = cur - start;
                memmove(h->tool_summary, h->tool_summary + start, keep + 1);
                cur = keep;
            }
            (void)snprintf(h->tool_summary + cur, sizeof h->tool_summary - cur, "; %s", entry);
        }
    }
    pthread_mutex_unlock(&h->mu);
    sa_db_update_live(h, NULL, NULL, 0);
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
    char title[256] = "Permission request", ask_id[PIC_ASK_ID_LEN + 1] = "", ask_key[96];
    char *perm_json = NULL;
    char decision[24] = "deny", explicit_opt[128] = "", by[24] = "rpc";
    int decided_in_mem = 0;
    long long seq = 0;
    pic_acp_perm_decision outcome = PIC_ACP_PERM_CANCEL;

    if (!h) {
        return PIC_ACP_PERM_CANCEL;
    }
    if (sqlite3_open(":memory:", &mem) != SQLITE_OK) {
        return PIC_ACP_PERM_CANCEL;
    }
    if (strcmp(h->permission_mode, "read-only") == 0) {
        sqlite3_close(mem);
        return PIC_ACP_PERM_CANCEL;
    }
    if (strcmp(h->permission_mode, "allow") == 0) {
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
            (void)snprintf(ask_title, sizeof ask_title, "Subagent %s (%s): %.80s", h->id, h->harness, title);
            (void)snprintf(ask_body, sizeof ask_body, "Subagent %s (%s) requests permission: %s", h->id, h->harness,
                           title);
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
    h->pending_ask_expires_ms = ask_exp_ms;
    h->perm_waiting = 1;
    pthread_mutex_unlock(&h->mu);
    if (ask_exp_ms > 0) {
        sa_pipe_signal(sa_ctrl_wake[1]);
    }

    sa_db_set_pending_perm(h, perm_json, ask_id, "requires_action");

    /* Notify parent LLM via inbox when permissionMode is ask-parent. */
    if (strcmp(h->permission_mode, "ask-parent") == 0) {
        char c_title[256], msg[768];
        pic_acp_sanitize(title, c_title, sizeof c_title, sizeof c_title - 1);
        (void)snprintf(msg, sizeof msg,
                       "[subagent %s (%s) NEEDS_PERMISSION] %s — call agent_permission(id=\"%s\", "
                       "decision=\"allow\"|\"allow_always\"|\"deny\")",
                       h->id, h->harness, c_title, h->id);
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
    h->pending_ask_expires_ms = 0;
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
    int trunc = 0, accepted = 0;
    char key[96];
    if (strcmp(h->deliver_mode, "wait") == 0) {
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
        msg = sa_fmt(NULL, 0, "[subagent %s (%s) %s] %s", h->id, h->harness,
                     strcmp(final_state, "failed") == 0 ? "FAILED" : "STOPPED",
                     clean_err[0] ? clean_err : "subagent failed");
    } else if (trunc) {
        msg = sa_fmt(NULL, 0,
                     "[subagent %s (%s) %s]\n%s\n[Output truncated at 50 KB; full output saved — call "
                     "agent_inspect(id=\"%s\", offset=51200) to read.]",
                     h->id, h->harness, strcmp(final_state, "done") == 0 ? "DONE" : final_state,
                     clean_text ? clean_text : "", h->id);
    } else {
        msg = sa_fmt(NULL, 0, "[subagent %s (%s) %s]\n%s", h->id, h->harness,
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
        sa_fire_stop_hook(h, "failed", clean_err);
        pthread_mutex_lock(&h->mu);
        (void)snprintf(h->state, sizeof h->state, "failed");
        h->ready = 1;
        h->ready_ok = 0;
        (void)snprintf(h->ready_err, sizeof h->ready_err, "%s", clean_err);
        h->terminated = 1;
        pthread_cond_broadcast(&h->ready_cond);
        pthread_cond_broadcast(&h->turn_cond);
        sa_pipe_signal(h->turn_pipe[1]);
        pthread_mutex_unlock(&h->mu);
        pic_userdb_close();
        return NULL;
    }

    memset(&sopts, 0, sizeof sopts);
    sopts.cwd = h->workspace;
    sopts.system_prompt = h->system_prompt;
    sopts.model = h->model[0] ? h->model : NULL;
    sopts.thinking = h->thinking[0] ? h->thinking : NULL;
    sopts.permission_mode = sa_acp_perm_for_sub(h->permission_mode);
    sopts.max_requests = h->max_turns > 0 ? h->max_turns : 0;
    if (strcmp(h->context_mode, "fork") == 0 && h->parent_session[0]) {
        sopts.fork_from = h->parent_session;
        sopts.fork_at = 0;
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
        if (h->drv->session_new(ac, &sopts, csid, sizeof csid, err, sizeof err) != 0) {
            char clean_err[PIC_ERR_CAP];
            h->drv->close(ac);
            pic_acp_sanitize(err[0] ? err : "session/new failed", clean_err, sizeof clean_err, sizeof clean_err - 1);
            sa_fire_stop_hook(h, "failed", clean_err);
            pthread_mutex_lock(&h->mu);
            (void)snprintf(h->state, sizeof h->state, "failed");
            h->ready = 1;
            h->ready_ok = 0;
            (void)snprintf(h->ready_err, sizeof h->ready_err, "%s", clean_err);
            h->terminated = 1;
            pthread_cond_broadcast(&h->ready_cond);
            pthread_cond_broadcast(&h->turn_cond);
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
        /* Queue initial task for the turn loop. */
        if (h->initial_task) {
            (void)sa_q_push_back_locked(h, h->initial_task);
            free(h->initial_task);
            h->initial_task = NULL;
        }
        h->ready = 1;
        h->ready_ok = 1;
        pthread_cond_broadcast(&h->ready_cond);
        pthread_mutex_unlock(&h->mu);
    }

    sa_db_update_live(h, "running", NULL, 0);

    for (;;) {
        char *prompt_raw = NULL;
        char *prompt_send = NULL;
        pic_acp_callbacks cb;
        pic_acp_prompt_result res;
        int rc;

        pthread_mutex_lock(&h->mu);
        while (!h->terminate_requested && !h->shutdown_requested && h->prompt_q_count == 0) {
            pthread_cond_wait(&h->cmd_cond, &h->mu);
        }
        if (h->terminate_requested || h->shutdown_requested) {
            sa_q_clear_locked(h);
            pthread_mutex_unlock(&h->mu);
            break;
        }
        int had_backlog = 0;
        prompt_raw = sa_q_pop_front_locked(h);
        if (!prompt_raw) {
            pthread_mutex_unlock(&h->mu);
            continue;
        }
        had_backlog = h->ctrl_backlog;
        h->ctrl_backlog = 0;
        h->cancel_requested = 0;
        h->cancel_for_steer = 0;
        h->busy = 1;
        h->turn_finishing = 0;
        (void)snprintf(h->state, sizeof h->state, "running");
        /* Drain stale stop wakeups while holding h->mu so signals arriving after unlock are never lost. */
        sa_pipe_drain(h->stop_pipe[0]);
        pthread_mutex_unlock(&h->mu);
        if (had_backlog) {
            sa_pipe_signal(sa_ctrl_wake[1]);
        }

        if (!first_turn) {
            int need_nl = 0;
            pthread_mutex_lock(&h->mu);
            need_nl = h->out_buf && h->out_len > 0 && h->out_len + 2 < SA_OUTPUT_DB_CAP;
            pthread_mutex_unlock(&h->mu);
            if (need_nl) {
                sa_on_text(h, "\n", 1);
            }
        }

        if (!first_turn) {
            sa_db_update_live(h, "running", NULL, 0);
        }

        if (first_turn && h->system_prompt && h->system_prompt[0] && h->drv->prepend_preamble) {
            prompt_send = h->drv->prepend_preamble(ac, h->system_prompt, prompt_raw);
        } else {
            prompt_send = strdup(prompt_raw);
        }
        free(prompt_raw);
        first_turn = 0;

        if (!prompt_send) {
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
        cb.read_only = strcmp(h->permission_mode, "read-only") == 0 ? 1 : 0;
        cb.workspace = h->workspace;
        cb.on_text = sa_on_text;
        cb.on_tool = sa_on_tool;
        cb.on_subagent = sa_on_subagent;
        cb.on_permission = sa_on_permission;
        cb.on_fs_read = sa_on_fs_read;

        memset(&res, 0, sizeof res);
        err[0] = '\0';
        rc = h->drv->prompt(ac, h->child_session_id, prompt_send, &cb, h->stop_pipe[0], &res, err, sizeof err);
        free(prompt_send);

        /* Record usage & turn stats. */
        {
            int was_steer_interrupt = 0, has_queued_steer = 0, was_cancel = 0, was_term = 0, turn_num = 0;
            int hit_spend = 0, hit_turns = 0;
            int res_cancelled = res.cancelled;
            char sreason[PIC_ERR_CAP] = "";
            pthread_mutex_lock(&h->mu);
            h->total_turns++;
            turn_num = h->total_turns;
            if (res.input_tokens > 0) {
                h->input_tokens += res.input_tokens;
            }
            if (res.output_tokens > 0) {
                h->output_tokens += res.output_tokens;
            }
            if (res.has_cost) {
                h->cost_usd += res.cost_usd;
                h->has_cost = 1;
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
                int ring;
                pic_acp_sanitize(err[0] ? err : "subagent prompt failed", clean_err, sizeof clean_err,
                                 sizeof clean_err - 1);
                ring = sa_notify_parent_done_ex(h, "failed", clean_err, turn_num, 0);
                sa_db_update_live(h, "failed", clean_err, 1);
                if (ring) {
                    sa_ring_parent_inbox(h->db_path, h->parent_session);
                }
                sa_fire_stop_hook(h, "failed", clean_err);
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
            {
                int ring = sa_notify_parent_done_ex(h, "done", NULL, turn_num, 0);
                sa_db_update_live(h, "done", NULL, 1);
                if (ring) {
                    sa_ring_parent_inbox(h->db_path, h->parent_session);
                }
            }
            sa_fire_stop_hook(h, "done", NULL);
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
        sa_q_clear_locked(h);
        pthread_cond_broadcast(&h->turn_cond);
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
    sa_live *snap[SA_LIVE_MAX];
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
            snap[n++] = h;
        }
    }
    pthread_mutex_unlock(&sa_reg_mu);

    for (size_t i = 0; i < n; i++) {
        sa_live *h = snap[i];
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
    free(h->system_prompt);
    free(h->initial_task);
    free(h->out_buf);
    pthread_cond_destroy(&h->ready_cond);
    pthread_cond_destroy(&h->cmd_cond);
    pthread_cond_destroy(&h->turn_cond);
    pthread_cond_destroy(&h->perm_cond);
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
static void sa_wait_for_turn(sa_live *h, int target_turn) {
    if (!pic_events_is_main_thread()) {
        pthread_mutex_lock(&h->mu);
        while (h->completed_turns < target_turn && !h->terminated) {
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
            if (h->completed_turns >= target_turn || h->terminated) {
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
    int has_role = 0;
    const pic_sub_driver *drv;
    char *def_harness = NULL, *sys_prompt = NULL;
    const char *harness, *model, *thinking, *ctx_mode, *perm_mode, *deliv_mode, *proto;
    long max_turns;
    double max_spend, setting_spend;
    int depth, max_depth, max_conc;
    sa_live *h = NULL;
    size_t slot_idx = SA_LIVE_MAX;
    char id[PIC_SUBAGENT_ID_CAP] = "";

    memset(&role, 0, sizeof role);
    if (err && errcap) {
        err[0] = '\0';
    }
    if (id_out && id_cap) {
        id_out[0] = '\0';
    }
    if (!opts || !opts->db_path || !*opts->db_path || !opts->workspace || !*opts->workspace || !opts->task ||
        !*opts->task) {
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
                                                                    : "read-only";
    deliv_mode = (opts->deliver_mode && opts->deliver_mode[0]) ? opts->deliver_mode : "follow_up";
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
        sa_errf(err, errcap, "invalid mode '%s' (expected wait, follow_up, or steer)", deliv_mode);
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

    /* Concurrency check and slot reservation. */
    max_conc = sa_setting_max_concurrent();
    sa_reap_terminated();
    pthread_mutex_lock(&sa_reg_mu);
    {
        int active = 0;
        size_t idle_evict = SA_LIVE_MAX;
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
                           strcmp(sa_slots[i]->state, "requires_action") == 0);
            int is_done = !sa_slots[i]->terminated && strcmp(sa_slots[i]->state, "done") == 0;
            pthread_mutex_unlock(&sa_slots[i]->mu);
            if (running && (!opts->parent_session || strcmp(sa_slots[i]->parent_session, opts->parent_session) == 0)) {
                active++;
            }
            if (is_done && idle_evict == SA_LIVE_MAX) {
                idle_evict = i;
            }
        }
        if (active >= max_conc) {
            pthread_mutex_unlock(&sa_reg_mu);
            sa_errf(err, errcap, "too many concurrent subagents (%d >= subagents.maxConcurrent %d)", active, max_conc);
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
            goto fail;
        }
    }
    pthread_mutex_unlock(&sa_reg_mu);

    sa_gen_id(id, sizeof id);

    /* Fire SubagentStart hook before opening harness or inserting row. */
    {
        pic_hooks *hk = pic_hooks_load(opts->workspace, NULL, NULL);
        if (hk && pic_hooks_has(hk, "SubagentStart")) {
            pic_store hs;
            if (sa_open_db(opts->db_path, &hs, err, errcap) != 0) {
                pic_hooks_free(hk);
                goto fail;
            }
            hs.hooks = hk;
            sqlite3_str *ex = sqlite3_str_new(NULL);
            sqlite3_str_appendall(ex, "{\"session_id\":");
            pic_rpc_quote(ex, opts->parent_session ? opts->parent_session : "");
            sqlite3_str_appendall(ex, ",\"subagent_id\":");
            pic_rpc_quote(ex, id);
            sqlite3_str_appendall(ex, ",\"harness\":");
            pic_rpc_quote(ex, harness);
            sqlite3_str_appendall(ex, ",\"task\":");
            pic_rpc_quote(ex, opts->task);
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

    sys_prompt = pic_sub_compose_prompt(sa_setting_terse(), role.system_prompt);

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

    h->used = 1;
    h->refs = 1; /* caller ref */
    (void)snprintf(h->id, sizeof h->id, "%s", id);
    (void)snprintf(h->parent_session, sizeof h->parent_session, "%s", opts->parent_session ? opts->parent_session : "");
    h->parent_effect = opts->parent_effect;
    (void)snprintf(h->db_path, sizeof h->db_path, "%s", opts->db_path);
    (void)snprintf(h->workspace, sizeof h->workspace, "%s", opts->workspace);
    (void)snprintf(h->harness, sizeof h->harness, "%s", harness);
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
    if (opts->title && opts->title[0]) {
        pic_acp_sanitize(opts->title, h->title, sizeof h->title, sizeof h->title - 1);
    } else {
        pic_acp_sanitize(opts->task, h->title, sizeof h->title, 80);
    }
    (void)snprintf(h->state, sizeof h->state, "running");
    h->max_turns = max_turns;
    h->max_spend = max_spend;
    h->timeout_ms = opts->timeout_ms;
    h->depth = depth;
    h->drv = drv;
    h->system_prompt = sys_prompt;
    sys_prompt = NULL;
    h->initial_task = strdup(opts->task);
    if (!h->initial_task) {
        sa_errf(err, errcap, "out of memory");
        sa_free_live(h);
        h = NULL;
        goto fail;
    }

    /* Persist initial pic_subagent row before starting worker thread. */
    {
        pic_store s;
        sqlite3_stmt *q = NULL;
        long long now = sa_now_ms();
        int ok = 0;
        if (sa_open_db(h->db_path, &s, err, errcap) != 0) {
            sa_free_live(h);
            h = NULL;
            goto fail;
        }
        if (pic_begin(&s) == 0) {
            if (sqlite3_prepare_v2(
                    s.db,
                    "INSERT INTO pic_subagent(id, parent_session, parent_effect, harness, protocol, title, task,"
                    " role_name, model, context_mode, permission_mode, deliver_mode, state, output_text,"
                    " descendants_json, created_ms, updated_ms)"
                    " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,'running','','[]',?13,?13)",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, h->id, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 2, h->parent_session, -1, SQLITE_STATIC);
                sqlite3_bind_int64(q, 3, h->parent_effect);
                sqlite3_bind_text(q, 4, h->harness, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 5, h->protocol, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 6, h->title, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 7, opts->task, -1, SQLITE_STATIC);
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
                sqlite3_bind_int64(q, 13, now);
                ok = sqlite3_step(q) == SQLITE_DONE;
            }
            sqlite3_finalize(q);
            if (ok && pic_commit(&s) == 0) {
                ok = 1;
            } else {
                sa_errf(err, errcap, "cannot record subagent: %s", sqlite3_errmsg(s.db));
                pic_rollback(&s);
                ok = 0;
            }
        }
        pic_close(&s);
        if (!ok) {
            sa_free_live(h);
            h = NULL;
            goto fail;
        }
    }

    pthread_mutex_lock(&sa_reg_mu);
    slot_idx = SA_LIVE_MAX;
    for (size_t i = 0; i < SA_LIVE_MAX; i++) {
        if (!sa_slots[i]) {
            sa_slots[i] = h;
            sa_retain_locked(h); /* slot ref */
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == SA_LIVE_MAX) {
        pthread_mutex_unlock(&sa_reg_mu);
        sa_errf(err, errcap, "subagent handle table full");
        sa_free_live(h);
        h = NULL;
        goto fail;
    }
    sa_start_watcher_locked();
    if (pthread_create(&h->thread, NULL, sa_worker, h) != 0) {
        sa_slots[slot_idx] = NULL;
        h->refs--;
        pthread_mutex_unlock(&sa_reg_mu);
        sa_errf(err, errcap, "cannot start subagent worker thread");
        sa_free_live(h);
        h = NULL;
        goto fail;
    }
    h->thread_started = 1;
    pthread_mutex_unlock(&sa_reg_mu);
    sa_ev_emit_for(h, "running");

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
    if (strcmp(deliv_mode, "wait") == 0) {
        sa_wait_for_turn(h, 1);
    }

    sa_release(h); /* release caller ref */
    free(def_harness);
    pic_sub_role_free(&role);
    return 0;

fail:
    free(def_harness);
    free(sys_prompt);
    pic_sub_role_free(&role);
    return -1;
}

static void sa_append_row_json(sqlite3_str *t, sqlite3_stmt *q, int include_full, size_t offset, size_t limit) {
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
    size_t total = out_bytes_col > 0 ? (size_t)out_bytes_col : (out_txt ? strlen(out_txt) : 0);

    sqlite3_str_appendall(t, "{\"id\":");
    pic_rpc_quote(t, id ? id : "");
    sqlite3_str_appendall(t, ",\"parentSession\":");
    pic_rpc_quote(t, psess ? psess : "");
    sqlite3_str_appendall(t, ",\"harness\":");
    pic_rpc_quote(t, harness ? harness : "");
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
    sqlite3_str_appendall(t, ",\"contextMode\":");
    pic_rpc_quote(t, ctxm ? ctxm : "fresh");
    sqlite3_str_appendall(t, ",\"permissionMode\":");
    pic_rpc_quote(t, permm ? permm : "read-only");
    sqlite3_str_appendall(t, ",\"deliverMode\":");
    pic_rpc_quote(t, deliv ? deliv : "wait");
    sqlite3_str_appendall(t, ",\"state\":");
    pic_rpc_quote(t, state ? state : "");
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
    sqlite3_str_appendf(t, ",\"descendants\":%s", (desc && *desc == '[') ? desc : "[]");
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
                        ",\"turns\":%d,\"inputTokens\":%lld,\"outputTokens\":%lld,\"costUsd\":%.6f,\"hasCost\":%s,"
                        "\"createdMs\":%lld,\"updatedMs\":%lld",
                        turns, in_tok, out_tok, cost, has_cost ? "true" : "false", created, updated);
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
    " coalesce(length(CAST(output_text AS BLOB)), 0) FROM pic_subagent"

#define SA_SELECT_FULL_COLS                                                                                            \
    "SELECT id, parent_session, harness, protocol, agent_name, title, task, role_name, model, context_mode,"           \
    " permission_mode, deliver_mode, state, child_session_id, output_text, output_truncated, tool_summary,"           \
    " descendants_json, pending_perm_json, pending_ask_id, error, turns, input_tokens, output_tokens, cost_usd,"       \
    " has_cost, created_ms, updated_ms, finished_ms, coalesce(length(CAST(output_text AS BLOB)), 0) FROM pic_subagent"

char *pic_subagent_list_json(const char *db_path, const char *session, int all, char *err, size_t errcap) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    sqlite3_str *t;
    char *res, *out;
    int first = 1;
    if (!db_path || !*db_path || access(db_path, R_OK) != 0) {
        return strdup("[]");
    }
    if (sa_open_db(db_path, &s, err, errcap) != 0) {
        return NULL;
    }
    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "[");
    if (all || !session || !*session) {
        if (sqlite3_prepare_v2(s.db, SA_SELECT_LIST_COLS " ORDER BY created_ms DESC, rowid DESC LIMIT 200", -1, &q,
                               NULL) == SQLITE_OK) {
            while (sqlite3_step(q) == SQLITE_ROW) {
                if (!first) {
                    sqlite3_str_appendall(t, ",");
                }
                first = 0;
                sa_append_row_json(t, q, 0, 0, 0);
            }
        }
    } else {
        if (sqlite3_prepare_v2(
                s.db, SA_SELECT_LIST_COLS " WHERE parent_session = ?1 ORDER BY created_ms DESC, rowid DESC LIMIT 200",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, session, -1, SQLITE_STATIC);
            while (sqlite3_step(q) == SQLITE_ROW) {
                if (!first) {
                    sqlite3_str_appendall(t, ",");
                }
                first = 0;
                sa_append_row_json(t, q, 0, 0, 0);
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
    if (!id || !*id) {
        sa_errf(err, errcap, "missing subagent id");
        return NULL;
    }
    if (sa_open_db(db_path, &s, err, errcap) != 0) {
        return NULL;
    }
    t = sqlite3_str_new(NULL);
    if (sqlite3_prepare_v2(s.db, SA_SELECT_FULL_COLS " WHERE id = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            sa_append_row_json(t, q, 1, offset, limit);
            res = sqlite3_str_finish(t);
            out = res ? strdup(res) : NULL;
            sqlite3_free(res);
            t = NULL;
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

int pic_subagent_steer(const char *db_path, const char *id, const char *message, int interrupt, int wait,
                       char *state_out, size_t state_cap, char *err, size_t errcap) {
    sa_live *h;
    int target_turn = 0;
    if (!id || !*id || !message || !*message) {
        sa_errf(err, errcap, "steer requires subagent id and message");
        return -1;
    }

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
            if (sa_q_push_interrupt_locked(h, message) != 0) {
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
            if (sa_q_push_back_locked(h, message) != 0) {
                pthread_mutex_unlock(&h->mu);
                pthread_mutex_unlock(&sa_reg_mu);
                sa_release(h);
                sa_errf(err, errcap, "out of memory");
                return -1;
            }
            /* Non-interrupting queue: wait for current turn (unless cancelling for steer) + all queued turns. */
            target_turn = h->completed_turns + (h->busy && !h->cancel_for_steer ? 1 : 0) + (int)h->prompt_q_count;
        }
        pthread_cond_broadcast(&h->cmd_cond);
        if (state_out && state_cap) {
            (void)snprintf(state_out, state_cap, "running");
        }
        pthread_mutex_unlock(&h->mu);
        pthread_mutex_unlock(&sa_reg_mu);

        if (wait) {
            sa_wait_for_turn(h, target_turn);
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

    /* Cross-process steer/queue via pic_subagent_ctrl + OS-watched bell (e.g. CLI or TUI). */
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
            if (ok && sqlite3_prepare_v2(s.db, "UPDATE pic_subagent SET updated_ms = ?2 WHERE id = ?1", -1, &q,
                                         NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                sqlite3_bind_int64(q, 2, now);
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

int pic_subagent_stop(const char *db_path, const char *id, const char *action, char *state_out, size_t state_cap,
                      char *err, size_t errcap) {
    const char *act = (action && *action) ? action : "terminate";
    sa_live *h;
    int is_cancel;
    if (!id || !*id) {
        sa_errf(err, errcap, "stop requires subagent id");
        return -1;
    }
    if (strcmp(act, "cancel") != 0 && strcmp(act, "terminate") != 0) {
        sa_errf(err, errcap, "invalid stop action '%s' (expected cancel or terminate)", act);
        return -1;
    }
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

int pic_subagent_permission(const char *db_path, const char *id, const char *decision, const char *option_id,
                            const char *by, char *err, size_t errcap) {
    sa_live *h;
    const char *who = (by && *by) ? by : "rpc";
    if (!id || !*id || !decision || !*decision) {
        sa_errf(err, errcap, "permission decision requires id and decision (allow, allow_always, or deny)");
        return -1;
    }
    if (strcmp(decision, "allow") != 0 && strcmp(decision, "allow_always") != 0 && strcmp(decision, "deny") != 0) {
        sa_errf(err, errcap, "invalid decision '%s' (expected allow, allow_always, or deny)", decision);
        return -1;
    }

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

/* ---- 5 parent-operator tools --------------------------------------------------------------- */

static const char sa_agent_schema[] =
    "{\"name\":\"agent\",\"description\":\"Delegate a task to a subagent running on pic or any configured ACP harness. "
    "Supports fresh or forked context, permission modes (read-only default, ask-parent, ask-user, allow), and "
    "event-driven delivery back to this conversation (follow_up default queues reports on the main agent; steer "
    "interrupts; wait blocks).\",\"input_schema\":{\"type\":\"object\","
    "\"properties\":{"
    "\"task\":{\"type\":\"string\",\"description\":\"The task prompt for the subagent\"},"
    "\"as\":{\"type\":\"string\",\"description\":\"Optional agent definition name from .pic/agents, .claude/agents, or ~/.pic/agents\"},"
    "\"harness\":{\"type\":\"string\",\"description\":\"Optional ACP harness name (default: subagents.defaultHarness, usually 'pic')\"},"
    "\"model\":{\"type\":\"string\",\"description\":\"Optional provider/model override\"},"
    "\"thinking\":{\"type\":\"string\",\"description\":\"Optional thinking level override\"},"
    "\"context\":{\"type\":\"string\",\"enum\":[\"fresh\",\"fork\"],\"description\":\"fresh (default) or fork this conversation\"},"
    "\"permissionMode\":{\"type\":\"string\",\"enum\":[\"read-only\",\"ask-parent\",\"ask-user\",\"allow\"],"
    "\"description\":\"Subagent permission policy (default: read-only)\"},"
    "\"mode\":{\"type\":\"string\",\"enum\":[\"follow_up\",\"steer\",\"wait\"],"
    "\"description\":\"follow_up (default) returns immediately and queues reports on the main agent; steer interrupts; wait blocks for result\"},"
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

/* Verifies that subagent ID belongs to calling parent conversation SID (LLM tool boundary). */
static int sa_check_parent_owner(const char *db_path, const char *id, const char *sid, char *err, size_t errcap) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    char owner[64] = "";
    int found = 0;
    if (!id || !*id) {
        sa_errf(err, errcap, "missing subagent id");
        return -1;
    }
    if (sa_open_db(db_path, &s, err, errcap) != 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(s.db, "SELECT parent_session FROM pic_subagent WHERE id = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            found = 1;
            if (sqlite3_column_text(q, 0)) {
                (void)snprintf(owner, sizeof owner, "%s", (const char *)sqlite3_column_text(q, 0));
            }
        }
    }
    sqlite3_finalize(q);
    pic_close(&s);
    if (!found) {
        sa_errf(err, errcap, "no subagent with id %s", id);
        return -1;
    }
    if (!sid || strcmp(owner, sid) != 0) {
        sa_errf(err, errcap, "subagent %s does not belong to this conversation", id);
        return -1;
    }
    return 0;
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
        opts.as_role = as_role;
        opts.harness = harness;
        opts.model = model;
        opts.thinking = thinking;
        opts.context_mode = context;
        opts.permission_mode = pmode;
        opts.deliver_mode = dmode;
        opts.title = title;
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
            const char *eff_mode = (dmode && *dmode) ? dmode : "follow_up";
            if (strcmp(eff_mode, "wait") == 0) {
                char *out_txt = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.output')", info, NULL, NULL) : NULL;
                char *st = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.state')", info, NULL, NULL) : NULL;
                char *hm = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.hasMore')", info, NULL, NULL) : NULL;
                char *em = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.error')", info, NULL, NULL) : NULL;
                int has_more = hm && (strcmp(hm, "1") == 0 || strcmp(hm, "true") == 0);
                if (st && strcmp(st, "failed") == 0) {
                    res = sa_fmt(is_error, 1, "subagent %s failed: %s", sub_id, em && *em ? em : "unknown error");
                } else if (has_more) {
                    res = sa_fmt(is_error, 0,
                                 "[subagent %s state=%s]\n%s\n[Output truncated at 50 KB; full output saved — call "
                                 "agent_inspect(id=\"%s\", offset=%u) to read.]",
                                 sub_id, st ? st : "done", out_txt ? out_txt : "", sub_id, PIC_SUBAGENT_INLINE_CAP);
                } else {
                    res = sa_fmt(is_error, 0, "[subagent %s state=%s]\n%s", sub_id, st ? st : "done",
                                 out_txt && *out_txt ? out_txt : "(no output)");
                }
                free(out_txt);
                free(st);
                free(hm);
                free(em);
            } else {
                res = sa_fmt(is_error, 0,
                             "Started subagent %s (harness=%s, mode=%s, state=running). Reports will queue on this "
                             "conversation; use agent_inspect(id=\"%s\"), agent_steer, or agent_stop to control it.",
                             sub_id, harness && *harness ? harness : "pic", eff_mode, sub_id);
            }
            free(info);
        }
        free(task);
        free(as_role);
        free(harness);
        free(model);
        free(thinking);
        free(context);
        free(pmode);
        free(dmode);
        free(title);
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
            if (sa_check_parent_owner(hooks->journal, id, sid, err, sizeof err) != 0) {
                res = sa_fmt(is_error, 1, "%s", err);
            } else {
                char *json = pic_subagent_inspect_json(hooks->journal, id, off, lim, err, sizeof err);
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
        char st[24] = "";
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
        } else if (sa_check_parent_owner(hooks->journal, id, sid, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err);
        } else {
            if (pic_subagent_steer(hooks->journal, id, msg, intr, wait, st, sizeof st, err, sizeof err) != 0) {
                res = sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot steer subagent");
            } else if (wait) {
                char *info = pic_subagent_inspect_json(hooks->journal, id, 0, PIC_SUBAGENT_INLINE_CAP, err, sizeof err);
                char *out_txt = info ? sa_sql_text(mem, "SELECT json_extract(?1,'$.output')", info, NULL, NULL) : NULL;
                res = sa_fmt(is_error, 0, "[subagent %s %s state=%s]\n%s", id, intr ? "steered" : "queued",
                             st[0] ? st : "done", out_txt && *out_txt ? out_txt : "(no output)");
                free(out_txt);
                free(info);
            } else {
                res = sa_fmt(is_error, 0, "%s subagent %s (delivery=%s, interrupt=%s, state=%s).",
                             intr ? "Steered" : "Queued message for", id, intr ? "interrupt" : "queue",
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
        char st[24] = "";
        if (sa_check_parent_owner(hooks->journal, id, sid, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err);
        } else if (pic_subagent_stop(hooks->journal, id, act ? act : "terminate", st, sizeof st, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot stop subagent");
        } else {
            res = sa_fmt(is_error, 0, "Subagent %s %s (state=%s).", id,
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
        if (sa_check_parent_owner(hooks->journal, id, sid, err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err);
        } else if (pic_subagent_permission(hooks->journal, id, dec, opt, "agent", err, sizeof err) != 0) {
            res = sa_fmt(is_error, 1, "%s", err[0] ? err : "cannot decide subagent permission");
        } else {
            res = sa_fmt(is_error, 0, "Applied permission decision '%s' to subagent %s.", dec, id);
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

/* ---- 5 RPC commands ------------------------------------------------------------------------ */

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

static int sa_rpc_steer(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL, *msg = NULL, *deliv = NULL, *intr_s = NULL;
    int intr = 1, rc = -1;
    char st[24] = "";
    sqlite3_str *t;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_rpc_subagent_id(mem, c->line);
        msg = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.message') WHEN 'text' THEN json_extract(?1,'$.message') END",
                          c->line, NULL, NULL);
        deliv = sa_sql_text(
            mem, "SELECT CASE json_type(?1,'$.delivery') WHEN 'text' THEN json_extract(?1,'$.delivery') END", c->line,
            NULL, NULL);
        intr_s = sa_sql_text(mem, "SELECT json_extract(?1,'$.interrupt')", c->line, NULL, NULL);
        sqlite3_close(mem);
    }
    if (deliv && *deliv) {
        if (strcmp(deliv, "queue") == 0) {
            intr = 0;
        } else if (strcmp(deliv, "interrupt") == 0) {
            intr = 1;
        } else {
            sa_errf(c->err, sizeof c->err, "invalid delivery '%s' (expected queue or interrupt)", deliv);
            free(id);
            free(msg);
            free(deliv);
            free(intr_s);
            return -1;
        }
    } else if (intr_s && (strcmp(intr_s, "0") == 0 || strcmp(intr_s, "false") == 0)) {
        intr = 0;
    }
    rc = pic_subagent_steer(c->db, id, msg, intr, 0, st, sizeof st, c->err, sizeof c->err);
    if (rc == 0) {
        char *res;
        t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, id);
        sqlite3_str_appendall(t, ",\"queued\":true,\"delivery\":");
        pic_rpc_quote(t, intr ? "interrupt" : "queue");
        sqlite3_str_appendall(t, ",\"state\":");
        pic_rpc_quote(t, st[0] ? st : "running");
        sqlite3_str_appendall(t, "}");
        res = sqlite3_str_finish(t);
        c->data = res ? strdup(res) : NULL;
        sqlite3_free(res);
    }
    free(id);
    free(msg);
    free(deliv);
    free(intr_s);
    return rc == 0 && c->data ? 0 : -1;
}

static int sa_rpc_stop(pic_rpc_call *c) {
    sqlite3 *mem = NULL;
    char *id = NULL, *act = NULL;
    char st[24] = "";
    int rc;
    sqlite3_str *t;
    if (c->line && sqlite3_open(":memory:", &mem) == SQLITE_OK) {
        id = sa_rpc_subagent_id(mem, c->line);
        act = sa_sql_text(mem, "SELECT CASE json_type(?1,'$.action') WHEN 'text' THEN json_extract(?1,'$.action') END",
                          c->line, NULL, NULL);
        sqlite3_close(mem);
    }
    rc = pic_subagent_stop(c->db, id, act ? act : "terminate", st, sizeof st, c->err, sizeof c->err);
    if (rc == 0) {
        char *res;
        t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, id);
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
    int rc;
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
    rc = pic_subagent_permission(c->db, id, dec, opt, by ? by : "rpc", c->err, sizeof c->err);
    if (rc == 0) {
        char *res;
        t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"id\":");
        pic_rpc_quote(t, id);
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
