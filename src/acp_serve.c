/* pic acp (acp_serve.h): ACP v1 JSON-RPC 2.0 server over stdio.
 * stdout carries strictly single-line JSON-RPC 2.0 messages; any other writes to fd 1 are
 * redirected to stderr at startup. Each session/prompt runs on a worker thread while the main
 * thread continues reading stdin for session/cancel notifications, permission responses, and EOF. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "acp_serve.h"
#include "acp_wire.h"
#include "ask.h"
#include "endpoints.h"
#include "events.h"
#include "help.h"
#include "image.h"
#include "model.h"
#include "models.h"
#include "net.h"
#include "perm.h"
#include "platform.h"
#include "sqlite3.h"
#include "subagent.h"
#include "toolpar.h"
#include "userdb.h"

#define ASV_LINE_CAP (32u << 20)
#define ASV_SESSIONS_MAX 64
#define ASV_PERMS_MAX 16

/* ---- bounded non-buffering line reader over STDIN_FILENO with wake_fd ---------------------- */

typedef struct {
    int fd;
    char rbuf[8192];
    size_t rpos;
    size_t rlen;
    char *lbuf;
    size_t llen;
    size_t lcap;
    int oversized;
    int has_nul;
    int eof;
} asv_reader;

static void asv_reader_init(asv_reader *r, int fd) {
    memset(r, 0, sizeof *r);
    r->fd = fd;
}

static void asv_reader_free(asv_reader *r) {
    free(r->lbuf);
    r->lbuf = NULL;
    r->llen = 0;
    r->lcap = 0;
}

static int asv_reader_push(asv_reader *r, char c) {
    if (c == '\0') {
        r->has_nul = 1;
        return 0;
    }
    if (r->oversized) {
        return 0;
    }
    if (r->llen >= ASV_LINE_CAP) {
        r->oversized = 1;
        r->llen = 0;
        return 0;
    }
    if (r->llen + 2 > r->lcap) {
        size_t ncap = r->lcap ? r->lcap * 2 : 1024;
        if (ncap > ASV_LINE_CAP + 2) {
            ncap = ASV_LINE_CAP + 2;
        }
        char *nb = realloc(r->lbuf, ncap);
        if (!nb) {
            return -1;
        }
        r->lbuf = nb;
        r->lcap = ncap;
    }
    r->lbuf[r->llen++] = c;
    return 0;
}

/* Reads one line up to ASV_LINE_CAP bytes. Returns:
 *   1: complete line in *line_out (malloc'd, NUL-terminated, CR/LF stripped) or *bad_line != 0
 *      (*bad_line == 1: exceeds cap; *bad_line == 2: contained raw NUL byte)
 *   0: wake_fd became readable (*woke_out = 1)
 *  -1: EOF or fatal read/OOM error */
static int asv_read_line(asv_reader *r, int wake_fd, char **line_out, int *woke_out, int *bad_line) {
    *line_out = NULL;
    if (woke_out) {
        *woke_out = 0;
    }
    if (bad_line) {
        *bad_line = 0;
    }
    for (;;) {
        while (r->rpos < r->rlen) {
            char c = r->rbuf[r->rpos++];
            if (c == '\n') {
                if (r->oversized || r->has_nul) {
                    int why = r->oversized ? 1 : 2;
                    r->oversized = 0;
                    r->has_nul = 0;
                    r->llen = 0;
                    if (bad_line) {
                        *bad_line = why;
                    }
                    return 1;
                }
                while (r->llen > 0 && r->lbuf[r->llen - 1] == '\r') {
                    r->llen--;
                }
                char *out = malloc(r->llen + 1);
                if (!out) {
                    return -1;
                }
                if (r->llen > 0) {
                    memcpy(out, r->lbuf, r->llen);
                }
                out[r->llen] = '\0';
                r->llen = 0;
                *line_out = out;
                return 1;
            }
            if (asv_reader_push(r, c) != 0) {
                return -1;
            }
        }
        if (r->eof) {
            if (r->oversized || r->has_nul) {
                int why = r->oversized ? 1 : 2;
                r->oversized = 0;
                r->has_nul = 0;
                r->llen = 0;
                if (bad_line) {
                    *bad_line = why;
                }
                return 1;
            }
            if (r->llen > 0) {
                while (r->llen > 0 && r->lbuf[r->llen - 1] == '\r') {
                    r->llen--;
                }
                char *out = malloc(r->llen + 1);
                if (!out) {
                    return -1;
                }
                memcpy(out, r->lbuf, r->llen);
                out[r->llen] = '\0';
                r->llen = 0;
                *line_out = out;
                return 1;
            }
            return -1;
        }
        {
            struct pollfd pfds[2];
            nfds_t nfds = 1;
            int prc;
            pfds[0].fd = r->fd;
            pfds[0].events = POLLIN;
            pfds[0].revents = 0;
            if (wake_fd >= 0) {
                pfds[1].fd = wake_fd;
                pfds[1].events = POLLIN;
                pfds[1].revents = 0;
                nfds = 2;
            }
            prc = poll(pfds, nfds, -1);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }
            if (wake_fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
                if (woke_out) {
                    *woke_out = 1;
                }
                return 0;
            }
            if (pfds[0].revents & POLLNVAL) {
                r->eof = 1;
                continue;
            }
            if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = read(r->fd, r->rbuf, sizeof r->rbuf);
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    r->eof = 1;
                } else if (n == 0) {
                    r->eof = 1;
                } else {
                    r->rpos = 0;
                    r->rlen = (size_t)n;
                }
            }
        }
    }
}

/* ---- SQLite JSON helpers (each thread uses its own :memory: sqlite3 handle) ---------------- */

static char *asv_text(sqlite3 *db, const char *sql, const char *a, const char *b, const char *c) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    const char *args[3] = {a, b, c};
    if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
        int n = sqlite3_bind_parameter_count(q);
        for (int i = 0; i < n && i < 3; i++) {
            if (args[i]) {
                sqlite3_bind_text(q, i + 1, args[i], -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, i + 1);
            }
        }
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

static long long asv_int(sqlite3 *db, const char *sql, const char *a, long long dflt) {
    char *s = asv_text(db, sql, a, NULL, NULL);
    long long v = s ? strtoll(s, NULL, 10) : dflt;
    free(s);
    return v;
}

static int asv_double(sqlite3 *db, const char *sql, const char *a, double *out) {
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, a, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW &&
            (sqlite3_column_type(q, 0) == SQLITE_FLOAT || sqlite3_column_type(q, 0) == SQLITE_INTEGER)) {
            double v = sqlite3_column_double(q, 0);
            if (isfinite(v)) {
                *out = v;
                found = 1;
            }
        }
    }
    sqlite3_finalize(q);
    return found;
}

static const char *asv_tool_kind(const char *tool) {
    if (!tool) {
        return "other";
    }
    if (strcmp(tool, "read") == 0 || strcmp(tool, "grep") == 0 || strcmp(tool, "find") == 0 || strcmp(tool, "ls") == 0) {
        return "read";
    }
    if (strcmp(tool, "write") == 0 || strcmp(tool, "edit") == 0) {
        return "edit";
    }
    if (strcmp(tool, "bash") == 0) {
        return "execute";
    }
    if (strcmp(tool, "web_fetch") == 0 || strcmp(tool, "web_search") == 0) {
        return "fetch";
    }
    return "other";
}

/* ---- server state -------------------------------------------------------------------------- */

typedef struct {
    int used;
    char id[64];
    char cwd[PATH_MAX];
    char db_path[PATH_MAX];
    char model[200];
    char thinking[32];
    long max_requests;
    char *sys_replace;
    char *sys_append;
} asv_session;

typedef struct {
    int used;
    int sub; /* a subagent's ask: it can outlive the turn, so a new prompt keeps it */
    char rpc_id[64];
    char ask_id[PIC_ASK_ID_LEN + 1];
    char session_id[64];
    char db_path[PATH_MAX];
} asv_pending_perm;

typedef struct asv_line_node {
    char *line;
    struct asv_line_node *next;
} asv_line_node;

typedef struct asv_worker asv_worker;

typedef struct {
    const pic_acp_serve_opts *opts;
    FILE *out;
    pthread_mutex_t out_mu;
    pthread_mutex_t state_mu;
    sqlite3 *db; /* main-thread :memory: JSON helper DB */
    asv_session sessions[ASV_SESSIONS_MAX];
    asv_pending_perm perms[ASV_PERMS_MAX];
    long long next_perm_id;
    long long next_req_seq;
    int initialized;
    int prompt_active;
    char active_session[64];
    asv_worker *active_worker;
    int cancel_requested;
    int closing;
    asv_line_node *q_head;
    asv_line_node *q_tail;
} asv_server;

/* Forgets the turn's tool permission requests; a subagent's stay pending. Called with state_mu. */
static void asv_perms_drop_turn(asv_server *srv) {
    for (size_t i = 0; i < ASV_PERMS_MAX; i++) {
        if (!srv->perms[i].sub) {
            memset(&srv->perms[i], 0, sizeof srv->perms[i]);
        }
    }
}

/* Forgets pending permission requests for a closed session. Called with state_mu. */
static void asv_perms_drop_session(asv_server *srv, const char *sid) {
    if (!sid || !*sid) {
        return;
    }
    for (size_t i = 0; i < ASV_PERMS_MAX; i++) {
        if (srv->perms[i].used && strcmp(srv->perms[i].session_id, sid) == 0) {
            memset(&srv->perms[i], 0, sizeof srv->perms[i]);
        }
    }
}

/* Reclaims subagent permission slots whose durable asks were settled elsewhere (or expired).
 * Must NOT be called with state_mu held. */
static void asv_perms_reap_settled(asv_server *srv) {
    typedef struct {
        char rpc_id[64];
        char ask_id[PIC_ASK_ID_LEN + 1];
        char db_path[PATH_MAX];
        int settled;
    } asv_perm_probe;
    asv_perm_probe *pending = calloc(ASV_PERMS_MAX, sizeof *pending);
    size_t n = 0;
    if (!pending) {
        return;
    }
    pthread_mutex_lock(&srv->state_mu);
    for (size_t i = 0; i < ASV_PERMS_MAX; i++) {
        if (srv->perms[i].used && srv->perms[i].sub) {
            (void)snprintf(pending[n].rpc_id, sizeof pending[n].rpc_id, "%s", srv->perms[i].rpc_id);
            (void)snprintf(pending[n].ask_id, sizeof pending[n].ask_id, "%s", srv->perms[i].ask_id);
            (void)snprintf(pending[n].db_path, sizeof pending[n].db_path, "%s", srv->perms[i].db_path);
            n++;
        }
    }
    pthread_mutex_unlock(&srv->state_mu);
    if (n == 0) {
        free(pending);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        pic_store ps;
        char st[32] = "";
        if (pending[i].db_path[0]) {
            if (pic_open_narrow(&ps, pending[i].db_path) == 0 &&
                pic_ask_state(&ps, pending[i].ask_id, st, sizeof st, NULL) == 0 && strcmp(st, "open") != 0) {
                pending[i].settled = 1;
            }
            pic_close(&ps);
        }
    }
    pthread_mutex_lock(&srv->state_mu);
    for (size_t i = 0; i < n; i++) {
        if (!pending[i].settled) {
            continue;
        }
        for (size_t j = 0; j < ASV_PERMS_MAX; j++) {
            if (srv->perms[j].used && srv->perms[j].sub && strcmp(srv->perms[j].rpc_id, pending[i].rpc_id) == 0) {
                memset(&srv->perms[j], 0, sizeof srv->perms[j]);
                break;
            }
        }
    }
    pthread_mutex_unlock(&srv->state_mu);
    free(pending);
}

static void asv_session_clear(asv_session *s) {
    free(s->sys_replace);
    free(s->sys_append);
    memset(s, 0, sizeof *s);
}

static asv_session *asv_session_find(asv_server *srv, const char *sid) {
    if (!sid || !*sid) {
        return NULL;
    }
    for (size_t i = 0; i < ASV_SESSIONS_MAX; i++) {
        if (srv->sessions[i].used && strcmp(srv->sessions[i].id, sid) == 0) {
            return &srv->sessions[i];
        }
    }
    return NULL;
}

static int asv_session_has_free(const asv_server *srv) {
    for (size_t i = 0; i < ASV_SESSIONS_MAX; i++) {
        if (!srv->sessions[i].used) {
            return 1;
        }
    }
    return 0;
}

static asv_session *asv_session_alloc(asv_server *srv) {
    for (size_t i = 0; i < ASV_SESSIONS_MAX; i++) {
        if (!srv->sessions[i].used) {
            memset(&srv->sessions[i], 0, sizeof srv->sessions[i]);
            srv->sessions[i].used = 1;
            return &srv->sessions[i];
        }
    }
    return NULL;
}

static void asv_queue_push(asv_server *srv, char *line) {
    asv_line_node *n = malloc(sizeof *n);
    if (!n) {
        free(line);
        return;
    }
    n->line = line;
    n->next = NULL;
    if (srv->q_tail) {
        srv->q_tail->next = n;
    } else {
        srv->q_head = n;
    }
    srv->q_tail = n;
}

static char *asv_queue_pop(asv_server *srv) {
    asv_line_node *n = srv->q_head;
    char *line;
    if (!n) {
        return NULL;
    }
    srv->q_head = n->next;
    if (!srv->q_head) {
        srv->q_tail = NULL;
    }
    line = n->line;
    free(n);
    return line;
}

static void asv_send_raw(asv_server *srv, const char *json) {
    if (!json || !*json) {
        return;
    }
    pthread_mutex_lock(&srv->out_mu);
    fputs(json, srv->out);
    fputc('\n', srv->out);
    fflush(srv->out);
    pthread_mutex_unlock(&srv->out_mu);
}

static void asv_send_error(asv_server *srv, sqlite3 *db, const char *id_json, int code, const char *msg) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT json_object('jsonrpc', '2.0', 'id', CASE WHEN ?1 IS NOT NULL THEN json(?1) ELSE NULL END,"
            " 'error', json_object('code', ?2, 'message', ?3))",
            -1, &q, NULL) == SQLITE_OK) {
        if (id_json) {
            sqlite3_bind_text(q, 1, id_json, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 1);
        }
        sqlite3_bind_int(q, 2, code);
        sqlite3_bind_text(q, 3, msg ? msg : "error", -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    if (out) {
        asv_send_raw(srv, out);
        free(out);
    } else {
        asv_send_raw(srv, "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}");
    }
}

static void asv_send_result(asv_server *srv, sqlite3 *db, const char *id_json, const char *result_json) {
    char *out = asv_text(db,
                         "SELECT json_object('jsonrpc', '2.0', 'id', json(?1), 'result', json(?2))",
                         id_json, result_json ? result_json : "{}", NULL);
    if (out) {
        asv_send_raw(srv, out);
        free(out);
    } else {
        asv_send_error(srv, db, id_json, -32603, "Internal error");
    }
}

static int asv_open_store(const pic_acp_serve_opts *opts, pic_store *s, const char *db_path) {
    int rc = opts->open_store ? opts->open_store(s, db_path) : pic_open(s, db_path);
    /* pic acp manages permission modes per session in session/new, never overriding on admit. */
    s->permission_set = NULL;
    s->permission_default = NULL;
    return rc;
}

/* Canonicalizes an existing file or a not-yet-created file whose parent directory exists. */
static int asv_canonical_file(const char *path, char *out, size_t cap) {
    char tmp[PATH_MAX], parent_real[PATH_MAX];
    char *slash;
    const char *leaf;
    struct stat st;
    int n;
    if (!path || !*path || strlen(path) >= sizeof tmp) {
        return -1;
    }
    if (realpath(path, tmp)) {
        if (strlen(tmp) >= cap) {
            return -1;
        }
        (void)snprintf(out, cap, "%s", tmp);
        return 0;
    }
    (void)snprintf(tmp, sizeof tmp, "%s", path);
    slash = strrchr(tmp, '/');
    if (!slash) {
        if (!realpath(".", parent_real)) {
            return -1;
        }
        leaf = tmp;
    } else {
        leaf = slash + 1;
        if (slash == tmp) {
            (void)snprintf(parent_real, sizeof parent_real, "/");
        } else {
            *slash = '\0';
            if (!realpath(tmp, parent_real)) {
                return -1;
            }
        }
    }
    if (!*leaf || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        return -1;
    }
    n = snprintf(out, cap, "%s/%s", strcmp(parent_real, "/") == 0 ? "" : parent_real, leaf);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    if (lstat(out, &st) == 0 && S_ISLNK(st.st_mode)) {
        return -1;
    }
    return 0;
}

/* 1 when PATH names pic's user database (~/.pic/pic.sqlite), even via ./ or before creation. */
static int asv_is_userdb_path(const char *path) {
    char udb[PATH_MAX], cand_c[PATH_MAX], udb_c[PATH_MAX];
    if (!path || !*path) {
        return 0;
    }
    if (pic_userdb_is(path)) {
        return 1;
    }
    if (pic_userdb_path(udb, sizeof udb) != 0) {
        return 0;
    }
    if (asv_canonical_file(path, cand_c, sizeof cand_c) != 0) {
        return 0;
    }
    if (asv_canonical_file(udb, udb_c, sizeof udb_c) == 0) {
        return strcmp(cand_c, udb_c) == 0;
    }
    /* ~/.pic does not exist yet: canonicalize $HOME and compare against HOME/.pic/pic.sqlite. */
    {
        char home_dir[PATH_MAX], home_real[PATH_MAX], expect_u[PATH_MAX];
        char *slash = strrchr(udb, '/');
        if (slash && slash > udb) {
            size_t plen = (size_t)(slash - udb);
            if (plen >= 5 && strncmp(udb + plen - 5, "/.pic", 5) == 0) {
                size_t hlen = plen - 5;
                if (hlen > 0 && hlen < sizeof home_dir) {
                    memcpy(home_dir, udb, hlen);
                    home_dir[hlen] = '\0';
                    if (realpath(home_dir, home_real) &&
                        snprintf(expect_u, sizeof expect_u, "%s/.pic/pic.sqlite", home_real) < (int)sizeof expect_u) {
                        return strcmp(cand_c, expect_u) == 0;
                    }
                }
            }
        }
    }
    return 0;
}

static int asv_resolve_db(const pic_acp_serve_opts *opts, const char *cwd, const char *meta_db, int create_dir,
                          char *out, size_t cap, char *err, size_t errcap) {
    if (meta_db && *meta_db) {
        for (const unsigned char *p = (const unsigned char *)meta_db; *p; p++) {
            if (*p < 0x20 || *p == 0x7f) {
                (void)snprintf(err, errcap, "_meta.pic.db contains a control character");
                return -1;
            }
        }
        if (strcmp(meta_db, ":memory:") == 0 || strncmp(meta_db, "file:", 5) == 0) {
            (void)snprintf(err, errcap, "_meta.pic.db must be a filesystem path");
            return -1;
        }
        if (opts->db_explicit && opts->db_path && opts->db_path[0]) {
            char pin_c[PATH_MAX], req_c[PATH_MAX];
            if (asv_canonical_file(opts->db_path, pin_c, sizeof pin_c) != 0 ||
                asv_canonical_file(meta_db, req_c, sizeof req_c) != 0 || strcmp(pin_c, req_c) != 0) {
                (void)snprintf(err, errcap, "_meta.pic.db cannot override explicit --db");
                return -1;
            }
            (void)snprintf(out, cap, "%s", opts->db_path);
            return 0;
        }
        {
            char cand[PATH_MAX];
            const char *root = cwd && *cwd ? cwd : opts->workspace;
            if (pic_acp_path_in_workspace(root, meta_db, 1, cand, sizeof cand, err, errcap) != 0) {
                return -1;
            }
            if (asv_is_userdb_path(cand)) {
                (void)snprintf(err, errcap, "_meta.pic.db cannot name pic's user database");
                return -1;
            }
            if (strlen(cand) >= cap) {
                (void)snprintf(err, errcap, "_meta.pic.db path is too long");
                return -1;
            }
            (void)snprintf(out, cap, "%s", cand);
            return 0;
        }
    }
    if (opts->db_explicit && opts->db_path && opts->db_path[0]) {
        (void)snprintf(out, cap, "%s", opts->db_path);
        return 0;
    }
    if (!create_dir) {
        const char *dir = cwd && *cwd ? cwd : opts->workspace;
        if (!dir || !*dir || snprintf(out, cap, "%s/.pic/journal.sqlite", dir) >= (int)cap) {
            (void)snprintf(err, errcap, "no journal path available");
            return -1;
        }
        return 0;
    }
    if (cwd && *cwd && opts->default_db) {
        if (opts->default_db(cwd, out, cap) != 0) {
            (void)snprintf(err, errcap, "cannot prepare journal directory under %s", cwd);
            return -1;
        }
        return 0;
    }
    if (opts->db_path && opts->db_path[0]) {
        (void)snprintf(out, cap, "%s", opts->db_path);
        return 0;
    }
    (void)snprintf(err, errcap, "no journal path available");
    return -1;
}

/* ---- prompt worker & live event / permission translation ----------------------------------- */

struct asv_worker {
    asv_server *srv;
    const asv_session *sess;
    char *prompt_text;
    pic_image *images;
    size_t nimages;
    int done_fd;
    sqlite3 *json_db; /* worker-thread :memory: sqlite3 handle */
    pic_store *store; /* valid while pic_run executes */
    int saw_text_delta;
    int saw_thinking_delta;
    long long input_tokens;
    long long output_tokens;
    double cost_usd;
    int has_cost;
    char last_msg_stop[32];
    int agent_cancelled;
    char agent_stop_reason[32];
    int run_rc;
    char err[PIC_ERR_CAP];
};

static void asv_emit_chunk(asv_worker *w, const char *update_kind, const char *text) {
    char *msg;
    if (!text || !*text) {
        return;
    }
    msg = asv_text(w->json_db,
                   "SELECT json_object('jsonrpc', '2.0', 'method', 'session/update', 'params',"
                   " json_object('sessionId', ?1, 'update',"
                   "   json_object('sessionUpdate', ?2, 'content', json_object('type', 'text', 'text', ?3))))",
                   w->sess->id, update_kind, text);
    if (msg) {
        asv_send_raw(w->srv, msg);
        free(msg);
    }
}

static void asv_on_event(void *ctx, const char *json) {
    asv_worker *w = ctx;
    char *type;
    if (!w || !w->json_db || !json || !*json) {
        return;
    }
    type = asv_text(w->json_db, "SELECT json_extract(?1, '$.type') WHERE json_valid(?1)", json, NULL, NULL);
    if (!type) {
        return;
    }
    if (strcmp(type, "turn_start") == 0 || strcmp(type, "message_start") == 0) {
        w->saw_text_delta = 0;
        w->saw_thinking_delta = 0;
    } else if (strcmp(type, "message_update") == 0) {
        char *ev = asv_text(w->json_db, "SELECT json_extract(?1, '$.assistantMessageEvent.type')", json, NULL, NULL);
        char *delta = asv_text(w->json_db, "SELECT json_extract(?1, '$.assistantMessageEvent.delta')", json, NULL, NULL);
        if (ev && delta && *delta) {
            if (strcmp(ev, "text_delta") == 0) {
                w->saw_text_delta = 1;
                asv_emit_chunk(w, "agent_message_chunk", delta);
            } else if (strcmp(ev, "thinking_delta") == 0) {
                w->saw_thinking_delta = 1;
                asv_emit_chunk(w, "agent_thought_chunk", delta);
            }
        }
        free(ev);
        free(delta);
    } else if (strcmp(type, "message_end") == 0) {
        char *role = asv_text(w->json_db, "SELECT json_extract(?1, '$.message.role')", json, NULL, NULL);
        if (role && strcmp(role, "assistant") == 0) {
            sqlite3_stmt *q = NULL;
            if (!w->saw_text_delta || !w->saw_thinking_delta) {
                if (sqlite3_prepare_v2(
                        w->json_db,
                        "SELECT json_extract(value, '$.type'), json_extract(value, '$.text'),"
                        " json_extract(value, '$.thinking') FROM json_each(?1, '$.message.content')",
                        -1, &q, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(q, 1, json, -1, SQLITE_STATIC);
                    while (sqlite3_step(q) == SQLITE_ROW) {
                        const char *btype = (const char *)sqlite3_column_text(q, 0);
                        const char *btext = (const char *)sqlite3_column_text(q, 1);
                        const char *bthink = (const char *)sqlite3_column_text(q, 2);
                        if (!w->saw_thinking_delta && btype && strcmp(btype, "thinking") == 0 && bthink && *bthink) {
                            asv_emit_chunk(w, "agent_thought_chunk", bthink);
                        } else if (!w->saw_text_delta && btype && strcmp(btype, "text") == 0 && btext && *btext) {
                            asv_emit_chunk(w, "agent_message_chunk", btext);
                        }
                    }
                }
                sqlite3_finalize(q);
            }
            {
                long long in_tok = asv_int(w->json_db, "SELECT coalesce(json_extract(?1, '$.message.usage.input'), 0)",
                                           json, 0);
                long long out_tok = asv_int(w->json_db, "SELECT coalesce(json_extract(?1, '$.message.usage.output'), 0)",
                                            json, 0);
                double cost = 0.0;
                if (in_tok > 0) {
                    w->input_tokens += in_tok;
                }
                if (out_tok > 0) {
                    w->output_tokens += out_tok;
                }
                if (asv_double(w->json_db, "SELECT json_extract(?1, '$.message.usage.cost.total')", json, &cost)) {
                    w->cost_usd += cost;
                    w->has_cost = 1;
                }
            }
            {
                char *sr = asv_text(w->json_db, "SELECT json_extract(?1, '$.message.stopReason')", json, NULL, NULL);
                if (sr && *sr) {
                    (void)snprintf(w->last_msg_stop, sizeof w->last_msg_stop, "%s", sr);
                }
                free(sr);
            }
            w->saw_text_delta = 0;
            w->saw_thinking_delta = 0;
        }
        free(role);
    } else if (strcmp(type, "tool_execution_start") == 0) {
        char *cid = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.toolCallId'), '')", json, NULL, NULL);
        char *tname = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.toolName'), '')", json, NULL, NULL);
        char *args = asv_text(w->json_db, "SELECT coalesce(json(json_extract(?1, '$.args')), '{}')", json, NULL, NULL);
        sqlite3_stmt *q = NULL;
        char *msg = NULL;
        if (sqlite3_prepare_v2(
                w->json_db,
                "SELECT json_object('jsonrpc', '2.0', 'method', 'session/update', 'params',"
                " json_object('sessionId', ?1, 'update',"
                "   json_object('sessionUpdate', 'tool_call', 'toolCallId', ?2, 'title', ?3,"
                "               'kind', ?4, 'status', 'in_progress', 'rawInput', json(?5))))",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, w->sess->id, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, cid ? cid : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 3, tname ? tname : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 4, asv_tool_kind(tname), -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 5, args ? args : "{}", -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                msg = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        if (msg) {
            asv_send_raw(w->srv, msg);
            free(msg);
        }
        free(cid);
        free(tname);
        free(args);
    } else if (strcmp(type, "tool_execution_update") == 0) {
        char *cid = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.toolCallId'), '')", json, NULL, NULL);
        char *tname = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.toolName'), '')", json, NULL, NULL);
        char *txt = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.partialResult.content[0].text'), '')",
                             json, NULL, NULL);
        sqlite3_stmt *q = NULL;
        char *msg = NULL;
        if (sqlite3_prepare_v2(
                w->json_db,
                "SELECT json_object('jsonrpc', '2.0', 'method', 'session/update', 'params',"
                " json_object('sessionId', ?1, 'update',"
                "   json_object('sessionUpdate', 'tool_call_update', 'toolCallId', ?2, 'title', ?3,"
                "               'status', 'in_progress',"
                "               'content', json_array(json_object('type', 'content',"
                "                 'content', json_object('type', 'text', 'text', ?4))))))",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, w->sess->id, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, cid ? cid : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 3, tname ? tname : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 4, txt ? txt : "", -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                msg = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        if (msg) {
            asv_send_raw(w->srv, msg);
            free(msg);
        }
        free(cid);
        free(tname);
        free(txt);
    } else if (strcmp(type, "tool_execution_end") == 0) {
        char *cid = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.toolCallId'), '')", json, NULL, NULL);
        char *tname = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.toolName'), '')", json, NULL, NULL);
        char *txt = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.result.content[0].text'), '')", json, NULL,
                             NULL);
        int is_err = asv_int(w->json_db, "SELECT coalesce(json_extract(?1, '$.isError'), 0)", json, 0) != 0;
        sqlite3_stmt *q = NULL;
        char *msg = NULL;
        if (sqlite3_prepare_v2(
                w->json_db,
                "SELECT json_object('jsonrpc', '2.0', 'method', 'session/update', 'params',"
                " json_object('sessionId', ?1, 'update',"
                "   json_object('sessionUpdate', 'tool_call_update', 'toolCallId', ?2, 'title', ?3,"
                "               'status', ?4,"
                "               'content', json_array(json_object('type', 'content',"
                "                 'content', json_object('type', 'text', 'text', ?5))))))",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, w->sess->id, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, cid ? cid : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 3, tname ? tname : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 4, is_err ? "failed" : "completed", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 5, txt ? txt : "", -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                msg = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        if (msg) {
            asv_send_raw(w->srv, msg);
            free(msg);
        }
        free(cid);
        free(tname);
        free(txt);
    } else if (strcmp(type, "agent_end") == 0) {
        char *st = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.status'), '')", json, NULL, NULL);
        char *sr = asv_text(w->json_db, "SELECT coalesce(json_extract(?1, '$.stopReason'), '')", json, NULL, NULL);
        if (st && strcmp(st, "cancelled") == 0) {
            w->agent_cancelled = 1;
        }
        if (sr && *sr) {
            (void)snprintf(w->agent_stop_reason, sizeof w->agent_stop_reason, "%s", sr);
        }
        free(st);
        free(sr);
    }
    free(type);
}

/* A subagent's permission ask (key "subperm:") goes to the client as session/request_permission,
 * like a tool's. A steered subagent outlives the turn that started it, so its ask can open while
 * no prompt runs: the server keeps pic_ask_on_open hooked for its whole lifetime. With no free
 * slot the ask stays open for pic's other surfaces rather than being denied. */
static void asv_forward_subperm(asv_server *srv, const char *ask_id, const pic_ask_new *a) {
    char rpc_id[64] = "", sid[64] = "", sdb[PATH_MAX];
    char *msg = NULL;
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    int stored = 0;
    if (!srv || !ask_id || !*ask_id || !a || !a->key || strncmp(a->key, "subperm:", 8) != 0 || !a->session) {
        return;
    }
    for (int attempt = 0; attempt < 2 && !stored; attempt++) {
        int found_sess = 0;
        pthread_mutex_lock(&srv->state_mu);
        if (!srv->closing) {
            for (size_t i = 0; i < ASV_SESSIONS_MAX; i++) {
                if (srv->sessions[i].used && strcmp(srv->sessions[i].id, a->session) == 0) {
                    found_sess = 1;
                    (void)snprintf(sid, sizeof sid, "%s", srv->sessions[i].id);
                    /* Stage through a local so gcc's -Wrestrict does not see srv->sessions and
                     * srv->perms as potentially overlapping inside the same struct pointer. */
                    (void)snprintf(sdb, sizeof sdb, "%s", srv->sessions[i].db_path);
                    for (size_t j = 0; j < ASV_PERMS_MAX; j++) {
                        if (!srv->perms[j].used) {
                            (void)snprintf(rpc_id, sizeof rpc_id, "perm-%lld", ++srv->next_perm_id);
                            srv->perms[j].used = 1;
                            srv->perms[j].sub = 1;
                            (void)snprintf(srv->perms[j].rpc_id, sizeof srv->perms[j].rpc_id, "%s", rpc_id);
                            (void)snprintf(srv->perms[j].ask_id, sizeof srv->perms[j].ask_id, "%s", ask_id);
                            (void)snprintf(srv->perms[j].session_id, sizeof srv->perms[j].session_id, "%s", sid);
                            (void)snprintf(srv->perms[j].db_path, sizeof srv->perms[j].db_path, "%s", sdb);
                            stored = 1;
                            break;
                        }
                    }
                    break;
                }
            }
        }
        pthread_mutex_unlock(&srv->state_mu);
        if (!found_sess || stored || attempt > 0) {
            break;
        }
        asv_perms_reap_settled(srv);
    }
    if (!stored) {
        return;
    }
    if (sqlite3_open(":memory:", &db) == SQLITE_OK &&
        sqlite3_prepare_v2(
            db,
            "SELECT json_object('jsonrpc', '2.0', 'id', ?1, 'method', 'session/request_permission',"
            " 'params', json_object('sessionId', ?2,"
            "   'toolCall', json_object('toolCallId', ?3, 'title', ?4, 'kind', 'other'),"
            "   'options', json_array("
            "     json_object('optionId', 'allow_once', 'name', 'Allow', 'kind', 'allow_once'),"
            "     json_object('optionId', 'allow_always', 'name', 'Allow for this conversation', 'kind', 'allow_always'),"
            "     json_object('optionId', 'reject_once', 'name', 'Deny', 'kind', 'reject_once'))))",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, rpc_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, sid, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, ask_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 4, a->title && *a->title ? a->title : "Allow the subagent's request?", -1,
                          SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            msg = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    if (msg) {
        int still_live = 0;
        pthread_mutex_lock(&srv->state_mu);
        if (!srv->closing) {
            for (size_t j = 0; j < ASV_PERMS_MAX; j++) {
                if (srv->perms[j].used && strcmp(srv->perms[j].rpc_id, rpc_id) == 0) {
                    still_live = 1;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&srv->state_mu);
        if (still_live) {
            asv_send_raw(srv, msg);
        }
        free(msg);
    } else {
        pthread_mutex_lock(&srv->state_mu);
        for (size_t j = 0; j < ASV_PERMS_MAX; j++) {
            if (srv->perms[j].used && strcmp(srv->perms[j].rpc_id, rpc_id) == 0) {
                memset(&srv->perms[j], 0, sizeof srv->perms[j]);
                break;
            }
        }
        pthread_mutex_unlock(&srv->state_mu);
    }
}

static void asv_on_ask_open(void *ctx, const char *ask_id, const pic_ask_new *a) {
    asv_server *srv = ctx;
    asv_worker *w = NULL;
    char rpc_id[64] = "", *call_id = NULL, *tool = NULL, *input = NULL, *msg = NULL;
    sqlite3_stmt *q = NULL;
    int stored = 0, cancelled = 0;
    if (!srv || !ask_id || !*ask_id || !a || !a->key) {
        return;
    }
    if (strncmp(a->key, "subperm:", 8) == 0) {
        asv_forward_subperm(srv, ask_id, a);
        return;
    }
    if (strncmp(a->key, "perm:", 5) != 0) {
        return;
    }
    pthread_mutex_lock(&srv->state_mu);
    w = srv->active_worker;
    pthread_mutex_unlock(&srv->state_mu);
    if (!w || !a->session || strcmp(a->session, w->sess->id) != 0) {
        return;
    }
    if (w->store && w->store->db) {
        int nested = strncmp(a->key, "perm:n:", 7) == 0;
        long long row = strtoll(a->key + (nested ? 7 : 5), NULL, 10);
        if (row > 0 &&
            sqlite3_prepare_v2(w->store->db,
                               nested ? "SELECT call_id, tool, input FROM pic_nested_effect WHERE id = ?1"
                                      : "SELECT call_id, tool, input FROM pic_effect WHERE id = ?1",
                               -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, row);
            if (sqlite3_step(q) == SQLITE_ROW) {
                if (sqlite3_column_text(q, 0)) {
                    call_id = strdup((const char *)sqlite3_column_text(q, 0));
                }
                if (sqlite3_column_text(q, 1)) {
                    tool = strdup((const char *)sqlite3_column_text(q, 1));
                }
                if (sqlite3_column_text(q, 2)) {
                    input = strdup((const char *)sqlite3_column_text(q, 2));
                }
            }
        }
        sqlite3_finalize(q);
        q = NULL;
    }

    for (int attempt = 0; attempt < 2 && !stored; attempt++) {
        pthread_mutex_lock(&srv->state_mu);
        if (srv->cancel_requested || srv->closing) {
            cancelled = 1;
            pthread_mutex_unlock(&srv->state_mu);
            break;
        }
        for (size_t i = 0; i < ASV_PERMS_MAX; i++) {
            if (!srv->perms[i].used) {
                (void)snprintf(rpc_id, sizeof rpc_id, "perm-%lld", ++srv->next_perm_id);
                srv->perms[i].used = 1;
                srv->perms[i].sub = 0;
                (void)snprintf(srv->perms[i].rpc_id, sizeof srv->perms[i].rpc_id, "%s", rpc_id);
                (void)snprintf(srv->perms[i].ask_id, sizeof srv->perms[i].ask_id, "%s", ask_id);
                (void)snprintf(srv->perms[i].session_id, sizeof srv->perms[i].session_id, "%s", w->sess->id);
                (void)snprintf(srv->perms[i].db_path, sizeof srv->perms[i].db_path, "%s", w->sess->db_path);
                stored = 1;
                break;
            }
        }
        pthread_mutex_unlock(&srv->state_mu);
        if (stored || attempt > 0) {
            break;
        }
        asv_perms_reap_settled(srv);
    }

    if (cancelled) {
        if (w->store) {
            (void)pic_ask_withdraw(w->store, a->key);
        }
        free(call_id);
        free(tool);
        free(input);
        return;
    }

    if (!stored) {
        if (w->store) {
            (void)pic_ask_answer(w->store, ask_id, "\"Deny\"", "rpc", NULL);
        }
        free(call_id);
        free(tool);
        free(input);
        return;
    }

    if (sqlite3_prepare_v2(
            w->json_db,
            "SELECT json_object('jsonrpc', '2.0', 'id', ?1, 'method', 'session/request_permission',"
            " 'params', json_object('sessionId', ?2,"
            "   'toolCall', json_object('toolCallId', ?3, 'title', ?4, 'kind', ?5,"
            "     'rawInput', CASE WHEN json_valid(?6) THEN json(?6) ELSE json_object() END),"
            "   'options', json_array("
            "     json_object('optionId', 'allow_once', 'name', 'Allow', 'kind', 'allow_once'),"
            "     json_object('optionId', 'allow_always', 'name', 'Allow for this conversation', 'kind', 'allow_always'),"
            "     json_object('optionId', 'reject_once', 'name', 'Deny', 'kind', 'reject_once'))))",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, rpc_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, w->sess->id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, call_id && *call_id ? call_id : ask_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 4, a->title && *a->title ? a->title : (tool ? tool : "Allow tool call?"), -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 5, asv_tool_kind(tool), -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 6, input && *input ? input : "{}", -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            msg = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    if (msg) {
        int still_live = 0;
        pthread_mutex_lock(&srv->state_mu);
        if (!srv->closing) {
            for (size_t j = 0; j < ASV_PERMS_MAX; j++) {
                if (srv->perms[j].used && strcmp(srv->perms[j].rpc_id, rpc_id) == 0) {
                    still_live = 1;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&srv->state_mu);
        if (still_live) {
            asv_send_raw(srv, msg);
        }
        free(msg);
    } else {
        pthread_mutex_lock(&srv->state_mu);
        for (size_t i = 0; i < ASV_PERMS_MAX; i++) {
            if (srv->perms[i].used && strcmp(srv->perms[i].rpc_id, rpc_id) == 0) {
                memset(&srv->perms[i], 0, sizeof srv->perms[i]);
                break;
            }
        }
        pthread_mutex_unlock(&srv->state_mu);
        if (w->store) {
            (void)pic_ask_answer(w->store, ask_id, "\"Deny\"", "rpc", NULL);
        }
    }
    free(call_id);
    free(tool);
    free(input);
}

static void *asv_prompt_worker(void *arg) {
    asv_worker *w = arg;
    const pic_acp_serve_opts *opts = w->srv->opts;
    pic_store s;
    pic_events ev;
    pic_provider provider;
    char req_key[128], chosen[64] = "";
    int dup = 0, store_open = 0, prov_ready = 0;
    sqlite3_int64 sub_id = 0;

    memset(&s, 0, sizeof s);
    memset(&provider, 0, sizeof provider);
    w->run_rc = -1;

    if (sqlite3_open(":memory:", &w->json_db) != SQLITE_OK) {
        (void)snprintf(w->err, sizeof w->err, "out of memory");
        goto done;
    }
    if (asv_open_store(opts, &s, w->sess->db_path) != 0) {
        (void)snprintf(w->err, sizeof w->err, "%s", s.err[0] ? s.err : "cannot open journal");
        pic_close(&s);
        goto done;
    }
    store_open = 1;
    w->store = &s;

    pic_events_init(&ev, NULL, NULL, 1, 0);
    ev.emit = asv_on_event;
    ev.emit_ctx = w;
    s.events = &ev;

    if (w->sess->max_requests > 0) {
        s.max_requests = w->sess->max_requests;
    } else if (opts->max_requests > 0) {
        s.max_requests = opts->max_requests;
    }

    if (opts->provider_script && opts->provider_script[0]) {
        if (pic_provider_script(&provider, opts->provider_script) != 0) {
            (void)snprintf(w->err, sizeof w->err, "cannot initialize scripted provider");
            goto done;
        }
        prov_ready = 1;
    } else {
        const char *use_model = w->sess->model[0] ? w->sess->model : opts->model;
        const char *use_think = w->sess->thinking[0] ? w->sess->thinking : opts->thinking;
        if (!opts->make_provider ||
            opts->make_provider(&provider, use_model, use_think, opts->provider_url, w->sess->cwd, w->err,
                                sizeof w->err) != 0) {
            if (!w->err[0]) {
                (void)snprintf(w->err, sizeof w->err, "cannot initialize provider");
            }
            goto done;
        }
        prov_ready = 1;
        s.provider_for = opts->provider_for;
        s.model = provider.model[0] ? provider.model : use_model;
        s.thinking = provider.thinking[0] ? provider.thinking : use_think;
    }
    if (opts->context_window >= 0) {
        provider.context_window = opts->context_window;
    }

    {
        long long now_ns = (long long)pic_platform_get()->wall_ns();
        long long seq;
        pthread_mutex_lock(&w->srv->state_mu);
        seq = ++w->srv->next_req_seq;
        pthread_mutex_unlock(&w->srv->state_mu);
        (void)snprintf(req_key, sizeof req_key, "acp-%lld-%ld-%lld", now_ns, (long)getpid(), seq);
    }

    if (w->nimages > 0) {
        pic_image prep_imgs[PIC_REQUEST_IMAGES];
        size_t prep_n = w->nimages < PIC_REQUEST_IMAGES ? w->nimages : PIC_REQUEST_IMAGES;
        pic_image_prep prep;
        char *ar = pic_setting("images.autoResize");
        char *blk = pic_setting("images.blockImages");
        char *prep_text = NULL;
        char perr[PIC_ERR_CAP] = "";
        memset(&prep, 0, sizeof prep);
        prep.auto_resize = !ar || strcmp(ar, "false") != 0;
        prep.block_images = blk && strcmp(blk, "true") == 0;
        free(ar);
        free(blk);
        memcpy(prep_imgs, w->images, prep_n * sizeof prep_imgs[0]);
        prep_text = pic_image_prepare_ex(w->prompt_text ? w->prompt_text : "", prep_imgs, &prep_n, &prep, perr,
                                         sizeof perr);
        if (!prep_text) {
            pic_image_prep_free(&prep);
            (void)snprintf(w->err, sizeof w->err, "%s", perr[0] ? perr : "invalid image in prompt");
            goto done;
        }
        if (pic_submit_images(&s, req_key, prep_text, prep_imgs, prep_n, w->sess->id, &dup, chosen, sizeof chosen) !=
            0) {
            free(prep_text);
            pic_image_prep_free(&prep);
            (void)snprintf(w->err, sizeof w->err, "%s", s.err[0] ? s.err : "cannot admit prompt");
            goto done;
        }
        free(prep_text);
        pic_image_prep_free(&prep);
    } else if (pic_submit(&s, req_key, w->prompt_text, w->sess->id, &dup, chosen, sizeof chosen) != 0) {
        (void)snprintf(w->err, sizeof w->err, "%s", s.err[0] ? s.err : "cannot admit prompt");
        goto done;
    }
    {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(s.db, "SELECT id FROM pic_submission WHERE request_key = ?1", -1, &q, NULL) ==
            SQLITE_OK) {
            sqlite3_bind_text(q, 1, req_key, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                sub_id = sqlite3_column_int64(q, 0);
            }
        }
        sqlite3_finalize(q);
    }
    if (sub_id <= 0) {
        (void)snprintf(w->err, sizeof w->err, "cannot locate admitted submission");
        goto done;
    }
    s.running = sub_id;
    s.session_only = 1;

    pthread_mutex_lock(&w->srv->state_mu);
    w->srv->active_worker = w;
    pthread_mutex_unlock(&w->srv->state_mu);
    w->run_rc = pic_run(&s, w->sess->cwd, &provider, opts->exec_seconds);
    pthread_mutex_lock(&w->srv->state_mu);
    w->srv->active_worker = NULL;
    pthread_mutex_unlock(&w->srv->state_mu);
    if (w->run_rc != 0 && s.err[0]) {
        (void)snprintf(w->err, sizeof w->err, "%s", s.err);
    }

done:
    pthread_mutex_lock(&w->srv->state_mu);
    w->srv->active_worker = NULL;
    pthread_mutex_unlock(&w->srv->state_mu);
    w->store = NULL;
    if (prov_ready && provider.free) {
        provider.free(&provider);
    }
    if (store_open) {
        pic_close(&s);
    }
    sqlite3_close(w->json_db);
    w->json_db = NULL;
    pic_userdb_close();
    if (w->done_fd >= 0) {
        char b = 1;
        (void)!write(w->done_fd, &b, 1);
    }
    return NULL;
}

/* Handles a JSON-RPC response from the client to an in-flight session/request_permission call.
 * Returns 1 if the line matched a pending permission request, else 0. */
static int asv_try_handle_perm_reply(asv_server *srv, const char *line) {
    char *rid, *outcome = NULL, *opt_id = NULL;
    char ask_id[PIC_ASK_ID_LEN + 1] = "", db_path[PATH_MAX] = "";
    const char *answer_json = "\"Deny\"";
    int matched = 0, has_err = 0;
    rid = asv_text(srv->db,
                   "SELECT json_extract(?1, '$.id') WHERE json_valid(?1) AND json_type(?1) = 'object'"
                   " AND json_type(?1, '$.method') IS NULL AND json_type(?1, '$.id') = 'text'",
                   line, NULL, NULL);
    if (!rid) {
        return 0;
    }
    pthread_mutex_lock(&srv->state_mu);
    for (size_t i = 0; i < ASV_PERMS_MAX; i++) {
        if (srv->perms[i].used && strcmp(srv->perms[i].rpc_id, rid) == 0) {
            (void)snprintf(ask_id, sizeof ask_id, "%s", srv->perms[i].ask_id);
            (void)snprintf(db_path, sizeof db_path, "%s", srv->perms[i].db_path);
            memset(&srv->perms[i], 0, sizeof srv->perms[i]);
            matched = 1;
            break;
        }
    }
    pthread_mutex_unlock(&srv->state_mu);
    free(rid);
    if (!matched) {
        return 0;
    }
    has_err = asv_int(srv->db, "SELECT 1 WHERE json_type(?1, '$.error') = 'object'", line, 0) == 1;
    if (!has_err) {
        outcome = asv_text(srv->db, "SELECT json_extract(?1, '$.result.outcome.outcome')", line, NULL, NULL);
        opt_id = asv_text(srv->db, "SELECT json_extract(?1, '$.result.outcome.optionId')", line, NULL, NULL);
        if (outcome && strcmp(outcome, "selected") == 0 && opt_id) {
            if (strcmp(opt_id, "allow_once") == 0) {
                answer_json = "\"Allow\"";
            } else if (strcmp(opt_id, "allow_always") == 0) {
                answer_json = "\"" PIC_PERM_ALWAYS "\"";
            }
        }
    }
    free(outcome);
    free(opt_id);
    if (ask_id[0] && db_path[0]) {
        pic_store ans;
        if (pic_open_narrow(&ans, db_path) == 0) {
            (void)pic_ask_answer(&ans, ask_id, answer_json, "rpc", NULL);
        }
        pic_close(&ans);
    }
    return 1;
}

/* ---- method handlers ----------------------------------------------------------------------- */

static void asv_handle_initialize(asv_server *srv, const char *id_json, const char *params) {
    char ver[32], *res;
    if (params &&
        asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) IN ('object', 'null')", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "initialize params must be an object");
        return;
    }
    pic_version(ver, sizeof ver);
    res = asv_text(
        srv->db,
        "SELECT json_object("
        " 'protocolVersion', 1,"
        " 'agentInfo', json_object('name', 'pic', 'version', ?1),"
        " 'agentCapabilities', json_object("
        "   'loadSession', json('true'),"
        "   'promptCapabilities', json_object('image', json('true')),"
        "   'sessionCapabilities', json_object('list', json_object(), 'resume', json_object(), 'close', json_object(),"
        "     'systemPrompt', json_object('mode', json_object('override', json_object()))),"
        "   '_meta', json_object('pic', json_object("
        "     'systemPrompt', json('true'),"
        "     'forkFrom', json('true'),"
        "     'permissionModes', json_array('allow', 'ask-edits', 'ask-all', 'read-only')))))",
        ver, NULL, NULL);
    if (res) {
        srv->initialized = 1;
        asv_send_result(srv, srv->db, id_json, res);
        free(res);
    } else {
        asv_send_error(srv, srv->db, id_json, -32603, "out of memory");
    }
}

static char *asv_text_strict(sqlite3 *db, const char *sql, const char *a, int *has_nul) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (has_nul) {
        *has_nul = 0;
    }
    if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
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
    }
    sqlite3_finalize(q);
    return out;
}

static const char *asv_perm_to_acp_mode(const char *pm) {
    if (!pm || strcmp(pm, "allow") == 0) {
        return "bypassPermissions";
    }
    if (strcmp(pm, "read-only") == 0) {
        return "plan";
    }
    if (strcmp(pm, "ask-edits") == 0) {
        return "ask-edits";
    }
    return "default";
}

static const char *asv_acp_mode_to_perm(const char *mode_id) {
    if (!mode_id) {
        return NULL;
    }
    if (strcmp(mode_id, "plan") == 0) {
        return "read-only";
    }
    if (strcmp(mode_id, "default") == 0) {
        return "ask-all";
    }
    if (strcmp(mode_id, "ask-edits") == 0) {
        return "ask-edits";
    }
    if (strcmp(mode_id, "bypassPermissions") == 0) {
        return "allow";
    }
    return NULL;
}

static int asv_text_safe(const char *s, size_t max_len) {
    size_t n;
    if (!s || !*s) {
        return 0;
    }
    n = strlen(s);
    if (n >= max_len) {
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

static const char *asv_session_model(const asv_server *srv, const asv_session *slot) {
    if (slot && slot->model[0]) {
        return slot->model;
    }
    if (srv && srv->opts && srv->opts->model && srv->opts->model[0]) {
        return srv->opts->model;
    }
    return "";
}

static const char *asv_session_effort(const asv_server *srv, const asv_session *slot) {
    if (slot && slot->thinking[0]) {
        return slot->thinking;
    }
    if (srv && srv->opts && srv->opts->thinking && srv->opts->thinking[0]) {
        return srv->opts->thinking;
    }
    return "off";
}

#define ASV_MODELS_CAP 24

typedef struct {
    sqlite3 *db;
    char items[ASV_MODELS_CAP][160];
    size_t count;
} asv_model_list;

static void asv_model_list_add(asv_model_list *l, const char *m) {
    if (!l || l->count >= ASV_MODELS_CAP || !asv_text_safe(m, sizeof l->items[0])) {
        return;
    }
    if (strchr(m, '*') || strchr(m, '?')) {
        return;
    }
    for (size_t i = 0; i < l->count; i++) {
        if (strcmp(l->items[i], m) == 0) {
            return;
        }
    }
    (void)snprintf(l->items[l->count], sizeof l->items[l->count], "%s", m);
    l->count++;
}

typedef struct {
    asv_model_list *list;
    const char *only_ep;
    const char *skip_ep;
    size_t per_ep_limit;
} asv_ep_ctx;

static int asv_ep_models_cb(void *ctx, const pic_endpoint *e) {
    asv_ep_ctx *ec = ctx;
    asv_model_list *l = ec ? ec->list : NULL;
    sqlite3_stmt *q = NULL;
    size_t added = 0;
    if (!l || l->count >= ASV_MODELS_CAP || !e || !e->name || !e->name[0] || !e->models || !e->models[0]) {
        return 0;
    }
    if (ec->only_ep && strcmp(e->name, ec->only_ep) != 0) {
        return 0;
    }
    if (ec->skip_ep && strcmp(e->name, ec->skip_ep) == 0) {
        return 0;
    }
    if (sqlite3_prepare_v2(l->db,
                           "SELECT json_extract(value, '$.id') FROM json_each(?1)"
                           " WHERE json_type(value, '$.id') = 'text'",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, e->models, -1, SQLITE_STATIC);
        while (l->count < ASV_MODELS_CAP && (!ec->per_ep_limit || added < ec->per_ep_limit) &&
               sqlite3_step(q) == SQLITE_ROW) {
            const char *mid = (const char *)sqlite3_column_text(q, 0);
            char full[160];
            size_t before = l->count;
            if (mid && *mid && snprintf(full, sizeof full, "%s/%s", e->name, mid) < (int)sizeof full) {
                asv_model_list_add(l, full);
                if (l->count > before) {
                    added++;
                }
            }
        }
    }
    sqlite3_finalize(q);
    return l->count >= ASV_MODELS_CAP ? 1 : 0;
}

static int asv_scoped_model_cb(void *ctx, const char *pattern) {
    asv_model_list *l = ctx;
    if (!l || l->count >= ASV_MODELS_CAP) {
        return 1;
    }
    asv_model_list_add(l, pattern);
    return l->count >= ASV_MODELS_CAP ? 1 : 0;
}

static int asv_user_model_cb(void *ctx, const char *provider, const char *json) {
    asv_model_list *l = ctx;
    char *mid;
    if (!l || l->count >= ASV_MODELS_CAP || !provider || !*provider || !json) {
        return l && l->count >= ASV_MODELS_CAP ? 1 : 0;
    }
    mid = asv_text(l->db, "SELECT json_extract(?1, '$.id') WHERE json_type(?1, '$.id') = 'text'", json, NULL, NULL);
    if (mid && *mid) {
        char full[160];
        if (snprintf(full, sizeof full, "%s/%s", provider, mid) < (int)sizeof full) {
            asv_model_list_add(l, full);
        }
    }
    free(mid);
    return l->count >= ASV_MODELS_CAP ? 1 : 0;
}

static void asv_collect_models(sqlite3 *db, const asv_server *srv, const asv_session *slot, asv_model_list *out) {
    const char *cur_model = asv_session_model(srv, slot);
    const char *slash = strchr(cur_model, '/');
    char cur_ep[64] = "";
    asv_ep_ctx ec;
    memset(out, 0, sizeof *out);
    out->db = db;
    if (cur_model[0]) {
        asv_model_list_add(out, cur_model);
    }
    if (slash && slash > cur_model && (size_t)(slash - cur_model) < sizeof cur_ep) {
        memcpy(cur_ep, cur_model, (size_t)(slash - cur_model));
        cur_ep[slash - cur_model] = '\0';
        ec = (asv_ep_ctx){out, cur_ep, NULL, 12};
        (void)pic_endpoints_each(asv_ep_models_cb, &ec);
    }
    (void)pic_scoped_each(asv_scoped_model_cb, out);
    ec = (asv_ep_ctx){out, NULL, cur_ep[0] ? cur_ep : NULL, 8};
    (void)pic_endpoints_each(asv_ep_models_cb, &ec);
    (void)pic_models_each_user(asv_user_model_cb, out);
    if (out->count < ASV_MODELS_CAP) {
        ec = (asv_ep_ctx){out, NULL, NULL, 0};
        (void)pic_endpoints_each(asv_ep_models_cb, &ec);
    }
}

static char *asv_model_array_json(sqlite3 *db, const asv_model_list *l, const char *key) {
    sqlite3_str *b = sqlite3_str_new(NULL);
    char *raw, *res;
    sqlite3_str_appendall(b, "[");
    for (size_t i = 0; l && i < l->count; i++) {
        char *obj = asv_text(db, "SELECT json_object(?1, ?2)", key, l->items[i], NULL);
        if (obj) {
            if (sqlite3_str_length(b) > 1) {
                sqlite3_str_appendall(b, ",");
            }
            sqlite3_str_appendall(b, obj);
            free(obj);
        }
    }
    sqlite3_str_appendall(b, "]");
    raw = sqlite3_str_finish(b);
    res = raw ? strdup(raw) : NULL;
    sqlite3_free(raw);
    return res;
}

static char *asv_config_options_json(sqlite3 *db, const asv_server *srv, const asv_session *slot,
                                     const asv_model_list *models) {
    const char *cur_model = asv_session_model(srv, slot);
    const char *cur_effort = asv_session_effort(srv, slot);
    asv_model_list local;
    const asv_model_list *ml = models;
    char *model_opts, *res;
    if (!ml) {
        asv_collect_models(db, srv, slot, &local);
        ml = &local;
    }
    model_opts = asv_model_array_json(db, ml, "value");
    if (!model_opts) {
        return NULL;
    }
    res = asv_text(
        db,
        "SELECT json_array("
        " json_object('id', 'model', 'name', 'Model', 'currentValue', ?1,"
        "  'options', json(?3)),"
        " json_object('id', 'effort', 'name', 'Effort', 'currentValue', ?2,"
        "  'options', json_array("
        "   json_object('value', 'off'),"
        "   json_object('value', 'minimal'),"
        "   json_object('value', 'low'),"
        "   json_object('value', 'medium'),"
        "   json_object('value', 'high'),"
        "   json_object('value', 'xhigh'),"
        "   json_object('value', 'max'))))",
        cur_model, cur_effort, model_opts);
    free(model_opts);
    return res;
}

static void asv_handle_session_new(asv_server *srv, const char *id_json, const char *params) {
    char *cwd = NULL, *meta_db = NULL, *fork_from = NULL, *model = NULL, *thinking = NULL, *perm_mode = NULL;
    char *sys_replace = NULL, *sys_append = NULL, *res = NULL;
    long long fork_at = 0, max_req = 0;
    const char *use_cwd;
    char db_path[PATH_MAX] = "", sid[64] = "", err[PIC_ERR_CAP] = "";
    struct stat st;
    pic_store s;
    asv_session *slot;

    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "session/new params must be an object");
        return;
    }
    cwd = asv_text(srv->db, "SELECT json_extract(?1, '$.cwd') WHERE json_type(?1, '$.cwd') = 'text'", params, NULL, NULL);
    use_cwd = cwd && *cwd ? cwd : srv->opts->workspace;
    if (!use_cwd || !*use_cwd || stat(use_cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        free(cwd);
        asv_send_error(srv, srv->db, id_json, -32602, "session/new cwd must be an existing directory");
        return;
    }
    /* Spec top-level systemPrompt: {"mode":"append"|"override", "content":[{"type":"text","text":"..."}]}.
     * Always treated strictly as literal text (never read as local file paths). Falls back to
     * _meta.systemPrompt when params.systemPrompt is absent. */
    {
        char *top_ty = asv_text(srv->db, "SELECT json_type(?1, '$.systemPrompt')", params, NULL, NULL);
        if (top_ty && strcmp(top_ty, "null") != 0) {
            if (strcmp(top_ty, "object") != 0) {
                free(top_ty);
                asv_send_error(srv, srv->db, id_json, -32602, "systemPrompt must be an object");
                goto cleanup;
            }
            free(top_ty);
            char *mty = asv_text(srv->db, "SELECT json_type(?1, '$.systemPrompt.mode')", params, NULL, NULL);
            int is_override = 0;
            if (mty && strcmp(mty, "null") != 0) {
                sqlite3_stmt *mq = NULL;
                int mode_ok = 0;
                if (strcmp(mty, "text") != 0) {
                    free(mty);
                    asv_send_error(srv, srv->db, id_json, -32602, "invalid systemPrompt.mode");
                    goto cleanup;
                }
                if (sqlite3_prepare_v2(srv->db, "SELECT json_extract(?1, '$.systemPrompt.mode')", -1, &mq, NULL) ==
                    SQLITE_OK) {
                    sqlite3_bind_text(mq, 1, params, -1, SQLITE_STATIC);
                    if (sqlite3_step(mq) == SQLITE_ROW && sqlite3_column_type(mq, 0) == SQLITE_TEXT) {
                        const char *mval = (const char *)sqlite3_column_text(mq, 0);
                        int mbytes = sqlite3_column_bytes(mq, 0);
                        if (mval && mbytes == (int)strlen(mval) &&
                            (strcmp(mval, "append") == 0 || strcmp(mval, "override") == 0)) {
                            is_override = strcmp(mval, "override") == 0;
                            mode_ok = 1;
                        }
                    }
                }
                sqlite3_finalize(mq);
                if (!mode_ok) {
                    free(mty);
                    asv_send_error(srv, srv->db, id_json, -32602,
                                   "unsupported systemPrompt.mode (expected append or override)");
                    goto cleanup;
                }
            }
            free(mty);
            {
                char *cty = asv_text(srv->db, "SELECT json_type(?1, '$.systemPrompt.content')", params, NULL, NULL);
                if (!cty || strcmp(cty, "array") != 0) {
                    free(cty);
                    asv_send_error(srv, srv->db, id_json, -32602,
                                   "systemPrompt.content must be a non-empty array of text blocks");
                    goto cleanup;
                }
                free(cty);
            }
            {
                sqlite3_stmt *cq = NULL;
                sqlite3_str *cb = sqlite3_str_new(NULL);
                int cnt = 0, bad_block = 0;
                if (sqlite3_prepare_v2(
                        srv->db,
                        "SELECT json_type(value), json_extract(value, '$.type'),"
                        " json_type(value, '$.text'), json_extract(value, '$.text')"
                        " FROM json_each(?1, '$.systemPrompt.content')",
                        -1, &cq, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(cq, 1, params, -1, SQLITE_STATIC);
                    while (sqlite3_step(cq) == SQLITE_ROW) {
                        const char *vty = (const char *)sqlite3_column_text(cq, 0);
                        const char *btype = (const char *)sqlite3_column_text(cq, 1);
                        int btype_bytes = sqlite3_column_bytes(cq, 1);
                        const char *tty = (const char *)sqlite3_column_text(cq, 2);
                        const char *btxt = (const char *)sqlite3_column_text(cq, 3);
                        int btxt_bytes = sqlite3_column_bytes(cq, 3);
                        if (!vty || strcmp(vty, "object") != 0 || !btype || btype_bytes != (int)strlen(btype) ||
                            strcmp(btype, "text") != 0 || !tty || strcmp(tty, "text") != 0 || !btxt || btxt_bytes <= 0 ||
                            btxt_bytes != (int)strlen(btxt)) {
                            bad_block = 1;
                            break;
                        }
                        if (cnt > 0) {
                            sqlite3_str_appendall(cb, "\n");
                        }
                        sqlite3_str_appendall(cb, btxt);
                        cnt++;
                    }
                } else {
                    bad_block = 1;
                }
                sqlite3_finalize(cq);
                char *raw = sqlite3_str_finish(cb);
                if (bad_block || cnt == 0 || !raw || !*raw) {
                    sqlite3_free(raw);
                    asv_send_error(srv, srv->db, id_json, -32602,
                                   "systemPrompt.content must contain only non-empty text blocks");
                    goto cleanup;
                }
                if (is_override) {
                    sys_replace = strdup(raw);
                } else {
                    sys_append = strdup(raw);
                }
                sqlite3_free(raw);
                if ((is_override && !sys_replace) || (!is_override && !sys_append)) {
                    asv_send_error(srv, srv->db, id_json, -32603, "out of memory");
                    goto cleanup;
                }
            }
        } else {
            free(top_ty);
            /* Legacy _meta.systemPrompt: string (append) or object {"replace":..., "append":...}. */
            char *sty = asv_text(srv->db, "SELECT json_type(?1, '$._meta.systemPrompt')", params, NULL, NULL);
            if (sty && strcmp(sty, "text") == 0) {
                sys_append = asv_text(srv->db, "SELECT json_extract(?1, '$._meta.systemPrompt')", params, NULL, NULL);
            } else if (sty && strcmp(sty, "object") == 0) {
                sys_replace = asv_text(
                    srv->db,
                    "SELECT json_extract(?1, '$._meta.systemPrompt.replace') WHERE json_type(?1, '$._meta.systemPrompt.replace') = 'text'",
                    params, NULL, NULL);
                sys_append = asv_text(
                    srv->db,
                    "SELECT json_extract(?1, '$._meta.systemPrompt.append') WHERE json_type(?1, '$._meta.systemPrompt.append') = 'text'",
                    params, NULL, NULL);
            }
            free(sty);
        }
    }
    fork_from = asv_text(
        srv->db, "SELECT json_extract(?1, '$._meta.pic.forkFrom') WHERE json_type(?1, '$._meta.pic.forkFrom') = 'text'",
        params, NULL, NULL);
    {
        char *fty = asv_text(srv->db, "SELECT json_type(?1, '$._meta.pic.forkAt')", params, NULL, NULL);
        if (fty && strcmp(fty, "null") != 0) {
            if (strcmp(fty, "integer") != 0) {
                free(fty);
                asv_send_error(srv, srv->db, id_json, -32602, "invalid _meta.pic.forkAt");
                goto cleanup;
            }
            fork_at = asv_int(srv->db, "SELECT json_extract(?1, '$._meta.pic.forkAt')", params, -1);
            if (fork_at < 0) {
                free(fty);
                asv_send_error(srv, srv->db, id_json, -32602, "_meta.pic.forkAt must be non-negative");
                goto cleanup;
            }
        }
        free(fty);
    }
    model = asv_text(srv->db,
                     "SELECT json_extract(?1, '$._meta.pic.model') WHERE json_type(?1, '$._meta.pic.model') = 'text'",
                     params, NULL, NULL);
    thinking = asv_text(
        srv->db, "SELECT json_extract(?1, '$._meta.pic.thinking') WHERE json_type(?1, '$._meta.pic.thinking') = 'text'",
        params, NULL, NULL);
    perm_mode = asv_text(
        srv->db,
        "SELECT json_extract(?1, '$._meta.pic.permissionMode') WHERE json_type(?1, '$._meta.pic.permissionMode') = 'text'",
        params, NULL, NULL);
    {
        char *mty = asv_text(srv->db, "SELECT json_type(?1, '$._meta.pic.maxRequests')", params, NULL, NULL);
        if (mty && strcmp(mty, "null") != 0) {
            if (strcmp(mty, "integer") != 0) {
                free(mty);
                asv_send_error(srv, srv->db, id_json, -32602, "invalid _meta.pic.maxRequests");
                goto cleanup;
            }
            max_req = asv_int(srv->db, "SELECT json_extract(?1, '$._meta.pic.maxRequests')", params, 0);
            if (max_req < 1) {
                free(mty);
                asv_send_error(srv, srv->db, id_json, -32602, "_meta.pic.maxRequests must be >= 1");
                goto cleanup;
            }
        }
        free(mty);
    }
    meta_db = asv_text(srv->db, "SELECT json_extract(?1, '$._meta.pic.db') WHERE json_type(?1, '$._meta.pic.db') = 'text'",
                       params, NULL, NULL);

    if (perm_mode && *perm_mode && !pic_perm_valid(perm_mode)) {
        asv_send_error(srv, srv->db, id_json, -32602, "invalid _meta.pic.permissionMode");
        goto cleanup;
    }
    if (thinking && *thinking && pic_thinking_index(thinking) < 0) {
        asv_send_error(srv, srv->db, id_json, -32602, "invalid _meta.pic.thinking");
        goto cleanup;
    }
    if (!asv_session_has_free(srv)) {
        asv_send_error(srv, srv->db, id_json, -32000, "too many open ACP sessions");
        goto cleanup;
    }
    if (asv_resolve_db(srv->opts, use_cwd, meta_db, 1, db_path, sizeof db_path, err, sizeof err) != 0) {
        asv_send_error(srv, srv->db, id_json, -32602, err);
        goto cleanup;
    }

    if (asv_open_store(srv->opts, &s, db_path) != 0) {
        (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "cannot open journal");
        pic_close(&s);
        asv_send_error(srv, srv->db, id_json, -32000, err);
        goto cleanup;
    }

    if (fork_from && *fork_from) {
        char parent_id[64] = "";
        sqlite3_int64 point = fork_at;
        if (pic_session_resolve(&s, fork_from, parent_id, sizeof parent_id) != 0) {
            (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "unknown forkFrom session");
            pic_close(&s);
            asv_send_error(srv, srv->db, id_json, -32602, err);
            goto cleanup;
        }
        if (fork_at >= 0) {
            sqlite3_int64 fp = 0;
            if (pic_fork_point(&s, parent_id, (sqlite3_int64)fork_at, &fp) == 0 && fp > 0) {
                point = fp;
            }
        }
        if (pic_fork(&s, parent_id, point, sid, sizeof sid) != 0) {
            (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "cannot fork session");
            pic_close(&s);
            asv_send_error(srv, srv->db, id_json, -32602, err);
            goto cleanup;
        }
        /* If caller passed an explicit systemPrompt override on a fork, clear frozen system_prompt
         * so sync_session rebuilds it on the child's first turn. */
        if ((sys_replace && *sys_replace) || (sys_append && *sys_append)) {
            sqlite3_stmt *uq = NULL;
            if (pic_begin(&s) == 0) {
                if (sqlite3_prepare_v2(s.db, "UPDATE pic_session SET system_prompt = NULL WHERE id = ?1", -1, &uq,
                                       NULL) == SQLITE_OK) {
                    sqlite3_bind_text(uq, 1, sid, -1, SQLITE_STATIC);
                    (void)sqlite3_step(uq);
                }
                sqlite3_finalize(uq);
                if (pic_commit(&s) != 0) {
                    pic_rollback(&s);
                }
            }
        }
    } else {
        sqlite3_stmt *q = NULL;
        int rc = -1;
        if (pic_begin(&s) == 0) {
            if (sqlite3_prepare_v2(
                    s.db,
                    "INSERT INTO pic_session(id, created_ms, updated_ms) VALUES(lower(hex(randomblob(4))),"
                    " CAST(unixepoch('subsec') * 1000 AS INTEGER), CAST(unixepoch('subsec') * 1000 AS INTEGER))"
                    " RETURNING id",
                    -1, &q, NULL) == SQLITE_OK) {
                if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                    (void)snprintf(sid, sizeof sid, "%s", (const char *)sqlite3_column_text(q, 0));
                    rc = 0;
                }
            }
            sqlite3_finalize(q);
            if (rc == 0 && pic_session_stamp(&s, sid, "agent") == 0 && pic_commit(&s) == 0) {
                rc = 0;
            } else {
                pic_rollback(&s);
                rc = -1;
            }
        }
        if (rc != 0 || !sid[0]) {
            (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "cannot create session");
            pic_close(&s);
            asv_send_error(srv, srv->db, id_json, -32000, err);
            goto cleanup;
        }
    }

    char cur_pm[32] = "allow";
    {
        const char *pm = perm_mode && *perm_mode ? perm_mode
                         : (srv->opts->permission_mode && srv->opts->permission_mode[0]) ? srv->opts->permission_mode
                         : (fork_from && *fork_from) ? NULL
                                                     : "allow";
        if (pm && pic_perm_set(&s, sid, pm) != 0) {
            (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "cannot set permission mode");
            pic_close(&s);
            asv_send_error(srv, srv->db, id_json, -32000, err);
            goto cleanup;
        }
        (void)pic_perm_get(&s, sid, cur_pm, sizeof cur_pm);
    }
    pic_close(&s);

    pthread_mutex_lock(&srv->state_mu);
    slot = asv_session_alloc(srv);
    if (!slot) {
        pthread_mutex_unlock(&srv->state_mu);
        asv_send_error(srv, srv->db, id_json, -32000, "too many open ACP sessions");
        goto cleanup;
    }
    (void)snprintf(slot->id, sizeof slot->id, "%s", sid);
    (void)snprintf(slot->cwd, sizeof slot->cwd, "%s", use_cwd);
    (void)snprintf(slot->db_path, sizeof slot->db_path, "%s", db_path);
    if (model && *model) {
        (void)snprintf(slot->model, sizeof slot->model, "%s", model);
    }
    if (thinking && *thinking) {
        (void)snprintf(slot->thinking, sizeof slot->thinking, "%s", thinking);
    }
    slot->max_requests = max_req > 0 ? (long)max_req : 0;
    slot->sys_replace = sys_replace;
    slot->sys_append = sys_append;
    sys_replace = NULL;
    sys_append = NULL;
    pthread_mutex_unlock(&srv->state_mu);

    {
        asv_model_list ml;
        char *cfg_opts, *avail_models;
        const char *cur_model = asv_session_model(srv, slot);
        asv_collect_models(srv->db, srv, slot, &ml);
        cfg_opts = asv_config_options_json(srv->db, srv, slot, &ml);
        avail_models = asv_model_array_json(srv->db, &ml, "modelId");
        if (cfg_opts && avail_models) {
            sqlite3_stmt *rq = NULL;
            if (sqlite3_prepare_v2(
                    srv->db,
                    "SELECT json_patch("
                    " json_object('sessionId', ?1,"
                    "  'modes', json_object('currentModeId', ?2, 'availableModes', json_array("
                    "   json_object('id', 'default', 'name', 'Ask before tools'),"
                    "   json_object('id', 'ask-edits', 'name', 'Ask before edits'),"
                    "   json_object('id', 'plan', 'name', 'Read-only'),"
                    "   json_object('id', 'bypassPermissions', 'name', 'Allow all'))),"
                    "  'configOptions', json(?3)),"
                    " CASE WHEN ?4 != '' THEN json_object('models', json_object('currentModelId', ?4,"
                    "  'availableModels', json(?5))) ELSE json_object() END)",
                    -1, &rq, NULL) == SQLITE_OK) {
                sqlite3_bind_text(rq, 1, sid, -1, SQLITE_STATIC);
                sqlite3_bind_text(rq, 2, asv_perm_to_acp_mode(cur_pm), -1, SQLITE_STATIC);
                sqlite3_bind_text(rq, 3, cfg_opts, -1, SQLITE_STATIC);
                sqlite3_bind_text(rq, 4, cur_model, -1, SQLITE_STATIC);
                sqlite3_bind_text(rq, 5, avail_models, -1, SQLITE_STATIC);
                if (sqlite3_step(rq) == SQLITE_ROW && sqlite3_column_text(rq, 0)) {
                    res = strdup((const char *)sqlite3_column_text(rq, 0));
                }
            }
            sqlite3_finalize(rq);
        }
        free(cfg_opts);
        free(avail_models);
    }
    if (res) {
        asv_send_result(srv, srv->db, id_json, res);
        free(res);
    } else {
        asv_send_error(srv, srv->db, id_json, -32603, "out of memory");
    }

cleanup:
    free(cwd);
    free(meta_db);
    free(fork_from);
    free(model);
    free(thinking);
    free(perm_mode);
    free(sys_replace);
    free(sys_append);
}

static void asv_handle_session_load(asv_server *srv, const char *id_json, const char *params) {
    char *req_sid = NULL, *cwd = NULL, *meta_db = NULL, *res = NULL;
    const char *use_cwd;
    char db_path[PATH_MAX] = "", resolved[64] = "", err[PIC_ERR_CAP] = "";
    struct stat st;
    pic_store s;
    asv_session *slot;

    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "params must be an object");
        return;
    }
    req_sid = asv_text(srv->db, "SELECT json_extract(?1, '$.sessionId') WHERE json_type(?1, '$.sessionId') = 'text'",
                       params, NULL, NULL);
    if (!req_sid || !*req_sid) {
        free(req_sid);
        asv_send_error(srv, srv->db, id_json, -32602, "sessionId is required");
        return;
    }
    cwd = asv_text(srv->db, "SELECT json_extract(?1, '$.cwd') WHERE json_type(?1, '$.cwd') = 'text'", params, NULL, NULL);
    meta_db = asv_text(srv->db, "SELECT json_extract(?1, '$._meta.pic.db') WHERE json_type(?1, '$._meta.pic.db') = 'text'",
                       params, NULL, NULL);
    use_cwd = cwd && *cwd ? cwd : srv->opts->workspace;
    if (!use_cwd || !*use_cwd || stat(use_cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        asv_send_error(srv, srv->db, id_json, -32602, "cwd must be an existing directory");
        goto cleanup;
    }
    if (asv_resolve_db(srv->opts, use_cwd, meta_db, 0, db_path, sizeof db_path, err, sizeof err) != 0) {
        asv_send_error(srv, srv->db, id_json, -32602, err);
        goto cleanup;
    }
    if (pic_open_narrow(&s, db_path) != 0) {
        (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "no journal for session");
        pic_close(&s);
        asv_send_error(srv, srv->db, id_json, -32602, err);
        goto cleanup;
    }
    if (pic_session_resolve(&s, req_sid, resolved, sizeof resolved) != 0) {
        (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "unknown session");
        pic_close(&s);
        asv_send_error(srv, srv->db, id_json, -32602, err);
        goto cleanup;
    }
    pic_close(&s);

    pthread_mutex_lock(&srv->state_mu);
    slot = asv_session_find(srv, resolved);
    if (slot) {
        asv_session_clear(slot);
        slot->used = 1;
        (void)snprintf(slot->id, sizeof slot->id, "%s", resolved);
    } else {
        slot = asv_session_alloc(srv);
        if (!slot) {
            pthread_mutex_unlock(&srv->state_mu);
            asv_send_error(srv, srv->db, id_json, -32000, "too many open ACP sessions");
            goto cleanup;
        }
        (void)snprintf(slot->id, sizeof slot->id, "%s", resolved);
    }
    (void)snprintf(slot->cwd, sizeof slot->cwd, "%s", use_cwd);
    (void)snprintf(slot->db_path, sizeof slot->db_path, "%s", db_path);
    pthread_mutex_unlock(&srv->state_mu);

    res = asv_text(srv->db, "SELECT json_object('sessionId', ?1)", resolved, NULL, NULL);
    if (res) {
        asv_send_result(srv, srv->db, id_json, res);
        free(res);
    } else {
        asv_send_error(srv, srv->db, id_json, -32603, "out of memory");
    }

cleanup:
    free(req_sid);
    free(cwd);
    free(meta_db);
}

static void asv_handle_session_set_mode(asv_server *srv, const char *id_json, const char *params) {
    char *req_sid = NULL, *mode_id = NULL;
    const char *pm;
    asv_session *slot;
    pic_store s;
    char err[PIC_ERR_CAP] = "";
    int sid_nul = 0, mode_nul = 0;
    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "params must be an object");
        return;
    }
    req_sid = asv_text_strict(
        srv->db, "SELECT json_extract(?1, '$.sessionId') WHERE json_type(?1, '$.sessionId') = 'text'", params,
        &sid_nul);
    mode_id = asv_text_strict(srv->db, "SELECT json_extract(?1, '$.modeId') WHERE json_type(?1, '$.modeId') = 'text'",
                              params, &mode_nul);
    if (sid_nul || mode_nul || !req_sid || !*req_sid || !mode_id || !*mode_id) {
        free(req_sid);
        free(mode_id);
        asv_send_error(srv, srv->db, id_json, -32602,
                       (sid_nul || mode_nul) ? "session/set_mode parameters cannot contain NUL bytes"
                                             : "session/set_mode requires sessionId and modeId");
        return;
    }
    slot = asv_session_find(srv, req_sid);
    pm = asv_acp_mode_to_perm(mode_id);
    free(req_sid);
    free(mode_id);
    if (!slot) {
        asv_send_error(srv, srv->db, id_json, -32602, "unknown sessionId");
        return;
    }
    if (!pm) {
        asv_send_error(srv, srv->db, id_json, -32602,
                       "unsupported modeId (expected default, ask-edits, plan, or bypassPermissions)");
        return;
    }
    if (asv_open_store(srv->opts, &s, slot->db_path) != 0) {
        (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "cannot open journal");
        pic_close(&s);
        asv_send_error(srv, srv->db, id_json, -32000, err);
        return;
    }
    if (pic_perm_set(&s, slot->id, pm) != 0) {
        (void)snprintf(err, sizeof err, "%s", s.err[0] ? s.err : "cannot set permission mode");
        pic_close(&s);
        asv_send_error(srv, srv->db, id_json, -32000, err);
        return;
    }
    pic_close(&s);
    asv_send_result(srv, srv->db, id_json, "{}");
}

static void asv_handle_session_set_config_option(asv_server *srv, const char *id_json, const char *params) {
    char *req_sid = NULL, *cfg_id = NULL, *val = NULL, *cfg_opts = NULL, *res = NULL;
    asv_session *slot;
    int sid_nul = 0, cid_nul = 0, val_nul = 0;
    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "params must be an object");
        return;
    }
    req_sid = asv_text_strict(
        srv->db, "SELECT json_extract(?1, '$.sessionId') WHERE json_type(?1, '$.sessionId') = 'text'", params,
        &sid_nul);
    cfg_id = asv_text_strict(
        srv->db, "SELECT json_extract(?1, '$.configId') WHERE json_type(?1, '$.configId') = 'text'", params, &cid_nul);
    val = asv_text_strict(srv->db, "SELECT json_extract(?1, '$.value') WHERE json_type(?1, '$.value') = 'text'", params,
                          &val_nul);
    if (sid_nul || cid_nul || val_nul || !req_sid || !*req_sid || !cfg_id || !*cfg_id || !val || !*val) {
        free(req_sid);
        free(cfg_id);
        free(val);
        asv_send_error(srv, srv->db, id_json, -32602,
                       (sid_nul || cid_nul || val_nul)
                           ? "session/set_config_option parameters cannot contain NUL bytes"
                           : "session/set_config_option requires sessionId, configId, and value");
        return;
    }
    slot = asv_session_find(srv, req_sid);
    free(req_sid);
    if (!slot) {
        free(cfg_id);
        free(val);
        asv_send_error(srv, srv->db, id_json, -32602, "unknown sessionId");
        return;
    }
    if (strcmp(cfg_id, "model") == 0) {
        if (!asv_text_safe(val, sizeof slot->model)) {
            free(cfg_id);
            free(val);
            asv_send_error(srv, srv->db, id_json, -32602, "invalid model value");
            return;
        }
        (void)snprintf(slot->model, sizeof slot->model, "%s", val);
    } else if (strcmp(cfg_id, "effort") == 0) {
        if (pic_thinking_index(val) < 0) {
            free(cfg_id);
            free(val);
            asv_send_error(srv, srv->db, id_json, -32602,
                           "invalid effort (expected off, minimal, low, medium, high, xhigh, or max)");
            return;
        }
        (void)snprintf(slot->thinking, sizeof slot->thinking, "%s", val);
    } else {
        free(cfg_id);
        free(val);
        asv_send_error(srv, srv->db, id_json, -32602, "unsupported configId (expected model or effort)");
        return;
    }
    free(cfg_id);
    free(val);
    cfg_opts = asv_config_options_json(srv->db, srv, slot, NULL);
    if (cfg_opts) {
        res = asv_text(srv->db, "SELECT json_object('configOptions', json(?1))", cfg_opts, NULL, NULL);
        free(cfg_opts);
    }
    if (res) {
        asv_send_result(srv, srv->db, id_json, res);
        free(res);
    } else {
        asv_send_error(srv, srv->db, id_json, -32603, "out of memory");
    }
}

static void asv_handle_session_set_model(asv_server *srv, const char *id_json, const char *params) {
    char *req_sid = NULL, *model_id = NULL;
    asv_session *slot;
    int sid_nul = 0, mdl_nul = 0;
    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "params must be an object");
        return;
    }
    req_sid = asv_text_strict(
        srv->db, "SELECT json_extract(?1, '$.sessionId') WHERE json_type(?1, '$.sessionId') = 'text'", params,
        &sid_nul);
    model_id = asv_text_strict(
        srv->db, "SELECT json_extract(?1, '$.modelId') WHERE json_type(?1, '$.modelId') = 'text'", params, &mdl_nul);
    if (sid_nul || mdl_nul || !req_sid || !*req_sid || !model_id || !*model_id) {
        free(req_sid);
        free(model_id);
        asv_send_error(srv, srv->db, id_json, -32602,
                       (sid_nul || mdl_nul) ? "session/set_model parameters cannot contain NUL bytes"
                                            : "session/set_model requires sessionId and modelId");
        return;
    }
    slot = asv_session_find(srv, req_sid);
    free(req_sid);
    if (!slot) {
        free(model_id);
        asv_send_error(srv, srv->db, id_json, -32602, "unknown sessionId");
        return;
    }
    if (!asv_text_safe(model_id, sizeof slot->model)) {
        free(model_id);
        asv_send_error(srv, srv->db, id_json, -32602, "invalid modelId");
        return;
    }
    (void)snprintf(slot->model, sizeof slot->model, "%s", model_id);
    free(model_id);
    asv_send_result(srv, srv->db, id_json, "{}");
}

static void asv_handle_session_close(asv_server *srv, const char *id_json, const char *params) {
    char *req_sid;
    asv_session *slot;
    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "params must be an object");
        return;
    }
    req_sid = asv_text(srv->db, "SELECT json_extract(?1, '$.sessionId') WHERE json_type(?1, '$.sessionId') = 'text'",
                       params, NULL, NULL);
    if (!req_sid || !*req_sid) {
        free(req_sid);
        asv_send_error(srv, srv->db, id_json, -32602, "sessionId is required");
        return;
    }
    pthread_mutex_lock(&srv->state_mu);
    slot = asv_session_find(srv, req_sid);
    if (slot) {
        asv_session_clear(slot);
    }
    asv_perms_drop_session(srv, req_sid);
    pthread_mutex_unlock(&srv->state_mu);
    free(req_sid);
    asv_send_result(srv, srv->db, id_json, "{}");
}

static void asv_handle_session_list(asv_server *srv, const char *id_json, const char *params) {
    char *cwd = NULL, *meta_db = NULL;
    const char *use_cwd;
    char db_path[PATH_MAX] = "", err[PIC_ERR_CAP] = "";
    pic_store s;
    sqlite3_stmt *q = NULL;
    char *arr = NULL;

    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "params must be an object");
        return;
    }
    cwd = asv_text(srv->db, "SELECT json_extract(?1, '$.cwd') WHERE json_type(?1, '$.cwd') = 'text'", params, NULL,
                   NULL);
    meta_db = asv_text(
        srv->db, "SELECT json_extract(?1, '$._meta.pic.db') WHERE json_type(?1, '$._meta.pic.db') = 'text'", params,
        NULL, NULL);
    use_cwd = cwd && *cwd ? cwd : srv->opts->workspace;
    if (asv_resolve_db(srv->opts, use_cwd, meta_db, 0, db_path, sizeof db_path, err, sizeof err) != 0) {
        free(cwd);
        free(meta_db);
        asv_send_error(srv, srv->db, id_json, -32602, err);
        return;
    }
    if (pic_open_narrow(&s, db_path) != 0) {
        pic_close(&s);
        free(cwd);
        free(meta_db);
        asv_send_result(srv, srv->db, id_json, "{\"sessions\":[]}");
        return;
    }
    if (sqlite3_prepare_v2(
            s.db,
            "SELECT json_object('sessions', coalesce(json_group_array(json_object("
            "  'sessionId', id, 'cwd', ?1, 'title', title)), json('[]')))"
            " FROM (SELECT s.id, coalesce(" PIC_TITLE_SQL("s") ", '') AS title"
            "  FROM pic_session s WHERE " PIC_LISTED_SQL("s") " ORDER BY s.updated_ms DESC, s.rowid DESC LIMIT 100)",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, use_cwd ? use_cwd : "", -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            arr = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    pic_close(&s);
    free(cwd);
    free(meta_db);
    if (arr) {
        asv_send_result(srv, srv->db, id_json, arr);
        free(arr);
    } else {
        asv_send_result(srv, srv->db, id_json, "{\"sessions\":[]}");
    }
}

/* Extracts concatenated text blocks from params.prompt array. Returns malloc'd string or NULL. */
static char *asv_extract_prompt(sqlite3 *db, const char *params) {
    sqlite3_stmt *q = NULL;
    sqlite3_str *b = NULL;
    int any = 0;
    char *raw, *out = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT json_extract(value, '$.text') FROM json_each(?1, '$.prompt')"
            " WHERE json_type(?1, '$.prompt') = 'array'"
            " AND json_type(value) = 'object' AND json_extract(value, '$.type') = 'text'"
            " AND json_type(value, '$.text') = 'text'",
            -1, &q, NULL) != SQLITE_OK) {
        return NULL;
    }
    sqlite3_bind_text(q, 1, params, -1, SQLITE_STATIC);
    b = sqlite3_str_new(NULL);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *txt = (const char *)sqlite3_column_text(q, 0);
        if (txt) {
            if (any) {
                sqlite3_str_appendall(b, "\n");
            }
            sqlite3_str_appendall(b, txt);
            any = 1;
        }
    }
    sqlite3_finalize(q);
    raw = sqlite3_str_finish(b);
    if (any && raw && raw[0]) {
        out = strdup(raw);
    }
    sqlite3_free(raw);
    return out;
}

static void asv_free_images(pic_image *imgs, unsigned char **bufs, char **mimes, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(bufs ? bufs[i] : NULL);
        free(mimes ? mimes[i] : NULL);
    }
    free(imgs);
    free(bufs);
    free(mimes);
}

/* Extracts {"type":"image","data":BASE64,"mimeType":TYPE} blocks from params.prompt.
 * Returns 0 on success (with *n_out = 0 when none are present), or -1 with err. */
static int asv_extract_images(sqlite3 *db, const char *params, pic_image **imgs_out, unsigned char ***bufs_out,
                              char ***mimes_out, size_t *n_out, char *err, size_t errcap) {
    sqlite3_stmt *q = NULL;
    pic_image *imgs = NULL;
    unsigned char **bufs = NULL;
    char **mimes = NULL;
    size_t n = 0;
    *imgs_out = NULL;
    *bufs_out = NULL;
    *mimes_out = NULL;
    *n_out = 0;
    if (sqlite3_prepare_v2(
            db,
            "SELECT json_extract(value, '$.mimeType'), json_extract(value, '$.data')"
            " FROM json_each(?1, '$.prompt')"
            " WHERE json_type(?1, '$.prompt') = 'array'"
            " AND json_type(value) = 'object' AND json_extract(value, '$.type') = 'image'",
            -1, &q, NULL) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_text(q, 1, params, -1, SQLITE_STATIC);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *mime = (const char *)sqlite3_column_text(q, 0);
        const char *b64 = (const char *)sqlite3_column_text(q, 1);
        size_t blen, raw_len;
        unsigned char *raw;
        char *mcopy;
        pic_image *ni;
        unsigned char **nb;
        char **nm;
        if (n >= PIC_REQUEST_IMAGES) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "at most %d images per prompt", PIC_REQUEST_IMAGES);
            }
            sqlite3_finalize(q);
            asv_free_images(imgs, bufs, mimes, n);
            return -1;
        }
        if (!b64 || !*b64) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "image block is missing base64 data");
            }
            sqlite3_finalize(q);
            asv_free_images(imgs, bufs, mimes, n);
            return -1;
        }
        blen = strlen(b64);
        raw = malloc((blen / 4) * 3 + 4);
        if (!raw) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            sqlite3_finalize(q);
            asv_free_images(imgs, bufs, mimes, n);
            return -1;
        }
        raw_len = pic_base64_decode(b64, blen, raw);
        if (raw_len == (size_t)-1 || raw_len == 0) {
            free(raw);
            if (err && errcap) {
                (void)snprintf(err, errcap, "image block has invalid base64 data");
            }
            sqlite3_finalize(q);
            asv_free_images(imgs, bufs, mimes, n);
            return -1;
        }
        mcopy = (mime && *mime) ? strdup(mime) : NULL;
        if (mime && *mime && !mcopy) {
            free(raw);
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            sqlite3_finalize(q);
            asv_free_images(imgs, bufs, mimes, n);
            return -1;
        }
        ni = realloc(imgs, (n + 1) * sizeof *imgs);
        nb = realloc(bufs, (n + 1) * sizeof *bufs);
        nm = realloc(mimes, (n + 1) * sizeof *mimes);
        if (!ni || !nb || !nm) {
            if (ni) {
                imgs = ni;
            }
            if (nb) {
                bufs = nb;
            }
            if (nm) {
                mimes = nm;
            }
            free(raw);
            free(mcopy);
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            sqlite3_finalize(q);
            asv_free_images(imgs, bufs, mimes, n);
            return -1;
        }
        imgs = ni;
        bufs = nb;
        mimes = nm;
        memset(&imgs[n], 0, sizeof imgs[n]);
        imgs[n].mime = mcopy;
        imgs[n].data = raw;
        imgs[n].len = raw_len;
        bufs[n] = raw;
        mimes[n] = mcopy;
        n++;
    }
    sqlite3_finalize(q);
    *imgs_out = imgs;
    *bufs_out = bufs;
    *mimes_out = mimes;
    *n_out = n;
    return 0;
}

static int asv_handle_session_prompt(asv_server *srv, asv_reader *reader, const char *id_json, const char *params,
                                     int *eof_out) {
    char *req_sid = NULL, *prompt_text = NULL;
    pic_image *images = NULL;
    unsigned char **img_bufs = NULL;
    char **img_mimes = NULL;
    size_t nimages = 0;
    char ierr[PIC_ERR_CAP] = "";
    asv_session *sess;
    int done_pipe[2] = {-1, -1};
    pthread_t th;
    asv_worker w;
    const char *appends[PIC_SYSTEM_APPEND_MAX];
    size_t nappend = 0;
    int cancel_seen = 0;

    if (!params || asv_int(srv->db, "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'", params, 0) != 1) {
        asv_send_error(srv, srv->db, id_json, -32602, "session/prompt params must be an object");
        return 0;
    }
    req_sid = asv_text(srv->db, "SELECT json_extract(?1, '$.sessionId') WHERE json_type(?1, '$.sessionId') = 'text'",
                       params, NULL, NULL);
    sess = asv_session_find(srv, req_sid);
    free(req_sid);
    if (!sess) {
        asv_send_error(srv, srv->db, id_json, -32602, "unknown sessionId");
        return 0;
    }
    prompt_text = asv_extract_prompt(srv->db, params);
    if (asv_extract_images(srv->db, params, &images, &img_bufs, &img_mimes, &nimages, ierr, sizeof ierr) != 0) {
        free(prompt_text);
        asv_send_error(srv, srv->db, id_json, -32602, ierr[0] ? ierr : "invalid image in prompt");
        return 0;
    }
    if ((!prompt_text || !*prompt_text) && nimages == 0) {
        free(prompt_text);
        asv_free_images(images, img_bufs, img_mimes, nimages);
        asv_send_error(srv, srv->db, id_json, -32602, "prompt must contain at least one non-empty text or image block");
        return 0;
    }
    if (!prompt_text) {
        prompt_text = strdup("");
        if (!prompt_text) {
            asv_free_images(images, img_bufs, img_mimes, nimages);
            asv_send_error(srv, srv->db, id_json, -32603, "out of memory");
            return 0;
        }
    }
    if (pipe(done_pipe) != 0) {
        free(prompt_text);
        asv_free_images(images, img_bufs, img_mimes, nimages);
        asv_send_error(srv, srv->db, id_json, -32603, "cannot create wakeup pipe");
        return 0;
    }
    (void)fcntl(done_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(done_pipe[1], F_SETFD, FD_CLOEXEC);

    /* Apply per-session system prompt override/append strictly as literal text (never read as paths). */
    if (sess->sys_append && *sess->sys_append) {
        appends[nappend++] = sess->sys_append;
    }
    pic_system_prompt_literal(sess->sys_replace && *sess->sys_replace ? sess->sys_replace : NULL, appends, nappend);

    memset(&w, 0, sizeof w);
    w.srv = srv;
    w.sess = sess;
    w.prompt_text = prompt_text;
    w.images = images;
    w.nimages = nimages;
    w.done_fd = done_pipe[1];

    pic_interrupt_reset();
    pthread_mutex_lock(&srv->state_mu);
    srv->prompt_active = 1;
    srv->cancel_requested = 0;
    (void)snprintf(srv->active_session, sizeof srv->active_session, "%s", sess->id);
    asv_perms_drop_turn(srv);
    pthread_mutex_unlock(&srv->state_mu);

    if (pthread_create(&th, NULL, asv_prompt_worker, &w) != 0) {
        pthread_mutex_lock(&srv->state_mu);
        srv->prompt_active = 0;
        srv->active_session[0] = '\0';
        pthread_mutex_unlock(&srv->state_mu);
        pic_system_prompt_literal(NULL, NULL, 0);
        close(done_pipe[0]);
        close(done_pipe[1]);
        free(prompt_text);
        asv_free_images(images, img_bufs, img_mimes, nimages);
        asv_send_error(srv, srv->db, id_json, -32603, "cannot start prompt worker thread");
        return 0;
    }

    /* Main thread stays live on stdin to service session/cancel, permission replies, and EOF. */
    for (;;) {
        char *line = NULL;
        int woke = 0, bad_line = 0;
        int rrc = asv_read_line(reader, done_pipe[0], &line, &woke, &bad_line);
        if (rrc == 0 && woke) {
            break;
        }
        if (rrc < 0) {
            *eof_out = 1;
            pthread_mutex_lock(&srv->state_mu);
            srv->cancel_requested = 1;
            pthread_mutex_unlock(&srv->state_mu);
            pic_interrupted = 1;
            pic_interrupt_notify();
            break;
        }
        if (bad_line) {
            asv_send_error(srv, srv->db, NULL, -32700,
                           bad_line == 2 ? "Parse error: NUL byte in message"
                                         : "Parse error: message exceeds 32 MB limit");
            continue;
        }
        if (!line || !*line) {
            free(line);
            continue;
        }
        if (asv_try_handle_perm_reply(srv, line)) {
            free(line);
            continue;
        }
        /* Check for session/cancel notification matching this active session. */
        {
            char *method = asv_text(srv->db, "SELECT json_extract(?1, '$.method') WHERE json_valid(?1)", line, NULL,
                                    NULL);
            if (method && strcmp(method, "session/cancel") == 0) {
                char *csid = asv_text(srv->db, "SELECT json_extract(?1, '$.params.sessionId')", line, NULL, NULL);
                if (!csid || !*csid || strcmp(csid, sess->id) == 0) {
                    pthread_mutex_lock(&srv->state_mu);
                    srv->cancel_requested = 1;
                    pthread_mutex_unlock(&srv->state_mu);
                    pic_interrupted = 1;
                    pic_interrupt_notify();
                }
                free(csid);
                free(method);
                free(line);
                continue;
            }
            free(method);
        }
        /* Queue any other pipelined message to process right after this turn finishes. */
        asv_queue_push(srv, line);
    }

    pthread_join(th, NULL);
    close(done_pipe[0]);
    close(done_pipe[1]);

    pthread_mutex_lock(&srv->state_mu);
    cancel_seen = srv->cancel_requested;
    srv->prompt_active = 0;
    srv->cancel_requested = 0;
    srv->active_session[0] = '\0';
    asv_perms_drop_turn(srv);
    pthread_mutex_unlock(&srv->state_mu);

    pic_interrupt_reset();
    pic_system_prompt_literal(NULL, NULL, 0);
    free(prompt_text);
    asv_free_images(images, img_bufs, img_mimes, nimages);

    if (*eof_out) {
        return 0;
    }

    {
        int is_cancelled = w.agent_cancelled || strcmp(w.err, "cancelled") == 0 || (w.run_rc != 0 && cancel_seen);
        int is_refusal = strcmp(w.last_msg_stop, "refusal") == 0;
        int is_req_cap = strcmp(w.agent_stop_reason, "request_cap") == 0;
        if (!is_cancelled && !is_refusal && !is_req_cap && w.run_rc != 0) {
            asv_send_error(srv, srv->db, id_json, -32000, w.err[0] ? w.err : "prompt execution failed");
        } else {
            const char *stop_reason = is_cancelled                             ? "cancelled"
                                      : is_refusal                             ? "refusal"
                                      : is_req_cap                             ? "max_turn_requests"
                                      : strcmp(w.last_msg_stop, "length") == 0 ? "max_tokens"
                                                                               : "end_turn";
            sqlite3_stmt *q = NULL;
            char *res = NULL;
            const char *sql = w.has_cost
                                  ? "SELECT json_object('stopReason', ?1, 'usage',"
                                    " json_object('inputTokens', ?2, 'outputTokens', ?3, 'costUsd', ?4))"
                                  : "SELECT json_object('stopReason', ?1, 'usage',"
                                    " json_object('inputTokens', ?2, 'outputTokens', ?3))";
            if (sqlite3_prepare_v2(srv->db, sql, -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, stop_reason, -1, SQLITE_STATIC);
                sqlite3_bind_int64(q, 2, w.input_tokens);
                sqlite3_bind_int64(q, 3, w.output_tokens);
                if (w.has_cost) {
                    sqlite3_bind_double(q, 4, w.cost_usd);
                }
                if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                    res = strdup((const char *)sqlite3_column_text(q, 0));
                }
            }
            sqlite3_finalize(q);
            if (res) {
                asv_send_result(srv, srv->db, id_json, res);
                free(res);
            } else {
                asv_send_error(srv, srv->db, id_json, -32603, "out of memory");
            }
        }
    }
    return 0;
}

static void asv_dispatch_line(asv_server *srv, asv_reader *reader, const char *line, int *eof_out) {
    char *id_json = NULL, *method = NULL, *params = NULL;
    int valid_obj, has_id;
    if (!line || !*line) {
        return;
    }
    if (asv_int(srv->db, "SELECT 1 WHERE json_valid(?1)", line, 0) != 1) {
        asv_send_error(srv, srv->db, NULL, -32700, "Parse error");
        return;
    }
    valid_obj = asv_int(srv->db, "SELECT 1 WHERE json_type(?1) = 'object'", line, 0) == 1;
    if (!valid_obj) {
        asv_send_error(srv, srv->db, NULL, -32600, "Invalid Request");
        return;
    }
    id_json = asv_text(
        srv->db,
        "SELECT json_quote(json_extract(?1, '$.id')) WHERE json_type(?1, '$.id') IN ('integer', 'text', 'real')",
        line, NULL, NULL);
    has_id = asv_int(srv->db, "SELECT 1 WHERE json_type(?1, '$.id') IS NOT NULL", line, 0) == 1;
    method = asv_text(srv->db, "SELECT json_extract(?1, '$.method') WHERE json_type(?1, '$.method') = 'text'", line,
                      NULL, NULL);
    if (!method) {
        /* A subagent's permission request can be answered between turns. */
        if (asv_try_handle_perm_reply(srv, line)) {
            free(id_json);
            return;
        }
        /* Late response to an already-settled server request: ignore silently. */
        if (has_id && (asv_int(srv->db, "SELECT 1 WHERE json_type(?1, '$.result') IS NOT NULL OR json_type(?1, '$.error') = 'object'",
                               line, 0) == 1)) {
            free(id_json);
            return;
        }
        asv_send_error(srv, srv->db, id_json, -32600, "Invalid Request");
        free(id_json);
        return;
    }
    if (has_id && !id_json) {
        asv_send_error(srv, srv->db, NULL, -32600, "Invalid Request: unsupported id type");
        free(method);
        return;
    }
    params = asv_text(srv->db,
                      "SELECT CASE WHEN json_type(?1, '$.params') IS NULL THEN '{}' ELSE ?1 -> '$.params' END",
                      line, NULL, NULL);
    if (!id_json) {
        /* Notification: session/cancel outside an active prompt or initialized -> no response. */
        free(params);
        free(method);
        return;
    }
    if (strcmp(method, "initialize") == 0) {
        asv_handle_initialize(srv, id_json, params);
    } else if (strcmp(method, "ping") == 0) {
        asv_send_result(srv, srv->db, id_json, "{}");
    } else if (strncmp(method, "session/", 8) == 0 && !srv->initialized) {
        asv_send_error(srv, srv->db, id_json, -32002, "Server not initialized: call initialize first");
    } else if (strcmp(method, "session/new") == 0) {
        asv_handle_session_new(srv, id_json, params);
    } else if (strcmp(method, "session/load") == 0 || strcmp(method, "session/resume") == 0) {
        asv_handle_session_load(srv, id_json, params);
    } else if (strcmp(method, "session/close") == 0) {
        asv_handle_session_close(srv, id_json, params);
    } else if (strcmp(method, "session/set_mode") == 0) {
        asv_handle_session_set_mode(srv, id_json, params);
    } else if (strcmp(method, "session/set_config_option") == 0) {
        asv_handle_session_set_config_option(srv, id_json, params);
    } else if (strcmp(method, "session/set_model") == 0) {
        asv_handle_session_set_model(srv, id_json, params);
    } else if (strcmp(method, "session/list") == 0) {
        asv_handle_session_list(srv, id_json, params);
    } else if (strcmp(method, "session/prompt") == 0) {
        (void)asv_handle_session_prompt(srv, reader, id_json, params, eof_out);
    } else {
        char why[192];
        (void)snprintf(why, sizeof why, "Method not found: %.120s", method);
        asv_send_error(srv, srv->db, id_json, -32601, why);
    }
    free(params);
    free(method);
    free(id_json);
}

int pic_acp_serve(const pic_acp_serve_opts *opts) {
    asv_server srv;
    asv_reader reader;
    int fd, eof = 0;

    if (!opts) {
        fputs("pic: acp server missing options\n", stderr);
        return 1;
    }
    (void)signal(SIGPIPE, SIG_IGN);

    memset(&srv, 0, sizeof srv);
    srv.opts = opts;
    fd = dup(STDOUT_FILENO);
    if (fd < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0 || !(srv.out = fdopen(fd, "w")) ||
        sqlite3_open(":memory:", &srv.db) != SQLITE_OK) {
        if (fd >= 0 && !srv.out) {
            close(fd);
        }
        if (srv.out) {
            fclose(srv.out);
        }
        sqlite3_close(srv.db);
        fputs("pic: acp server cannot start\n", stderr);
        return 1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    pthread_mutex_init(&srv.out_mu, NULL);
    pthread_mutex_init(&srv.state_mu, NULL);
    pic_par_disable(1); /* multithreaded server: avoid fork()-without-exec() in toolpar */
    pic_store_role("pic acp", 0);
    pic_store_origin("agent", pic_store_parent_get());
    pic_ask_on_open(asv_on_ask_open, &srv);

    asv_reader_init(&reader, STDIN_FILENO);
    while (!eof) {
        char *line = asv_queue_pop(&srv);
        if (!line) {
            int bad_line = 0;
            int rrc = asv_read_line(&reader, -1, &line, NULL, &bad_line);
            if (rrc < 0) {
                break;
            }
            if (bad_line) {
                asv_send_error(&srv, srv.db, NULL, -32700,
                               bad_line == 2 ? "Parse error: NUL byte in message"
                                             : "Parse error: message exceeds 32 MB limit");
                continue;
            }
        }
        asv_dispatch_line(&srv, &reader, line, &eof);
        free(line);
    }

    pthread_mutex_lock(&srv.state_mu);
    srv.closing = 1;
    pthread_mutex_unlock(&srv.state_mu);
    pic_subagent_shutdown();
    pic_ask_on_open(NULL, NULL);
    while (srv.q_head) {
        free(asv_queue_pop(&srv));
    }
    for (size_t i = 0; i < ASV_SESSIONS_MAX; i++) {
        if (srv.sessions[i].used) {
            asv_session_clear(&srv.sessions[i]);
        }
    }
    asv_reader_free(&reader);
    pic_par_disable(0);
    pthread_mutex_destroy(&srv.state_mu);
    pthread_mutex_destroy(&srv.out_mu);
    fclose(srv.out);
    sqlite3_close(srv.db);
    return 0;
}
