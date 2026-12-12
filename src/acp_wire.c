/* The ACP v1 protocol over remote HTTP+SSE or a pluggable stdio seam (acp_wire.h).
 * Zero POSIX process calls live here: this file compiles cleanly in hosted and no-OS builds. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "acp_wire.h"
#include "help.h"
#include "http.h"
#include "input.h"
#include "net.h"
#include "platform.h"
#include "sqlite3.h"
#include "sse.h"
#include "stripctl.h"

#define AW_BODY_CAP (32u << 20)
#define AW_TEXT_CAP (16u << 20)
#define AW_CAPS_CAP 65536u
#define AW_DEFAULT_TIMEOUT_MS 30000

static const pic_acp_pipe_ops *aw_pipes;

void pic_acp_pipe_register(const pic_acp_pipe_ops *ops) { aw_pipes = ops; }
int pic_acp_stdio_available(void) { return aw_pipes != NULL && aw_pipes->start != NULL; }

struct pic_acp_conn {
    char name[64];
    char *url;
    char *ca_file;
    char *auth_header; /* wiped before free */
    int timeout_ms;
    sqlite3 *db; /* :memory:, for SQLite JSON functions */
    pic_net *net;
    pic_acp_pipe *pipe;
    char http_session[256];
    char agent_name[128];
    char agent_version[64];
    int protocol_version;
    char *capabilities;
    int supports_spec_system_prompt;
    int supports_meta_system_prompt;
    int supports_load_session;
    int supports_resume_session;
    char active_model[128];
    char active_effort[64];
    char available_models[1024];
    char available_efforts[256];
    char current_mode[64];
    char available_modes[16][64];
    size_t navailable_modes;
    int has_config_model;
    int has_config_effort;
    int has_session_models;
    long long next_id;
};

static void aw_wipe(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--) {
        *v++ = 0;
    }
}

static void aw_sanitize_impl(const char *src, char *out, size_t cap, size_t max_bytes, int keep_nl) {
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    size_t n = 0, limit;
    if (!out || !cap) {
        return;
    }
    limit = cap - 1;
    if (max_bytes > 0 && max_bytes < limit) {
        limit = max_bytes;
    }
    while (*p && n < limit) {
        if ((p[0] == 0x1b && p[1] == '[') || (p[0] == 0xc2 && p[1] == 0x9b)) {
            p += 2;
            while (*p >= 0x20 && *p <= 0x3f) {
                p++;
            }
            if (*p >= 0x40 && *p <= 0x7e) {
                p++;
            }
            continue;
        }
        if ((p[0] == 0x1b && p[1] == ']') || (p[0] == 0xc2 && p[1] == 0x9d)) {
            p += 2;
            while (*p && *p != 0x07) {
                if ((p[0] == 0x1b && p[1] == '\\') || (p[0] == 0xc2 && p[1] == 0x9c)) {
                    p += 2;
                    break;
                }
                p++;
            }
            if (*p == 0x07) {
                p++;
            }
            continue;
        }
        if (p[0] == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) {
            p += 2;
            continue;
        }
        if (p[0] < 0x20 || p[0] == 0x7f) {
            if (keep_nl && (p[0] == '\n' || p[0] == '\t')) {
                out[n++] = (char)*p++;
                continue;
            }
            p++;
            continue;
        }
        if (p[0] >= 0x80) {
            size_t clen = (p[0] >= 0xc2 && p[0] <= 0xdf && (p[1] & 0xc0) == 0x80)                                  ? 2
                          : (p[0] >= 0xe0 && p[0] <= 0xef && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80)       ? 3
                          : (p[0] >= 0xf0 && p[0] <= 0xf4 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 &&
                             (p[3] & 0xc0) == 0x80)
                              ? 4
                              : 0;
            unsigned long cp = 0;
            if (clen == 0) {
                p++;
                continue;
            }
            cp = clen == 2 ? (unsigned long)(p[0] & 0x1fu)
                 : clen == 3 ? (unsigned long)(p[0] & 0x0fu)
                             : (unsigned long)(p[0] & 0x07u);
            for (size_t k = 1; k < clen; k++) {
                cp = (cp << 6) | (unsigned long)(p[k] & 0x3fu);
            }
            if (pic_cp_steers(cp)) {
                p += clen;
                continue;
            }
            if (n + clen > limit) {
                break;
            }
            memcpy(out + n, p, clen);
            n += clen;
            p += clen;
            continue;
        }
        out[n++] = (char)*p++;
    }
    out[n] = '\0';
}

void pic_acp_sanitize(const char *src, char *out, size_t cap, size_t max_bytes) {
    aw_sanitize_impl(src, out, cap, max_bytes, 0);
}

void pic_acp_sanitize_multiline(const char *src, char *out, size_t cap, size_t max_bytes) {
    aw_sanitize_impl(src, out, cap, max_bytes, 1);
}

/* ---- workspace path containment & bounded file read ---------------------------------------- */

static int aw_has_prefix_path(const char *root, const char *cand) {
    size_t rlen = strlen(root);
    if (strcmp(root, "/") == 0) {
        return cand[0] == '/';
    }
    if (strncmp(cand, root, rlen) != 0) {
        return 0;
    }
    return cand[rlen] == '\0' || cand[rlen] == '/';
}

int pic_acp_path_in_workspace(const char *workspace, const char *req_path, int for_write, char *out, size_t cap,
                              char *err, size_t errcap) {
    char root_real[PATH_MAX], joined[PATH_MAX], target_real[PATH_MAX];
    size_t rlen;
    if (out && cap) {
        out[0] = '\0';
    }
    if (!workspace || !*workspace || !req_path || !*req_path) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "empty workspace or path");
        }
        return -1;
    }
    for (const char *p = req_path; *p; p++) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "path contains a control character");
            }
            return -1;
        }
    }
    if (!realpath(workspace, root_real)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot resolve workspace: %s", strerror(errno));
        }
        return -1;
    }
    if (req_path[0] == '/') {
        if (strlen(req_path) >= sizeof joined) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "path is too long");
            }
            return -1;
        }
        (void)snprintf(joined, sizeof joined, "%s", req_path);
    } else {
        int n = snprintf(joined, sizeof joined, "%s/%s", root_real, req_path);
        if (n < 0 || (size_t)n >= sizeof joined) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "path is too long");
            }
            return -1;
        }
    }
    if (realpath(joined, target_real)) {
        if (!aw_has_prefix_path(root_real, target_real)) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "path escapes workspace");
            }
            return -1;
        }
        rlen = strlen(target_real);
        if (!out || rlen >= cap) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "resolved path does not fit output buffer");
            }
            return -1;
        }
        memcpy(out, target_real, rlen + 1);
        return 0;
    }
    if (!for_write) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot resolve path: %s", strerror(errno));
        }
        return -1;
    }
    /* For write to a new file: verify parent resolves inside workspace and leaf is safe. */
    {
        char *slash = strrchr(joined, '/');
        char parent_real[PATH_MAX];
        const char *leaf;
        struct stat st;
        int n;
        if (!slash) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "invalid path");
            }
            return -1;
        }
        leaf = slash + 1;
        if (!*leaf || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "invalid file name");
            }
            return -1;
        }
        if (slash == joined) {
            (void)snprintf(parent_real, sizeof parent_real, "/");
        } else {
            *slash = '\0';
            if (!realpath(joined, parent_real)) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "parent directory does not exist: %s", strerror(errno));
                }
                return -1;
            }
        }
        if (!aw_has_prefix_path(root_real, parent_real)) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "path escapes workspace");
            }
            return -1;
        }
        n = snprintf(target_real, sizeof target_real, "%s/%s", strcmp(parent_real, "/") == 0 ? "" : parent_real, leaf);
        if (n < 0 || (size_t)n >= sizeof target_real) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "resolved path is too long");
            }
            return -1;
        }
        if (lstat(target_real, &st) == 0 && S_ISLNK(st.st_mode)) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "refusing dangling symlink target");
            }
            return -1;
        }
        rlen = (size_t)n;
        if (!out || rlen >= cap) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "resolved path does not fit output buffer");
            }
            return -1;
        }
        memcpy(out, target_real, rlen + 1);
        return 0;
    }
}

static int aw_open_regular_nofollow(const char *path, struct stat *st_out, char *err, size_t errcap) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot open file: %s", strerror(errno));
        }
        return -1;
    }
    if (fstat(fd, st_out) != 0) {
        int saved = errno;
        (void)close(fd);
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot stat file: %s", strerror(saved));
        }
        return -1;
    }
    if (!S_ISREG(st_out->st_mode)) {
        (void)close(fd);
        if (err && errcap) {
            (void)snprintf(err, errcap, "not a regular file");
        }
        return -1;
    }
    return fd;
}

int pic_acp_fs_read_file(const char *workspace, const char *req_path, int line, int limit, char **content_out,
                         size_t *len_out, char *err, size_t errcap) {
    char resolved[PATH_MAX];
    struct stat st;
    int fd;
    FILE *f;
    char *raw = NULL;
    size_t got = 0, cap;
    if (content_out) {
        *content_out = NULL;
    }
    if (len_out) {
        *len_out = 0;
    }
    if (pic_acp_path_in_workspace(workspace, req_path, 0, resolved, sizeof resolved, err, errcap) != 0) {
        return -1;
    }
    fd = aw_open_regular_nofollow(resolved, &st, err, errcap);
    if (fd < 0) {
        return -1;
    }
    cap = st.st_size > 0 ? (size_t)st.st_size : 0;
    if (cap > PIC_ACP_FS_READ_CAP) {
        cap = PIC_ACP_FS_READ_CAP;
    }
    if (!(f = fdopen(fd, "rb"))) {
        int saved = errno;
        (void)close(fd);
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot open file: %s", strerror(saved));
        }
        return -1;
    }
    if (!(raw = malloc(cap + 1))) {
        (void)fclose(f);
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    if (cap > 0) {
        got = fread(raw, 1, cap, f);
    }
    if (ferror(f)) {
        int saved = errno;
        (void)fclose(f);
        free(raw);
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot read file: %s", strerror(saved));
        }
        return -1;
    }
    (void)fclose(f);
    raw[got] = '\0';
    if (!pic_utf8_valid(raw, got)) {
        size_t slen = 0;
        char *clean = pic_utf8_sanitize(raw, got, &slen);
        free(raw);
        if (!clean) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            return -1;
        }
        raw = clean;
        got = slen;
    }
    /* Optional 1-based line + limit slice. */
    if (line > 1 || limit > 0) {
        int cur = 1, kept = 0, start_line = line > 1 ? line : 1;
        const char *p = raw, *begin = NULL, *end = raw + got;
        while (p < raw + got) {
            if (cur == start_line && !begin) {
                begin = p;
            }
            const char *nl = memchr(p, '\n', (size_t)(raw + got - p));
            const char *next = nl ? nl + 1 : raw + got;
            if (begin) {
                kept++;
                if (limit > 0 && kept >= limit) {
                    end = next;
                    break;
                }
            }
            cur++;
            p = next;
        }
        if (!begin) {
            begin = end = raw + got;
        }
        {
            size_t slen = (size_t)(end - begin);
            char *sliced = malloc(slen + 1);
            if (!sliced) {
                free(raw);
                if (err && errcap) {
                    (void)snprintf(err, errcap, "out of memory");
                }
                return -1;
            }
            if (slen > 0) {
                memcpy(sliced, begin, slen);
            }
            sliced[slen] = '\0';
            free(raw);
            raw = sliced;
            got = slen;
        }
    }
    if (content_out) {
        *content_out = raw;
    } else {
        free(raw);
    }
    if (len_out) {
        *len_out = got;
    }
    return 0;
}

/* ---- SQLite JSON helpers ------------------------------------------------------------------- */

static char *aw_text(sqlite3 *db, const char *sql, const char *a, const char *b) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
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
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

static long long aw_int(sqlite3 *db, const char *sql, const char *a, long long dflt) {
    char *v = aw_text(db, sql, a, NULL);
    long long n = v ? strtoll(v, NULL, 10) : dflt;
    free(v);
    return n;
}

/* Extracts a non-negative numeric JSON value (integer or finite non-negative float); rejects
 * non-numeric JSON types (strings, objects, arrays, booleans, null) by returning DFLT. */
static long long aw_nonneg_int(sqlite3 *db, const char *sql, const char *a, long long dflt) {
    sqlite3_stmt *q = NULL;
    long long out = dflt;
    if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, a, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            int ty = sqlite3_column_type(q, 0);
            if (ty == SQLITE_INTEGER) {
                long long v = sqlite3_column_int64(q, 0);
                if (v >= 0) {
                    out = v;
                }
            } else if (ty == SQLITE_FLOAT) {
                double d = sqlite3_column_double(q, 0);
                if (isfinite(d) && d >= 0.0 && d <= 9007199254740992.0) {
                    out = (long long)d;
                }
            }
        }
    }
    sqlite3_finalize(q);
    return out;
}

static int aw_nonneg_double(sqlite3 *db, const char *sql, const char *a, double *out) {
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, a, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW &&
            (sqlite3_column_type(q, 0) == SQLITE_FLOAT || sqlite3_column_type(q, 0) == SQLITE_INTEGER)) {
            double v = sqlite3_column_double(q, 0);
            if (isfinite(v) && v >= 0.0) {
                *out = v;
                found = 1;
            }
        }
    }
    sqlite3_finalize(q);
    return found;
}

#define AW_ANSWER_SQL                                                                                                  \
    "SELECT ?1 WHERE json_valid(?1) AND json_type(?1) = 'object' AND json_type(?1, '$.id') = 'integer'"               \
    " AND json_extract(?1, '$.id') = CAST(?2 AS INTEGER) AND (json_type(?1, '$.result') IS NOT NULL"                  \
    " OR json_type(?1, '$.error') = 'object')"

static char *aw_answer_to(sqlite3 *db, const char *json, long long id) {
    char want[32];
    (void)snprintf(want, sizeof want, "%lld", id);
    return aw_text(db, AW_ANSWER_SQL, json, want);
}

static int aw_is_server_request(sqlite3 *db, const char *json) {
    return aw_int(db,
                  "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'"
                  " AND json_type(?1, '$.method') = 'text'"
                  " AND json_type(?1, '$.id') IN ('integer', 'text')",
                  json, 0) == 1;
}

static int aw_is_notification(sqlite3 *db, const char *json) {
    return aw_int(db,
                  "SELECT 1 WHERE json_valid(?1) AND json_type(?1) = 'object'"
                  " AND json_type(?1, '$.method') = 'text'"
                  " AND json_type(?1, '$.id') IS NULL",
                  json, 0) == 1;
}

static char *aw_text_strict(sqlite3 *db, const char *sql, const char *a, int *has_nul) {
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

static int aw_has_error(sqlite3 *db, const char *json) {
    return json && aw_int(db,
                          "SELECT 1 WHERE json_valid(?1) AND json_type(?1, '$.error') = 'object'",
                          json, 0) == 1;
}

static void aw_format_rpc_error(sqlite3 *db, const char *json, char *err, size_t errcap) {
    char *words = aw_text(db,
                          "SELECT coalesce(CAST(json_extract(?1, '$.error.code') AS TEXT), 'error') || ' ' ||"
                          " coalesce(json_extract(?1, '$.error.message'), '')"
                          " WHERE json_valid(?1) AND json_type(?1, '$.error') = 'object'",
                          json, NULL);
    if (words) {
        pic_acp_sanitize(words, err, errcap, errcap > 1 ? errcap - 1 : 0);
        free(words);
    } else if (err && errcap) {
        (void)snprintf(err, errcap, "ACP agent returned an error");
    }
}

/* ---- HTTP helpers -------------------------------------------------------------------------- */

typedef struct {
    int status;
    char *msg;
    char *body;
    size_t len;
    int too_big;
    int oom;
    char session[256];
} aw_reply;

static void aw_reply_free(aw_reply *r) {
    free(r->msg);
    free(r->body);
    memset(r, 0, sizeof *r);
}

static int aw_timeout_sec(int ms) {
    long long base = ms > 0 ? (long long)ms : (long long)AW_DEFAULT_TIMEOUT_MS;
    long long s = (base + 999LL) / 1000LL;
    if (s < 1LL) {
        s = 1LL;
    } else if (s > 3600LL) {
        s = 3600LL;
    }
    return (int)s;
}

static int aw_fd_ready(int fd) {
    struct pollfd pfd;
    if (fd < 0) {
        return 0;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}

/* Sends a fire-and-forget JSON-RPC message (notification or server-to-client reply) over HTTP
 * on a dedicated short-lived connection so it never collides with an active SSE stream. */
static int aw_http_post_fire(pic_acp_conn *c, const char *body, char *err, size_t errcap) {
    const char *headers[6];
    char sess[300];
    size_t nh = 0;
    pic_net *net;
    pic_http_resp r;
    int rc;
    char herr[256] = "";
    if (!c->url) {
        return -1;
    }
    net = pic_net_new_ca(c->ca_file && c->ca_file[0] ? c->ca_file : NULL, herr, sizeof herr);
    if (!net) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "%s", herr);
        }
        return -1;
    }
    headers[nh++] = "Content-Type: application/json";
    headers[nh++] = "Accept: application/json";
    headers[nh++] = "User-Agent: pic";
    if (c->http_session[0]) {
        (void)snprintf(sess, sizeof sess, "Acp-Session-Id: %s", c->http_session);
        headers[nh++] = sess;
    }
    if (c->auth_header && c->auth_header[0]) {
        headers[nh++] = c->auth_header;
    }
    pic_http_resp_init(&r, NULL, NULL);
    rc = pic_http_post(net, c->url, headers, nh, body, strlen(body), &r, 10, 15, herr, sizeof herr);
    pic_net_free(net);
    if (rc != 0) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "%s", herr);
        }
        return -1;
    }
    if (r.status >= 400) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "%s answered HTTP %d", c->name, r.status);
        }
        return -1;
    }
    return 0;
}

/* Sends a JSON-RPC reply back to the agent (over pipe or secondary HTTP POST). */
static void aw_send_client_reply(pic_acp_conn *c, const char *reply_json) {
    char ignore[160];
    if (!reply_json) {
        return;
    }
    if (c->pipe) {
        (void)aw_pipes->send(c->pipe, reply_json, strlen(reply_json), ignore, sizeof ignore);
    } else if (c->url) {
        (void)aw_http_post_fire(c, reply_json, ignore, sizeof ignore);
    }
}

/* ---- prompt update & server-to-client request dispatch ------------------------------------- */

static void aw_append_text(pic_acp_prompt_result *out, const char *s, size_t n) {
    char *grown;
    if (!out || !s || n == 0) {
        return;
    }
    if (out->text_len + n > AW_TEXT_CAP) {
        if (out->text_len >= AW_TEXT_CAP) {
            return;
        }
        n = AW_TEXT_CAP - out->text_len;
        n = pic_utf8_clip(s, n);
    }
    grown = realloc(out->text, out->text_len + n + 1);
    if (!grown) {
        return;
    }
    out->text = grown;
    memcpy(out->text + out->text_len, s, n);
    out->text_len += n;
    out->text[out->text_len] = '\0';
}

static void aw_extract_usage(sqlite3 *db, const char *obj_json, pic_acp_prompt_result *out) {
    double cost = 0.0;
    long long in_tok, out_tok;
    if (!obj_json || !out) {
        return;
    }
    if (aw_nonneg_double(
            db,
            "SELECT coalesce("
            " CASE WHEN json_type(?1,'$.cost.amount') IN ('integer','real') THEN json_extract(?1,'$.cost.amount') END,"
            " CASE WHEN json_type(?1,'$.usage.costUsd') IN ('integer','real') THEN json_extract(?1,'$.usage.costUsd') END,"
            " CASE WHEN json_type(?1,'$.usage.cost_usd') IN ('integer','real') THEN json_extract(?1,'$.usage.cost_usd') END,"
            " CASE WHEN json_type(?1,'$.costUsd') IN ('integer','real') THEN json_extract(?1,'$.costUsd') END,"
            " CASE WHEN json_type(?1,'$.cost_usd') IN ('integer','real') THEN json_extract(?1,'$.cost_usd') END,"
            " CASE WHEN json_type(?1,'$._meta.costUsd') IN ('integer','real') THEN json_extract(?1,'$._meta.costUsd') END,"
            " CASE WHEN json_type(?1,'$._meta.cost_usd') IN ('integer','real') THEN json_extract(?1,'$._meta.cost_usd') END)",
            obj_json, &cost)) {
        out->cost_usd = cost;
        out->has_cost = 1;
    }
    in_tok = aw_nonneg_int(
        db,
        "SELECT coalesce("
        " CASE WHEN json_type(?1,'$.usage.inputTokens') IN ('integer','real') THEN json_extract(?1,'$.usage.inputTokens') END,"
        " CASE WHEN json_type(?1,'$.usage.input_tokens') IN ('integer','real') THEN json_extract(?1,'$.usage.input_tokens') END,"
        " CASE WHEN json_type(?1,'$.inputTokens') IN ('integer','real') THEN json_extract(?1,'$.inputTokens') END,"
        " CASE WHEN json_type(?1,'$.input_tokens') IN ('integer','real') THEN json_extract(?1,'$.input_tokens') END)",
        obj_json, -1);
    if (in_tok >= 0) {
        out->input_tokens = in_tok;
    }
    out_tok = aw_nonneg_int(
        db,
        "SELECT coalesce("
        " CASE WHEN json_type(?1,'$.usage.outputTokens') IN ('integer','real') THEN json_extract(?1,'$.usage.outputTokens') END,"
        " CASE WHEN json_type(?1,'$.usage.output_tokens') IN ('integer','real') THEN json_extract(?1,'$.usage.output_tokens') END,"
        " CASE WHEN json_type(?1,'$.outputTokens') IN ('integer','real') THEN json_extract(?1,'$.outputTokens') END,"
        " CASE WHEN json_type(?1,'$.output_tokens') IN ('integer','real') THEN json_extract(?1,'$.output_tokens') END)",
        obj_json, -1);
    if (out_tok >= 0) {
        out->output_tokens = out_tok;
    }
}

/* ---- ACP rate-limit / quota window extraction and merging ----------------------------------- */

#define AW_QUOTA_MAX_WINDOWS 8
#define AW_MAX_UNIX_SEC 4102444800LL /* 2100-01-01 UTC */

typedef struct {
    char label[32];
    double used_pct;
    long long remaining;
    long long limit;
    char unit[16];
    long long reset_ms;
    long long observed_ms;
    char source[16];
} aw_quota_win;

static long long aw_now_ms(void) { return (long long)(pic_platform_get()->wall_ns() / 1000000); }

static long long aw_parse_rfc3339_ms(const char *v) {
    struct tm tm;
    int y, mo, d, h, mi, consumed = 0, tzh = 0, tzm = 0;
    double sec = 0.0;
    time_t t;
    long long tz_off_ms = 0;
    if (!v || sscanf(v, "%4d-%2d-%2dT%2d:%2d:%lf%n", &y, &mo, &d, &h, &mi, &sec, &consumed) != 6) {
        return 0;
    }
    if (v[consumed] == 'Z' || v[consumed] == 'z') {
        tz_off_ms = 0;
    } else if ((v[consumed] == '+' || v[consumed] == '-') &&
               sscanf(v + consumed + 1, "%2d:%2d", &tzh, &tzm) == 2) {
        long long sign = v[consumed] == '+' ? 1 : -1;
        tz_off_ms = sign * ((long long)tzh * 3600000LL + (long long)tzm * 60000LL);
    } else {
        return 0;
    }
    memset(&tm, 0, sizeof tm);
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = 0;
    t = timegm(&tm);
    return t == (time_t)-1 ? 0 : (long long)t * 1000LL + (long long)(sec * 1000.0 + 0.5) - tz_off_ms;
}

static long long aw_parse_reset_col(sqlite3_stmt *q, int col) {
    int ty = sqlite3_column_type(q, col);
    if (ty == SQLITE_INTEGER || ty == SQLITE_FLOAT) {
        double dv = sqlite3_column_double(q, col);
        if (!isfinite(dv) || dv <= 0.0) {
            return 0;
        }
        long long n = (long long)(dv + 0.5);
        if (n > 1000000000000LL && n <= AW_MAX_UNIX_SEC * 1000LL) {
            return n;
        }
        if (n > 1000000000LL && n <= AW_MAX_UNIX_SEC) {
            return n * 1000LL;
        }
        return 0;
    }
    if (ty == SQLITE_TEXT) {
        const char *s = (const char *)sqlite3_column_text(q, col);
        if (!s || !*s) {
            return 0;
        }
        long long ms = aw_parse_rfc3339_ms(s);
        if (ms > 0) {
            return ms;
        }
        char *end = NULL;
        long long n = strtoll(s, &end, 10);
        if (end && end != s && *end == '\0' && n > 0) {
            if (n > 1000000000000LL && n <= AW_MAX_UNIX_SEC * 1000LL) {
                return n;
            }
            if (n > 1000000000LL && n <= AW_MAX_UNIX_SEC) {
                return n * 1000LL;
            }
        }
    }
    return 0;
}

static void aw_quota_map_label(const char *raw, char *out, size_t cap) {
    if (!raw || !*raw || !out || !cap) {
        if (out && cap) {
            out[0] = '\0';
        }
        return;
    }
    if (strcmp(raw, "five_hour") == 0 || strcmp(raw, "5h") == 0) {
        (void)snprintf(out, cap, "5h");
    } else if (strcmp(raw, "seven_day") == 0 || strcmp(raw, "7d") == 0) {
        (void)snprintf(out, cap, "7d");
    } else if (strcmp(raw, "seven_day_opus") == 0) {
        (void)snprintf(out, cap, "7d opus");
    } else if (strcmp(raw, "seven_day_sonnet") == 0) {
        (void)snprintf(out, cap, "7d sonnet");
    } else if (strcmp(raw, "seven_day_oauth_apps") == 0) {
        (void)snprintf(out, cap, "7d oauth");
    } else if (strcmp(raw, "seven_day_overage_included") == 0) {
        (void)snprintf(out, cap, "7d overage");
    } else if (strcmp(raw, "overage") == 0) {
        (void)snprintf(out, cap, "overage");
    } else {
        char clean[32];
        pic_acp_sanitize(raw, clean, sizeof clean, 20);
        for (char *p = clean; *p; p++) {
            if (*p == '_') {
                *p = ' ';
            }
        }
        (void)snprintf(out, cap, "%s", clean);
    }
}

static int aw_quota_rank(const char *label) {
    if (!label) {
        return 99;
    }
    if (strcmp(label, "5h") == 0) {
        return 0;
    }
    if (strcmp(label, "7d") == 0) {
        return 1;
    }
    if (strncmp(label, "7d ", 3) == 0) {
        return 2;
    }
    if (strcmp(label, "overage") == 0) {
        return 3;
    }
    return 4;
}

static void aw_quota_upsert(aw_quota_win *arr, int *n, const aw_quota_win *w) {
    if (!w->label[0]) {
        return;
    }
    for (int i = 0; i < *n; i++) {
        if (strcmp(arr[i].label, w->label) == 0) {
            arr[i] = *w;
            return;
        }
    }
    if (*n < AW_QUOTA_MAX_WINDOWS) {
        arr[(*n)++] = *w;
    }
}

static int aw_quota_encode(sqlite3 *db, const aw_quota_win *arr, int n, char *out, size_t cap) {
    sqlite3_str *s;
    sqlite3_stmt *q = NULL;
    char *fin;
    int ord[AW_QUOTA_MAX_WINDOWS];
    if (out && cap) {
        out[0] = '\0';
    }
    if (!db || !arr || n <= 0 || !out || cap < 3) {
        return 0;
    }
    for (int i = 0; i < n; i++) {
        ord[i] = i;
    }
    /* Stable insertion sort by canonical window rank (5h, 7d, 7d *, overage, other). */
    for (int i = 1; i < n; i++) {
        int key = ord[i], j = i - 1;
        int kr = aw_quota_rank(arr[key].label);
        while (j >= 0 && aw_quota_rank(arr[ord[j]].label) > kr) {
            ord[j + 1] = ord[j];
            j--;
        }
        ord[j + 1] = key;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT json_object('label', ?1, 'used_pct', ?2, 'remaining', ?3, 'limit', ?4,"
            " 'unit', ?5, 'reset_ms', ?6, 'observed_ms', ?7, 'source', ?8)",
            -1, &q, NULL) != SQLITE_OK) {
        sqlite3_finalize(q);
        return 0;
    }
    s = sqlite3_str_new(db);
    if (!s) {
        sqlite3_finalize(q);
        return 0;
    }
    sqlite3_str_appendall(s, "[");
    int emitted = 0;
    for (int i = 0; i < n; i++) {
        const aw_quota_win *w = &arr[ord[i]];
        sqlite3_reset(q);
        sqlite3_clear_bindings(q);
        sqlite3_bind_text(q, 1, w->label, -1, SQLITE_STATIC);
        sqlite3_bind_double(q, 2, w->used_pct);
        sqlite3_bind_int64(q, 3, w->remaining);
        sqlite3_bind_int64(q, 4, w->limit);
        sqlite3_bind_text(q, 5, w->unit[0] ? w->unit : "pct", -1, SQLITE_STATIC);
        sqlite3_bind_int64(q, 6, w->reset_ms);
        sqlite3_bind_int64(q, 7, w->observed_ms);
        sqlite3_bind_text(q, 8, w->source[0] ? w->source : "acp", -1, SQLITE_STATIC);
        if (sqlite3_step(q) != SQLITE_ROW) {
            continue;
        }
        const char *item = (const char *)sqlite3_column_text(q, 0);
        int item_len = sqlite3_column_bytes(q, 0);
        int cur_len = sqlite3_str_length(s);
        if (!item || item_len < 0 || cur_len < 0) {
            continue;
        }
        size_t need = (size_t)cur_len + (emitted ? 1u : 0u) + (size_t)item_len + 2u;
        if (need >= cap) {
            break;
        }
        if (emitted) {
            sqlite3_str_appendall(s, ",");
        }
        sqlite3_str_append(s, item, item_len);
        emitted++;
    }
    sqlite3_finalize(q);
    sqlite3_str_appendall(s, "]");
    fin = sqlite3_str_finish(s);
    if (!fin || emitted == 0) {
        sqlite3_free(fin);
        out[0] = '\0';
        return 0;
    }
    (void)snprintf(out, cap, "%s", fin);
    sqlite3_free(fin);
    return emitted;
}

static void aw_quota_decode_into(sqlite3 *db, const char *json, aw_quota_win *arr, int *n) {
    sqlite3_stmt *q = NULL;
    if (!db || !json || !*json) {
        return;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT coalesce(json_extract(value, '$.label'), json_extract(value, '$.name'), ''),"
            " coalesce(json_extract(value, '$.used_pct'), -1.0),"
            " coalesce(json_extract(value, '$.remaining'), -1),"
            " coalesce(json_extract(value, '$.limit'), -1),"
            " coalesce(json_extract(value, '$.unit'), 'pct'),"
            " coalesce(json_extract(value, '$.reset_ms'), 0),"
            " coalesce(json_extract(value, '$.observed_ms'), 0),"
            " coalesce(json_extract(value, '$.source'), 'acp')"
            " FROM json_each(?1) WHERE json_valid(?1) AND json_type(?1) = 'array' AND type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            aw_quota_win w;
            const char *lab = (const char *)sqlite3_column_text(q, 0);
            if (!lab || !*lab) {
                continue;
            }
            memset(&w, 0, sizeof w);
            (void)snprintf(w.label, sizeof w.label, "%s", lab);
            w.used_pct = sqlite3_column_double(q, 1);
            w.remaining = sqlite3_column_int64(q, 2);
            w.limit = sqlite3_column_int64(q, 3);
            (void)snprintf(w.unit, sizeof w.unit, "%s", (const char *)sqlite3_column_text(q, 4));
            w.reset_ms = sqlite3_column_int64(q, 5);
            w.observed_ms = sqlite3_column_int64(q, 6);
            (void)snprintf(w.source, sizeof w.source, "%s", (const char *)sqlite3_column_text(q, 7));
            aw_quota_upsert(arr, n, &w);
        }
    }
    sqlite3_finalize(q);
}

static int aw_quota_merge_db(sqlite3 *db, const char *existing_json, const char *incoming_json, char *out, size_t cap) {
    aw_quota_win arr[AW_QUOTA_MAX_WINDOWS];
    int n = 0;
    aw_quota_decode_into(db, existing_json, arr, &n);
    aw_quota_decode_into(db, incoming_json, arr, &n);
    return aw_quota_encode(db, arr, n, out, cap);
}

int pic_acp_quota_merge_json(const char *existing_json, const char *incoming_json, char *out, size_t cap) {
    sqlite3 *db = NULL;
    int n = 0;
    if (out && cap) {
        out[0] = '\0';
    }
    if (!out || cap < 3) {
        return 0;
    }
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return 0;
    }
    n = aw_quota_merge_db(db, existing_json, incoming_json, out, cap);
    sqlite3_close(db);
    return n;
}

static int aw_quota_from_rl_obj(sqlite3 *db, const char *rl_json, long long now_ms, aw_quota_win *arr, int *n) {
    sqlite3_stmt *q = NULL;
    int added = 0;
    if (!db || !rl_json || !*rl_json) {
        return 0;
    }
    /* 1. Claude Code SDK unifiedWindows map: {"five_hour": {...}, "seven_day": {...}, ...} */
    if (sqlite3_prepare_v2(
            db,
            "SELECT key, json_extract(value, '$.utilization'), coalesce(json_extract(value, '$.status'), ''),"
            " coalesce(json_extract(value, '$.resetsAt'), json_extract(value, '$.resets_at'),"
            "          json_extract(value, '$.resetAt'), json_extract(value, '$.reset_ms'))"
            " FROM json_each(?1, '$.unifiedWindows')"
            " WHERE json_valid(?1) AND json_type(?1, '$.unifiedWindows') = 'object' AND type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, rl_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *k = (const char *)sqlite3_column_text(q, 0);
            int uty = sqlite3_column_type(q, 1);
            const char *st = (const char *)sqlite3_column_text(q, 2);
            double pct = -1.0;
            if (uty == SQLITE_INTEGER || uty == SQLITE_FLOAT) {
                double d = sqlite3_column_double(q, 1);
                if (isfinite(d) && d >= 0.0) {
                    pct = d <= 1.0 ? d * 100.0 : (d > 100.0 ? 100.0 : d);
                }
            } else if (st && strcasecmp(st, "rejected") == 0) {
                pct = 100.0;
            }
            if (pct >= 0.0) {
                aw_quota_win w;
                memset(&w, 0, sizeof w);
                aw_quota_map_label(k, w.label, sizeof w.label);
                w.used_pct = pct;
                w.remaining = -1;
                w.limit = -1;
                (void)snprintf(w.unit, sizeof w.unit, "pct");
                w.reset_ms = aw_parse_reset_col(q, 3);
                w.observed_ms = now_ms;
                (void)snprintf(w.source, sizeof w.source, "acp");
                if (w.label[0]) {
                    aw_quota_upsert(arr, n, &w);
                    added++;
                }
            }
        }
    }
    sqlite3_finalize(q);
    q = NULL;

    /* 2. Top-level rateLimitType / utilization / resetsAt / status (when unifiedWindows absent or missing it). */
    if (sqlite3_prepare_v2(
            db,
            "SELECT coalesce(json_extract(?1, '$.rateLimitType'), json_extract(?1, '$.rate_limit_type'), ''),"
            " json_extract(?1, '$.utilization'), coalesce(json_extract(?1, '$.status'), ''),"
            " coalesce(json_extract(?1, '$.resetsAt'), json_extract(?1, '$.resets_at'),"
            "          json_extract(?1, '$.resetAt'), json_extract(?1, '$.reset_ms'))"
            " WHERE json_valid(?1) AND json_type(?1) = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, rl_json, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *k = (const char *)sqlite3_column_text(q, 0);
            int uty = sqlite3_column_type(q, 1);
            const char *st = (const char *)sqlite3_column_text(q, 2);
            double pct = -1.0;
            if (uty == SQLITE_INTEGER || uty == SQLITE_FLOAT) {
                double d = sqlite3_column_double(q, 1);
                if (isfinite(d) && d >= 0.0) {
                    pct = d <= 1.0 ? d * 100.0 : (d > 100.0 ? 100.0 : d);
                }
            } else if (st && strcasecmp(st, "rejected") == 0) {
                pct = 100.0;
            }
            if (k && *k && pct >= 0.0) {
                aw_quota_win w;
                int seen = 0;
                memset(&w, 0, sizeof w);
                aw_quota_map_label(k, w.label, sizeof w.label);
                for (int i = 0; i < *n; i++) {
                    if (strcmp(arr[i].label, w.label) == 0) {
                        seen = 1;
                        break;
                    }
                }
                if (!seen && w.label[0]) {
                    w.used_pct = pct;
                    w.remaining = -1;
                    w.limit = -1;
                    (void)snprintf(w.unit, sizeof w.unit, "pct");
                    w.reset_ms = aw_parse_reset_col(q, 3);
                    w.observed_ms = now_ms;
                    (void)snprintf(w.source, sizeof w.source, "acp");
                    aw_quota_upsert(arr, n, &w);
                    added++;
                }
            }
        }
    }
    sqlite3_finalize(q);
    return added;
}

static int aw_extract_quota_update(sqlite3 *db, const char *upd_obj, long long now_ms, char *out, size_t cap) {
    aw_quota_win arr[AW_QUOTA_MAX_WINDOWS];
    int n = 0;
    char *rl;
    if (out && cap) {
        out[0] = '\0';
    }
    if (!db || !upd_obj || !out || cap < 3) {
        return 0;
    }
    /* Claude Code ACP (_meta."_claude/rateLimit") or generic _meta.rateLimit. */
    rl = aw_text(
        db,
        "SELECT coalesce("
        " CASE WHEN json_type(?1, '$._meta.\"_claude/rateLimit\"') = 'object' THEN json_extract(?1, '$._meta.\"_claude/rateLimit\"') END,"
        " CASE WHEN json_type(?1, '$._meta.rateLimit') = 'object' THEN json_extract(?1, '$._meta.rateLimit') END)",
        upd_obj, NULL);
    if (rl) {
        (void)aw_quota_from_rl_obj(db, rl, now_ms, arr, &n);
        free(rl);
    }
    /* Generic _meta.quota.windows array (normalized or {label|name, used_pct|utilization, resetsAt|reset_ms}). */
    {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(
                db,
                "SELECT coalesce(json_extract(value, '$.label'), json_extract(value, '$.name'), ''),"
                " coalesce(json_extract(value, '$.used_pct'), json_extract(value, '$.usedPercent'),"
                "          json_extract(value, '$.utilization')),"
                " coalesce(json_extract(value, '$.reset_ms'), json_extract(value, '$.resetsAt'),"
                "          json_extract(value, '$.resets_at'), json_extract(value, '$.resetAt'))"
                " FROM json_each(?1, '$._meta.quota.windows')"
                " WHERE json_valid(?1) AND json_type(?1, '$._meta.quota.windows') = 'array' AND type = 'object'",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, upd_obj, -1, SQLITE_STATIC);
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *lab = (const char *)sqlite3_column_text(q, 0);
                int uty = sqlite3_column_type(q, 1);
                if (lab && *lab && (uty == SQLITE_INTEGER || uty == SQLITE_FLOAT)) {
                    double d = sqlite3_column_double(q, 1);
                    if (isfinite(d) && d >= 0.0) {
                        aw_quota_win w;
                        memset(&w, 0, sizeof w);
                        aw_quota_map_label(lab, w.label, sizeof w.label);
                        w.used_pct = d <= 1.0 ? d * 100.0 : (d > 100.0 ? 100.0 : d);
                        w.remaining = -1;
                        w.limit = -1;
                        (void)snprintf(w.unit, sizeof w.unit, "pct");
                        w.reset_ms = aw_parse_reset_col(q, 2);
                        w.observed_ms = now_ms;
                        (void)snprintf(w.source, sizeof w.source, "acp");
                        if (w.label[0]) {
                            aw_quota_upsert(arr, &n, &w);
                        }
                    }
                }
            }
        }
        sqlite3_finalize(q);
    }
    return n > 0 ? aw_quota_encode(db, arr, n, out, cap) : 0;
}

static void aw_apply_quota_json(sqlite3 *db, const char *qjson, const pic_acp_callbacks *cb,
                                pic_acp_prompt_result *out) {
    if (!qjson || !*qjson) {
        return;
    }
    if (out) {
        char merged[PIC_ACP_QUOTA_CAP];
        if (aw_quota_merge_db(db, out->quota_json, qjson, merged, sizeof merged) > 0) {
            (void)snprintf(out->quota_json, sizeof out->quota_json, "%s", merged);
        }
    }
    if (cb && cb->on_quota) {
        cb->on_quota(cb->ctx, qjson);
    }
}

static void aw_handle_notification(pic_acp_conn *c, const char *msg, const pic_acp_callbacks *cb,
                                   pic_acp_prompt_result *out) {
    char *method = aw_text(c->db, "SELECT json_extract(?1, '$.method')", msg, NULL);
    char *upd_obj = NULL, *kind = NULL;
    if (!method || strcmp(method, "session/update") != 0) {
        free(method);
        return;
    }
    free(method);
    upd_obj = aw_text(c->db, "SELECT json_extract(?1, '$.params.update') WHERE json_type(?1, '$.params.update') = 'object'",
                      msg, NULL);
    if (!upd_obj) {
        return;
    }
    aw_extract_usage(c->db, upd_obj, out);
    kind = aw_text(c->db, "SELECT json_extract(?1, '$.sessionUpdate')", upd_obj, NULL);
    if (!kind) {
        free(upd_obj);
        return;
    }
    if (strcmp(kind, "agent_message_chunk") == 0) {
        char *txt = aw_text(c->db,
                            "SELECT coalesce("
                            " CASE json_type(?1, '$.content.text') WHEN 'text' THEN json_extract(?1, '$.content.text') END,"
                            " CASE json_type(?1, '$.content') WHEN 'text' THEN json_extract(?1, '$.content') END)",
                            upd_obj, NULL);
        if (txt) {
            size_t tlen = strlen(txt);
            aw_append_text(out, txt, tlen);
            if (cb && cb->on_text) {
                cb->on_text(cb->ctx, txt, tlen);
            }
            free(txt);
        }
    } else if (strcmp(kind, "agent_thought_chunk") == 0) {
        char *txt = aw_text(c->db,
                            "SELECT coalesce("
                            " CASE json_type(?1, '$.content.text') WHEN 'text' THEN json_extract(?1, '$.content.text') END,"
                            " CASE json_type(?1, '$.content') WHEN 'text' THEN json_extract(?1, '$.content') END)",
                            upd_obj, NULL);
        if (txt) {
            if (cb && cb->on_thought) {
                cb->on_thought(cb->ctx, txt, strlen(txt));
            }
            free(txt);
        }
    } else if (strcmp(kind, "tool_call") == 0 || strcmp(kind, "tool_call_update") == 0) {
        if (cb && cb->on_tool) {
            char *tid = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.toolCallId'), '')", upd_obj, NULL);
            char *title = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.title'), '')", upd_obj, NULL);
            char *tkind = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.kind'), '')", upd_obj, NULL);
            char *status = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.status'), '')", upd_obj, NULL);
            char c_tid[128], c_title[256], c_kind[64], c_status[64];
            pic_acp_tool_event ev;
            pic_acp_sanitize(tid, c_tid, sizeof c_tid, 120);
            pic_acp_sanitize(title, c_title, sizeof c_title, 240);
            pic_acp_sanitize(tkind, c_kind, sizeof c_kind, 60);
            pic_acp_sanitize(status, c_status, sizeof c_status, 60);
            ev.tool_call_id = c_tid;
            ev.title = c_title;
            ev.kind = c_kind;
            ev.status = c_status;
            ev.raw_json = upd_obj;
            cb->on_tool(cb->ctx, &ev);
            free(tid);
            free(title);
            free(tkind);
            free(status);
        }
    } else if (strcmp(kind, "subagent_update") == 0) {
        if (cb && cb->on_subagent) {
            char *cid = aw_text(c->db,
                                "SELECT coalesce(json_extract(?1, '$.childSessionId'), json_extract(?1, '$.sessionId'), '')",
                                upd_obj, NULL);
            char *pid = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.parentSessionId'), '')", upd_obj, NULL);
            char *st = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.state'), '')", upd_obj, NULL);
            char *title = aw_text(c->db,
                                  "SELECT coalesce(json_extract(?1, '$.title'), json_extract(?1, '$.summary'), '')",
                                  upd_obj, NULL);
            char c_cid[128], c_pid[128], c_st[64], c_title[256];
            double cost = 0.0;
            int has_cost = aw_nonneg_double(c->db,
                                            "SELECT coalesce(json_extract(?1, '$.costUsd'), json_extract(?1, '$.cost_usd'),"
                                            " json_extract(?1, '$.usage.costUsd'), json_extract(?1, '$.usage.cost_usd'))",
                                            upd_obj, &cost);
            pic_acp_subagent_event ev;
            pic_acp_sanitize(cid, c_cid, sizeof c_cid, 120);
            pic_acp_sanitize(pid, c_pid, sizeof c_pid, 120);
            pic_acp_sanitize(st, c_st, sizeof c_st, 60);
            pic_acp_sanitize(title, c_title, sizeof c_title, 240);
            ev.child_session_id = c_cid;
            ev.parent_session_id = c_pid;
            ev.state = c_st;
            ev.title = c_title;
            ev.cost_usd = has_cost ? cost : -1.0;
            ev.has_cost = has_cost;
            cb->on_subagent(cb->ctx, &ev);
            free(cid);
            free(pid);
            free(st);
            free(title);
        }
    } else if (strcmp(kind, "usage_update") == 0) {
        long long used = aw_nonneg_int(
            c->db, "SELECT CASE WHEN json_type(?1,'$.used') IN ('integer','real') THEN json_extract(?1,'$.used') END",
            upd_obj, -1);
        long long size = aw_nonneg_int(
            c->db, "SELECT CASE WHEN json_type(?1,'$.size') IN ('integer','real') THEN json_extract(?1,'$.size') END",
            upd_obj, -1);
        double cost = 0.0;
        int has_cost = aw_nonneg_double(
            c->db,
            "SELECT coalesce("
            " CASE WHEN json_type(?1,'$.cost.amount') IN ('integer','real') THEN json_extract(?1,'$.cost.amount') END,"
            " CASE WHEN json_type(?1,'$.costUsd') IN ('integer','real') THEN json_extract(?1,'$.costUsd') END,"
            " CASE WHEN json_type(?1,'$.cost_usd') IN ('integer','real') THEN json_extract(?1,'$.cost_usd') END,"
            " CASE WHEN json_type(?1,'$.usage.costUsd') IN ('integer','real') THEN json_extract(?1,'$.usage.costUsd') END,"
            " CASE WHEN json_type(?1,'$.usage.cost_usd') IN ('integer','real') THEN json_extract(?1,'$.usage.cost_usd') END)",
            upd_obj, &cost);
        if (out) {
            if (used >= 0) {
                out->context_used = used;
            }
            if (size >= 0) {
                out->context_size = size;
            }
            if (has_cost) {
                out->cost_usd = cost;
                out->has_cost = 1;
            }
        }
        if (cb && cb->on_usage && (used >= 0 || size >= 0 || has_cost)) {
            cb->on_usage(cb->ctx, used, size, has_cost ? cost : 0.0, has_cost);
        }
        {
            char qjson[PIC_ACP_QUOTA_CAP];
            if (aw_extract_quota_update(c->db, upd_obj, aw_now_ms(), qjson, sizeof qjson) > 0) {
                aw_apply_quota_json(c->db, qjson, cb, out);
            }
        }
    }
    free(kind);
    free(upd_obj);
}

static char *aw_rpc_err_reply(sqlite3 *db, const char *req_msg, int code, const char *message) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT json_object('jsonrpc', '2.0', 'id', json_extract(?1, '$.id'), 'error',"
                           " json_object('code', ?2, 'message', ?3))",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, req_msg, -1, SQLITE_STATIC);
        sqlite3_bind_int(q, 2, code);
        sqlite3_bind_text(q, 3, message ? message : "error", -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

static char *aw_rpc_ok_reply(sqlite3 *db, const char *req_msg, const char *result_json) {
    return aw_text(db,
                   "SELECT json_object('jsonrpc', '2.0', 'id', json_extract(?1, '$.id'), 'result', json(?2))",
                   req_msg, result_json ? result_json : "null");
}

static void aw_handle_server_request(pic_acp_conn *c, const char *msg, const pic_acp_callbacks *cb, int stop_fd) {
    char *method = aw_text(c->db, "SELECT json_extract(?1, '$.method')", msg, NULL);
    char *params = aw_text(c->db, "SELECT coalesce(json(json_extract(?1, '$.params')), '{}')", msg, NULL);
    char *reply = NULL;
    if (!method) {
        free(params);
        return;
    }
    if (strcmp(method, "session/request_permission") == 0) {
        char opt_id[128] = "";
        int allow = 0;
        if (cb && !cb->read_only && cb->on_permission) {
            allow = cb->on_permission(cb->ctx, params ? params : "{}", stop_fd, opt_id, sizeof opt_id) ==
                        PIC_ACP_PERM_SELECT &&
                    opt_id[0] != '\0';
        }
        if (allow) {
            char *res = aw_text(c->db,
                                "SELECT json_object('outcome', json_object('outcome', 'selected', 'optionId', ?1))",
                                opt_id, NULL);
            reply = aw_rpc_ok_reply(c->db, msg, res);
            free(res);
        } else {
            reply = aw_rpc_ok_reply(c->db, msg, "{\"outcome\":{\"outcome\":\"cancelled\"}}");
        }
    } else if (strcmp(method, "fs/read_text_file") == 0) {
        int path_nul = 0;
        char *path = aw_text_strict(c->db, "SELECT json_extract(?1, '$.path') WHERE json_type(?1, '$.path') = 'text'",
                                    params ? params : "{}", &path_nul);
        int line = (int)aw_int(c->db, "SELECT coalesce(json_extract(?1, '$.line'), 0)", params ? params : "{}", 0);
        int limit = (int)aw_int(c->db, "SELECT coalesce(json_extract(?1, '$.limit'), 0)", params ? params : "{}", 0);
        char ferr[256] = "", resolved[PATH_MAX];
        if (path_nul) {
            reply = aw_rpc_err_reply(c->db, msg, -32602, "path contains NUL byte");
        } else if (!path || !*path) {
            reply = aw_rpc_err_reply(c->db, msg, -32602, "missing path");
        } else if (!cb || !cb->on_fs_read) {
            reply = aw_rpc_err_reply(c->db, msg, -32601, "fs/read_text_file is not supported");
        } else {
            const char *use_path = path;
            if (cb->workspace && cb->workspace[0]) {
                if (pic_acp_path_in_workspace(cb->workspace, path, 0, resolved, sizeof resolved, ferr, sizeof ferr) != 0) {
                    reply = aw_rpc_err_reply(c->db, msg, -32000, ferr[0] ? ferr : "path outside workspace");
                    use_path = NULL;
                } else {
                    use_path = resolved;
                }
            }
            if (use_path) {
                char *content = NULL;
                size_t clen = 0;
                if (cb->on_fs_read(cb->ctx, use_path, line, limit, &content, &clen, ferr, sizeof ferr) != 0) {
                    reply = aw_rpc_err_reply(c->db, msg, -32000, ferr[0] ? ferr : "cannot read file");
                } else {
                    sqlite3_stmt *rq = NULL;
                    char *res = NULL;
                    if (sqlite3_prepare_v2(c->db, "SELECT json_object('content', ?1)", -1, &rq, NULL) == SQLITE_OK) {
                        if (content) {
                            sqlite3_bind_text(rq, 1, content, (int)clen, SQLITE_STATIC);
                        } else {
                            sqlite3_bind_text(rq, 1, "", 0, SQLITE_STATIC);
                        }
                        if (sqlite3_step(rq) == SQLITE_ROW && sqlite3_column_text(rq, 0)) {
                            res = strdup((const char *)sqlite3_column_text(rq, 0));
                        }
                    }
                    sqlite3_finalize(rq);
                    reply = aw_rpc_ok_reply(c->db, msg, res);
                    free(res);
                }
                free(content);
            }
        }
        free(path);
    } else if (strcmp(method, "fs/write_text_file") == 0) {
        if (!cb || cb->read_only || !cb->on_fs_write) {
            reply = aw_rpc_err_reply(c->db, msg, -32000, "permission denied: read-only");
        } else {
            int path_nul = 0, content_nul = 0;
            char *path = aw_text_strict(c->db, "SELECT json_extract(?1, '$.path') WHERE json_type(?1, '$.path') = 'text'",
                                        params ? params : "{}", &path_nul);
            char *content = aw_text_strict(
                c->db, "SELECT json_extract(?1, '$.content') WHERE json_type(?1, '$.content') = 'text'",
                params ? params : "{}", &content_nul);
            char ferr[256] = "", resolved[PATH_MAX];
            if (path_nul) {
                reply = aw_rpc_err_reply(c->db, msg, -32602, "path contains NUL byte");
            } else if (content_nul) {
                reply = aw_rpc_err_reply(c->db, msg, -32602, "content contains NUL byte");
            } else if (!path || !*path || !content) {
                reply = aw_rpc_err_reply(c->db, msg, -32602, "missing path or content");
            } else {
                const char *use_path = path;
                if (cb->workspace && cb->workspace[0]) {
                    if (pic_acp_path_in_workspace(cb->workspace, path, 1, resolved, sizeof resolved, ferr, sizeof ferr) !=
                        0) {
                        reply = aw_rpc_err_reply(c->db, msg, -32000, ferr[0] ? ferr : "path outside workspace");
                        use_path = NULL;
                    } else {
                        use_path = resolved;
                    }
                }
                if (use_path) {
                    if (cb->on_fs_write(cb->ctx, use_path, content, strlen(content), ferr, sizeof ferr) != 0) {
                        reply = aw_rpc_err_reply(c->db, msg, -32000, ferr[0] ? ferr : "cannot write file");
                    } else {
                        reply = aw_rpc_ok_reply(c->db, msg, "null");
                    }
                }
            }
            free(path);
            free(content);
        }
    } else {
        char why[192];
        (void)snprintf(why, sizeof why, "Method not found: %.120s", method);
        reply = aw_rpc_err_reply(c->db, msg, -32601, why);
    }
    aw_send_client_reply(c, reply);
    free(reply);
    free(method);
    free(params);
}

static void aw_dispatch_incoming(pic_acp_conn *c, const char *msg, const pic_acp_callbacks *cb,
                                 pic_acp_prompt_result *out, int stop_fd) {
    if (aw_is_server_request(c->db, msg)) {
        aw_handle_server_request(c, msg, cb, stop_fd);
    } else if (aw_is_notification(c->db, msg)) {
        aw_handle_notification(c, msg, cb, out);
    }
}

/* ---- HTTP+SSE exchange --------------------------------------------------------------------- */

typedef struct {
    pic_acp_conn *c;
    aw_reply *rep;
    long long id;
    const pic_acp_callbacks *cb;
    pic_acp_prompt_result *out;
    int stop_fd;
    pic_sse sse;
    int sse_on;
} aw_http_ctx;

static int aw_http_event(void *ctx, const char *event, const char *data, size_t n) {
    aw_http_ctx *h = ctx;
    (void)event;
    (void)n;
    if (!data || !*data) {
        return 0;
    }
    if (!h->rep->msg && (h->rep->msg = aw_answer_to(h->c->db, data, h->id))) {
        return 1; /* matching response received */
    }
    aw_dispatch_incoming(h->c, data, h->cb, h->out, h->stop_fd);
    return 0;
}

static int aw_http_head(void *ctx, const pic_http_resp *r) {
    aw_http_ctx *h = ctx;
    if (r->wanted[0]) {
        int ok = 1;
        for (const char *s = r->wanted; *s; s++) {
            if ((unsigned char)*s < 0x21 || (unsigned char)*s > 0x7e) {
                ok = 0;
                break;
            }
        }
        if (ok) {
            (void)snprintf(h->c->http_session, sizeof h->c->http_session, "%s", r->wanted);
        }
    }
    if (r->status == 200 && strncasecmp(r->content_type, "text/event-stream", 17) == 0) {
        if (pic_sse_init(&h->sse, 1u << 20, AW_BODY_CAP, aw_http_event, h) != 0) {
            return -1;
        }
        h->sse_on = 1;
    }
    return 0;
}

static int aw_http_body(void *ctx, const char *bytes, size_t n) {
    aw_http_ctx *h = ctx;
    aw_reply *rep = h->rep;
    char *grown;
    if (h->sse_on) {
        return pic_sse_feed(&h->sse, bytes, n);
    }
    if (rep->len + n > AW_BODY_CAP) {
        rep->too_big = 1;
        return 2;
    }
    if (!(grown = realloc(rep->body, rep->len + n + 1))) {
        rep->oom = 1;
        return 2;
    }
    rep->body = grown;
    memcpy(rep->body + rep->len, bytes, n);
    rep->len += n;
    rep->body[rep->len] = '\0';
    return 0;
}

static int aw_http_exchange(pic_acp_conn *c, const char *body, long long id, int notify, const pic_acp_callbacks *cb,
                            pic_acp_prompt_result *out, int stop_fd, int *stopped, aw_reply *rep, char *err,
                            size_t errcap) {
    const char *headers[6];
    char sess[300], herr[256] = "";
    size_t nh = 0;
    pic_http_resp r;
    aw_http_ctx ctx;
    int idle_s = aw_timeout_sec(c->timeout_ms);
    long long d_ll = (long long)idle_s > 60LL ? (long long)idle_s * 10LL : 600LL;
    int deadline_s = d_ll > 86400LL ? 86400 : (int)d_ll;
    int rc;
    if (out) {
        if (idle_s < 3600) {
            idle_s = 3600;
        }
        deadline_s = 86400;
    }
    memset(rep, 0, sizeof *rep);
    if (stopped) {
        *stopped = 0;
    }
    headers[nh++] = "Content-Type: application/json";
    headers[nh++] = "Accept: application/json, text/event-stream";
    headers[nh++] = "User-Agent: pic";
    if (c->http_session[0]) {
        (void)snprintf(sess, sizeof sess, "Acp-Session-Id: %s", c->http_session);
        headers[nh++] = sess;
    }
    if (c->auth_header && c->auth_header[0]) {
        headers[nh++] = c->auth_header;
    }
    memset(&ctx, 0, sizeof ctx);
    ctx.c = c;
    ctx.rep = rep;
    ctx.id = id;
    ctx.cb = cb;
    ctx.out = out;
    ctx.stop_fd = stop_fd;
    pic_http_resp_init(&r, aw_http_body, &ctx);
    r.on_head = aw_http_head;
    r.want = "Acp-Session-Id";
    if (stop_fd >= 0) {
        pic_net_stop_fd(c->net, stop_fd);
    }
    rc = pic_http_post(c->net, c->url, headers, nh, body, strlen(body), &r, idle_s, deadline_s, herr, sizeof herr);
    if (stop_fd >= 0) {
        pic_net_stop_fd(c->net, -1);
    }
    if (ctx.sse_on) {
        pic_sse_free(&ctx.sse);
    }
    rep->status = r.status;
    (void)snprintf(rep->session, sizeof rep->session, "%s", r.wanted);
    if (rep->too_big) {
        return 0; /* aw_say_refusal reports the size cap cleanly */
    }
    if (rep->oom) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    if (rc != 0 && rep->msg) {
        return 0; /* stopped cleanly once matching response arrived */
    }
    if (rc != 0) {
        if (pic_interrupted || aw_fd_ready(stop_fd)) {
            if (stopped) {
                *stopped = 1;
            }
        }
        if (err && errcap) {
            (void)snprintf(err, errcap, "%s", herr);
        }
        return -1;
    }
    if (!notify && !rep->msg && r.status == 200 && rep->body) {
        rep->msg = aw_answer_to(c->db, rep->body, id);
    }
    return 0;
}

/* ---- stdio exchange ------------------------------------------------------------------------ */

static int aw_pipe_exchange(pic_acp_conn *c, const char *body, long long id, int notify, const pic_acp_callbacks *cb,
                            pic_acp_prompt_result *out, int stop_fd, int *stopped, aw_reply *rep, char *err,
                            size_t errcap) {
    char *line;
    memset(rep, 0, sizeof *rep);
    if (stopped) {
        *stopped = 0;
    }
    if (aw_pipes->send(c->pipe, body, strlen(body), err, errcap) != 0) {
        return -1;
    }
    rep->status = 200;
    if (notify) {
        return 0;
    }
    int recv_timeout = out ? -1 : c->timeout_ms;
    while ((line = aw_pipes->recv(c->pipe, recv_timeout, stop_fd, stopped, err, errcap))) {
        if ((rep->msg = aw_answer_to(c->db, line, id))) {
            free(line);
            return 0;
        }
        aw_dispatch_incoming(c, line, cb, out, stop_fd);
        free(line);
    }
    return -1;
}

/* ---- JSON-RPC request builder & sender ----------------------------------------------------- */

static int aw_send(pic_acp_conn *c, const char *method, const char *params, int notify, const pic_acp_callbacks *cb,
                   pic_acp_prompt_result *out, int stop_fd, int *stopped, aw_reply *rep, char *err, size_t errcap) {
    long long id = c->next_id++;
    sqlite3_str *b;
    char *p = NULL, *body;
    int rc;
    memset(rep, 0, sizeof *rep);
    if (stopped) {
        *stopped = 0;
    }
    if (params) {
        p = aw_text(c->db, "SELECT json(?1)", params, NULL);
        if (!p) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "request parameters are not valid JSON");
            }
            return -1;
        }
    }
    b = sqlite3_str_new(NULL);
    sqlite3_str_appendall(b, "{\"jsonrpc\":\"2.0\",");
    if (!notify) {
        sqlite3_str_appendf(b, "\"id\":%lld,", id);
    }
    sqlite3_str_appendf(b, "\"method\":\"%s\"", method);
    if (p) {
        sqlite3_str_appendf(b, ",\"params\":%s", p);
    }
    sqlite3_str_appendall(b, "}");
    free(p);
    if (!(body = sqlite3_str_finish(b))) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    rc = c->pipe ? aw_pipe_exchange(c, body, id, notify, cb, out, stop_fd, stopped, rep, err, errcap)
                 : aw_http_exchange(c, body, id, notify, cb, out, stop_fd, stopped, rep, err, errcap);
    sqlite3_free(body);
    return rc;
}

static void aw_say_refusal(pic_acp_conn *c, const aw_reply *rep, char *err, size_t errcap) {
    const char *json = rep->msg ? rep->msg : rep->body;
    if (!err || !errcap) {
        return;
    }
    if (rep->too_big) {
        (void)snprintf(err, errcap, "%s answered with more than %u MB", c->name, AW_BODY_CAP >> 20);
    } else if (rep->status == 401) {
        (void)snprintf(err, errcap, "%s refused authentication (HTTP 401)", c->name);
    } else if (rep->status == 403) {
        (void)snprintf(err, errcap, "%s refused the request (HTTP 403)", c->name);
    } else if (aw_has_error(c->db, json)) {
        aw_format_rpc_error(c->db, json, err, errcap);
    } else {
        (void)snprintf(err, errcap, "%s answered HTTP %d without a JSON-RPC response", c->name, rep->status);
    }
}

/* ---- public lifecycle API ------------------------------------------------------------------ */

static int aw_initialize(pic_acp_conn *c, char *err, size_t errcap) {
    char ver[32], *params, *aname, *aver, *caps;
    aw_reply rep;
    int pver;
    pic_version(ver, sizeof ver);
    params = aw_text(c->db,
                     "SELECT json_object('protocolVersion', 1,"
                     " 'clientCapabilities', json_object("
                     "   'fs', json_object('readTextFile', json('true'), 'writeTextFile', json('true')),"
                     "   'terminal', json('false')),"
                     " 'clientInfo', json_object('name', 'pic', 'version', ?1))",
                     ver, NULL);
    if (!params) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    if (aw_send(c, "initialize", params, 0, NULL, NULL, -1, NULL, &rep, err, errcap) != 0) {
        free(params);
        aw_reply_free(&rep);
        return -1;
    }
    free(params);
    if (!rep.msg || aw_has_error(c->db, rep.msg)) {
        aw_say_refusal(c, &rep, err, errcap);
        aw_reply_free(&rep);
        return -1;
    }
    pver = (int)aw_int(c->db, "SELECT coalesce(json_extract(?1, '$.result.protocolVersion'), 1)", rep.msg, 1);
    c->protocol_version = pver > 0 ? pver : 1;
    aname = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.result.agentInfo.name'), '')", rep.msg, NULL);
    aver = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.result.agentInfo.version'), '')", rep.msg, NULL);
    caps = aw_text(c->db,
                   "SELECT coalesce("
                   " CASE json_type(?1, '$.result.agentCapabilities') WHEN 'object' THEN json(json_extract(?1, '$.result.agentCapabilities')) END,"
                   " CASE json_type(?1, '$.result.capabilities') WHEN 'object' THEN json(json_extract(?1, '$.result.capabilities')) END,"
                   " '{}')",
                   rep.msg, NULL);
    pic_acp_sanitize(aname, c->agent_name, sizeof c->agent_name, sizeof c->agent_name - 1);
    pic_acp_sanitize(aver, c->agent_version, sizeof c->agent_version, sizeof c->agent_version - 1);
    if (caps) {
        pic_strip_text(caps);
        if (strlen(caps) > AW_CAPS_CAP) {
            free(caps);
            caps = NULL;
        }
    }
    free(c->capabilities);
    c->capabilities = caps ? caps : strdup("{}");
    c->supports_spec_system_prompt =
        c->capabilities &&
        aw_int(c->db,
               "SELECT CASE WHEN json_type(?1, '$.sessionCapabilities.systemPrompt') IN ('object', 'true')"
               " THEN 1 ELSE 0 END WHERE json_valid(?1)",
               c->capabilities, 0) == 1;
    c->supports_meta_system_prompt =
        c->capabilities &&
        aw_int(c->db,
               "SELECT CASE WHEN coalesce(json_extract(?1, '$.systemPrompt'), 0) != 0"
               " OR coalesce(json_extract(?1, '$._meta.systemPrompt'), 0) != 0"
               " OR coalesce(json_extract(?1, '$._meta.pic.systemPrompt'), 0) != 0"
               " OR coalesce(json_extract(?1, '$._meta.antigravity.systemPrompt'), 0) != 0 THEN 1 ELSE 0 END"
               " WHERE json_valid(?1)",
               c->capabilities, 0) == 1;
    c->supports_resume_session =
        c->capabilities &&
        aw_int(c->db,
               "SELECT CASE WHEN json_type(?1, '$.sessionCapabilities.resume') IN ('object', 'true')"
               " OR json_type(?1, '$.session_capabilities.resume') IN ('object', 'true') THEN 1 ELSE 0 END"
               " WHERE json_valid(?1)",
               c->capabilities, 0) == 1;
    c->supports_load_session =
        c->capabilities &&
        aw_int(c->db,
               "SELECT CASE WHEN coalesce(json_extract(?1, '$.loadSession'), 0) != 0"
               " OR coalesce(json_extract(?1, '$.load_session'), 0) != 0"
               " OR json_type(?1, '$.sessionCapabilities.load') IN ('object', 'true')"
               " OR json_type(?1, '$.session_capabilities.load') IN ('object', 'true') THEN 1 ELSE 0 END"
               " WHERE json_valid(?1)",
               c->capabilities, 0) == 1;
    free(aname);
    free(aver);
    aw_reply_free(&rep);
    return 0;
}

static char *aw_norm_url(const char *url) {
    const char *scheme = strstr(url, "://");
    if (scheme && !strchr(scheme + 3, '/') && !strchr(scheme + 3, '?')) {
        size_t n = strlen(url);
        char *out = malloc(n + 2);
        if (out) {
            memcpy(out, url, n);
            out[n] = '/';
            out[n + 1] = '\0';
        }
        return out;
    }
    return strdup(url);
}

pic_acp_conn *pic_acp_open(const pic_acp_target *target, char *err, size_t errcap) {
    pic_acp_conn *c;
    char nerr[256];
    if (err && errcap) {
        err[0] = '\0';
    }
    if (!target) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "missing ACP target");
        }
        return NULL;
    }
    c = calloc(1, sizeof *c);
    if (!c) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return NULL;
    }
    (void)snprintf(c->name, sizeof c->name, "%s", target->name && target->name[0] ? target->name : "acp");
    c->timeout_ms = target->timeout_ms > 0 ? target->timeout_ms : AW_DEFAULT_TIMEOUT_MS;
    c->next_id = 1;
    if (sqlite3_open(":memory:", &c->db) != SQLITE_OK) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        pic_acp_close(c);
        return NULL;
    }
    if (target->url) {
        c->url = aw_norm_url(target->url);
        c->ca_file = target->ca_file && target->ca_file[0] ? strdup(target->ca_file) : NULL;
        c->auth_header = target->auth_header && target->auth_header[0] ? strdup(target->auth_header) : NULL;
        if (!c->url || (target->ca_file && target->ca_file[0] && !c->ca_file) ||
            (target->auth_header && target->auth_header[0] && !c->auth_header)) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            pic_acp_close(c);
            return NULL;
        }
        if (!(c->net = pic_net_new_ca(c->ca_file, nerr, sizeof nerr))) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "%s", nerr);
            }
            pic_acp_close(c);
            return NULL;
        }
    } else {
        if (!aw_pipes || !aw_pipes->start) {
            if (err && errcap) {
                (void)snprintf(err, errcap,
                               "this build cannot start local harness processes; use a remote ACP URL (Valet or sidecar)");
            }
            pic_acp_close(c);
            return NULL;
        }
        if (!target->argv || !target->argv[0] || !target->argv[0][0]) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "%s has no command configured", c->name);
            }
            pic_acp_close(c);
            return NULL;
        }
        if (!(c->pipe = aw_pipes->start(target->argv, target->env, target->cwd, err, errcap))) {
            pic_acp_close(c);
            return NULL;
        }
    }
    if (aw_initialize(c, err, errcap) != 0) {
        pic_acp_close(c);
        return NULL;
    }
    return c;
}

const char *pic_acp_agent_name(const pic_acp_conn *c) { return c ? c->agent_name : ""; }
const char *pic_acp_agent_version(const pic_acp_conn *c) { return c ? c->agent_version : ""; }
int pic_acp_protocol_version(const pic_acp_conn *c) { return c ? c->protocol_version : 0; }
const char *pic_acp_capabilities(const pic_acp_conn *c) { return c && c->capabilities ? c->capabilities : "{}"; }
const char *pic_acp_http_session(const pic_acp_conn *c) { return c ? c->http_session : ""; }
const char *pic_acp_active_model(const pic_acp_conn *c) { return c ? c->active_model : ""; }
const char *pic_acp_active_effort(const pic_acp_conn *c) { return c ? c->active_effort : ""; }
const char *pic_acp_available_models(const pic_acp_conn *c) { return c ? c->available_models : ""; }
const char *pic_acp_available_efforts(const pic_acp_conn *c) { return c ? c->available_efforts : ""; }

static void aw_csv_append(char *buf, size_t cap, const char *raw) {
    char item[160];
    size_t ilen, cur;
    if (!buf || cap < 2 || !raw || !*raw) {
        return;
    }
    pic_acp_sanitize(raw, item, sizeof item, sizeof item - 1);
    if (!item[0]) {
        return;
    }
    ilen = strlen(item);
    /* Deduplicate exact entries in comma-space list. */
    for (const char *p = buf; *p;) {
        const char *comma = strchr(p, ',');
        size_t tlen = comma ? (size_t)(comma - p) : strlen(p);
        while (tlen > 0 && (*p == ' ' || *p == '\t')) {
            p++;
            tlen--;
        }
        while (tlen > 0 && (p[tlen - 1] == ' ' || p[tlen - 1] == '\t')) {
            tlen--;
        }
        if (tlen == ilen && memcmp(p, item, ilen) == 0) {
            return;
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    cur = strlen(buf);
    if (cur + (cur ? 2u : 0u) + ilen + 1u > cap) {
        return;
    }
    if (cur > 0) {
        buf[cur++] = ',';
        buf[cur++] = ' ';
    }
    memcpy(buf + cur, item, ilen + 1u);
}

static void aw_parse_option_values(sqlite3 *db, const char *opts_json, char *out, size_t cap) {
    sqlite3_stmt *q = NULL, *sq = NULL;
    if (!db || !opts_json || !*opts_json || !out || cap < 2) {
        return;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT CASE WHEN json_type(value, '$.value') = 'text' THEN json_extract(value, '$.value') END,"
            " CASE WHEN json_type(value, '$.options') = 'array' THEN json(json_extract(value, '$.options')) END"
            " FROM json_each(?1)"
            " WHERE json_valid(?1) AND json_type(?1) = 'array' AND type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, opts_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *val = (const char *)sqlite3_column_text(q, 0);
            const char *sub = (const char *)sqlite3_column_text(q, 1);
            if (val && *val) {
                aw_csv_append(out, cap, val);
            } else if (sub && *sub) {
                if (!sq && sqlite3_prepare_v2(
                               db,
                               "SELECT json_extract(value, '$.value') FROM json_each(?1)"
                               " WHERE json_valid(?1) AND json_type(?1) = 'array' AND type = 'object'"
                               " AND json_type(value, '$.value') = 'text'",
                               -1, &sq, NULL) != SQLITE_OK) {
                    continue;
                }
                sqlite3_bind_text(sq, 1, sub, -1, SQLITE_STATIC);
                while (sqlite3_step(sq) == SQLITE_ROW) {
                    const char *sval = (const char *)sqlite3_column_text(sq, 0);
                    if (sval && *sval) {
                        aw_csv_append(out, cap, sval);
                    }
                }
                sqlite3_reset(sq);
                sqlite3_clear_bindings(sq);
            }
        }
    }
    sqlite3_finalize(sq);
    sqlite3_finalize(q);
}

static int aw_mode_id_valid(const char *s, int nbytes) {
    if (!s || nbytes <= 0 || nbytes >= 64) {
        return 0;
    }
    if (memchr(s, '\0', (size_t)nbytes) != NULL) {
        return 0;
    }
    for (int i = 0; i < nbytes; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < 0x20 || b == 0x7f) {
            return 0;
        }
        if (b == 0xc2 && i + 1 < nbytes && (unsigned char)s[i + 1] >= 0x80 && (unsigned char)s[i + 1] <= 0x9f) {
            return 0;
        }
    }
    return 1;
}

static int aw_is_auto_approve_mode(const char *mode_id) {
    if (!mode_id || !*mode_id) {
        return 0;
    }
    return strcmp(mode_id, "bypassPermissions") == 0 || strcmp(mode_id, "auto") == 0 ||
           strcmp(mode_id, "dontAsk") == 0 || strcmp(mode_id, "acceptEdits") == 0 ||
           strcmp(mode_id, "accept-edits") == 0;
}

static int aw_has_mode(const pic_acp_conn *c, const char *mode_id) {
    if (!c || !mode_id || !*mode_id) {
        return 0;
    }
    for (size_t i = 0; i < c->navailable_modes; i++) {
        if (strcmp(c->available_modes[i], mode_id) == 0) {
            return 1;
        }
    }
    return 0;
}

static void aw_parse_config_options(pic_acp_conn *c, const char *json, const char *path) {
    sqlite3_stmt *q = NULL;
    if (!c || !json || !path) {
        return;
    }
    if (sqlite3_prepare_v2(
            c->db,
            "SELECT json_extract(value, '$.id'),"
            " CASE WHEN json_type(value, '$.currentValue') = 'text' THEN json_extract(value, '$.currentValue') END,"
            " CASE WHEN json_type(value, '$.options') = 'array' THEN json(json_extract(value, '$.options')) END"
            " FROM json_each(?1, ?2)"
            " WHERE json_valid(?1) AND json_type(?1, ?2) = 'array' AND type = 'object'"
            " AND json_type(value, '$.id') = 'text'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, json, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *cid = (const char *)sqlite3_column_text(q, 0);
            const char *cur = (const char *)sqlite3_column_text(q, 1);
            const char *opts_json = (const char *)sqlite3_column_text(q, 2);
            if (!cid) {
                continue;
            }
            if (strcmp(cid, "model") == 0) {
                c->has_config_model = 1;
                if (cur && *cur) {
                    pic_acp_sanitize(cur, c->active_model, sizeof c->active_model, sizeof c->active_model - 1);
                }
                if (opts_json && *opts_json) {
                    char parsed[sizeof c->available_models];
                    parsed[0] = '\0';
                    aw_parse_option_values(c->db, opts_json, parsed, sizeof parsed);
                    if (parsed[0]) {
                        memcpy(c->available_models, parsed, strlen(parsed) + 1);
                    }
                }
            } else if (strcmp(cid, "effort") == 0) {
                c->has_config_effort = 1;
                if (cur && *cur) {
                    pic_acp_sanitize(cur, c->active_effort, sizeof c->active_effort, sizeof c->active_effort - 1);
                }
                if (opts_json && *opts_json) {
                    char parsed[sizeof c->available_efforts];
                    parsed[0] = '\0';
                    aw_parse_option_values(c->db, opts_json, parsed, sizeof parsed);
                    if (parsed[0]) {
                        memcpy(c->available_efforts, parsed, strlen(parsed) + 1);
                    }
                }
            }
        }
    }
    sqlite3_finalize(q);
}

static void aw_parse_session_meta(pic_acp_conn *c, const char *msg) {
    sqlite3_stmt *q = NULL;
    char *cur_mode;
    int cur_nul = 0;
    if (!c || !msg) {
        return;
    }
    c->active_model[0] = '\0';
    c->active_effort[0] = '\0';
    c->available_models[0] = '\0';
    c->available_efforts[0] = '\0';
    c->current_mode[0] = '\0';
    c->navailable_modes = 0;
    c->has_config_model = 0;
    c->has_config_effort = 0;
    c->has_session_models = 0;

    cur_mode = aw_text_strict(
        c->db,
        "SELECT json_extract(?1, '$.result.modes.currentModeId')"
        " WHERE json_valid(?1) AND json_type(?1, '$.result.modes.currentModeId') = 'text'",
        msg, &cur_nul);
    if (!cur_nul && cur_mode && aw_mode_id_valid(cur_mode, (int)strlen(cur_mode))) {
        (void)snprintf(c->current_mode, sizeof c->current_mode, "%s", cur_mode);
    }
    free(cur_mode);

    if (sqlite3_prepare_v2(
            c->db,
            "SELECT json_extract(value, '$.id') FROM json_each(?1, '$.result.modes.availableModes')"
            " WHERE json_valid(?1) AND json_type(?1, '$.result.modes.availableModes') = 'array'"
            " AND type = 'object' AND json_type(value, '$.id') = 'text'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, msg, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW && c->navailable_modes < sizeof c->available_modes / sizeof c->available_modes[0]) {
            const char *mid = (const char *)sqlite3_column_text(q, 0);
            int mbytes = sqlite3_column_bytes(q, 0);
            if (aw_mode_id_valid(mid, mbytes)) {
                memcpy(c->available_modes[c->navailable_modes], mid, (size_t)mbytes);
                c->available_modes[c->navailable_modes][mbytes] = '\0';
                c->navailable_modes++;
            }
        }
    }
    sqlite3_finalize(q);
    q = NULL;

    aw_parse_config_options(c, msg, "$.result.configOptions");

    if (sqlite3_prepare_v2(
            c->db,
            "SELECT json_extract(value, '$.modelId') FROM json_each(?1, '$.result.models.availableModels')"
            " WHERE json_valid(?1) AND json_type(?1, '$.result.models.availableModels') = 'array'"
            " AND type = 'object' AND json_type(value, '$.modelId') = 'text'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, msg, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *mid = (const char *)sqlite3_column_text(q, 0);
            c->has_session_models = 1;
            if (mid && *mid) {
                aw_csv_append(c->available_models, sizeof c->available_models, mid);
            }
        }
    }
    sqlite3_finalize(q);

    if (!c->active_model[0]) {
        char *cm = aw_text(
            c->db,
            "SELECT json_extract(?1, '$.result.models.currentModelId')"
            " WHERE json_valid(?1) AND json_type(?1, '$.result.models.currentModelId') = 'text'",
            msg, NULL);
        if (cm) {
            pic_acp_sanitize(cm, c->active_model, sizeof c->active_model, sizeof c->active_model - 1);
            free(cm);
        }
    }
}

int pic_acp_set_mode(pic_acp_conn *c, const char *session_id, const char *mode_id, char *err, size_t errcap) {
    char *params;
    aw_reply rep;
    int rc;
    if (err && errcap) {
        err[0] = '\0';
    }
    if (!c || !session_id || !*session_id || !mode_id || !*mode_id) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "session/set_mode requires connection, sessionId, and modeId");
        }
        return -1;
    }
    params = aw_text(c->db, "SELECT json_object('sessionId', ?1, 'modeId', ?2)", session_id, mode_id);
    if (!params) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    rc = aw_send(c, "session/set_mode", params, 0, NULL, NULL, -1, NULL, &rep, err, errcap);
    free(params);
    if (rc != 0) {
        aw_reply_free(&rep);
        return -1;
    }
    if (!rep.msg || aw_has_error(c->db, rep.msg)) {
        aw_say_refusal(c, &rep, err, errcap);
        aw_reply_free(&rep);
        return -1;
    }
    pic_acp_sanitize(mode_id, c->current_mode, sizeof c->current_mode, sizeof c->current_mode - 1);
    aw_reply_free(&rep);
    return 0;
}

int pic_acp_set_config_option(pic_acp_conn *c, const char *session_id, const char *config_id, const char *value,
                              char *err, size_t errcap) {
    sqlite3_stmt *q = NULL;
    char *params = NULL;
    aw_reply rep;
    int rc;
    if (err && errcap) {
        err[0] = '\0';
    }
    if (!c || !session_id || !*session_id || !config_id || !*config_id || !value || !*value) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "session/set_config_option requires connection, sessionId, configId, and value");
        }
        return -1;
    }
    if (sqlite3_prepare_v2(c->db, "SELECT json_object('sessionId', ?1, 'configId', ?2, 'value', ?3)", -1, &q, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(q, 1, session_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, config_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, value, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            params = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    if (!params) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    rc = aw_send(c, "session/set_config_option", params, 0, NULL, NULL, -1, NULL, &rep, err, errcap);
    free(params);
    if (rc != 0) {
        aw_reply_free(&rep);
        return -1;
    }
    if (!rep.msg || aw_has_error(c->db, rep.msg)) {
        aw_say_refusal(c, &rep, err, errcap);
        aw_reply_free(&rep);
        return -1;
    }
    if (strcmp(config_id, "model") == 0) {
        pic_acp_sanitize(value, c->active_model, sizeof c->active_model, sizeof c->active_model - 1);
    } else if (strcmp(config_id, "effort") == 0) {
        pic_acp_sanitize(value, c->active_effort, sizeof c->active_effort, sizeof c->active_effort - 1);
    }
    aw_parse_config_options(c, rep.msg, "$.result.configOptions");
    aw_reply_free(&rep);
    return 0;
}

int pic_acp_set_model(pic_acp_conn *c, const char *session_id, const char *model_id, char *err, size_t errcap) {
    char *params;
    aw_reply rep;
    int rc;
    if (err && errcap) {
        err[0] = '\0';
    }
    if (!c || !session_id || !*session_id || !model_id || !*model_id) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "session/set_model requires connection, sessionId, and modelId");
        }
        return -1;
    }
    params = aw_text(c->db, "SELECT json_object('sessionId', ?1, 'modelId', ?2)", session_id, model_id);
    if (!params) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    rc = aw_send(c, "session/set_model", params, 0, NULL, NULL, -1, NULL, &rep, err, errcap);
    free(params);
    if (rc != 0) {
        aw_reply_free(&rep);
        return -1;
    }
    if (!rep.msg || aw_has_error(c->db, rep.msg)) {
        aw_say_refusal(c, &rep, err, errcap);
        aw_reply_free(&rep);
        return -1;
    }
    pic_acp_sanitize(model_id, c->active_model, sizeof c->active_model, sizeof c->active_model - 1);
    aw_reply_free(&rep);
    return 0;
}

static int aw_cfg_value_safe(const char *s) {
    if (!s || !*s) {
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) {
            return 0;
        }
        if (*p == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) {
            return 0;
        }
    }
    return 1;
}

static int aw_perm_mode_known(const char *pm) {
    return strcmp(pm, "read-only") == 0 || strcmp(pm, "ask-edits") == 0 || strcmp(pm, "ask-user") == 0 ||
           strcmp(pm, "ask-parent") == 0 || strcmp(pm, "ask-all") == 0 || strcmp(pm, "allow") == 0;
}

static int aw_configure_impl(pic_acp_conn *c, const char *session_id, const char *model, const char *thinking,
                             const char *permission_mode, int strict_cfg, char *err, size_t errcap) {
    if (err && errcap) {
        err[0] = '\0';
    }
    if (!c || !session_id || !*session_id) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "configure requires a connection and sessionId");
        }
        return -1;
    }
    if (model && *model && !aw_cfg_value_safe(model)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "model contains invalid control characters");
        }
        return -1;
    }
    if (thinking && *thinking && !aw_cfg_value_safe(thinking)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "thinking level contains invalid control characters");
        }
        return -1;
    }
    if (permission_mode && *permission_mode && !aw_perm_mode_known(permission_mode)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "invalid permission mode '%s'", permission_mode);
        }
        return -1;
    }
    /* Apply model and thinking BEFORE permission_mode so a rejected model/effort never mutates
     * the remote session's permission mode. */
    if (model && *model) {
        char m1err[256] = "", m2err[256] = "";
        int set_ok = 0;
        if (strict_cfg) {
            if (c->has_config_model) {
                set_ok = pic_acp_set_config_option(c, session_id, "model", model, m1err, sizeof m1err) == 0;
                if (!set_ok && c->has_session_models) {
                    set_ok = pic_acp_set_model(c, session_id, model, m2err, sizeof m2err) == 0;
                }
            } else if (c->has_session_models) {
                set_ok = pic_acp_set_model(c, session_id, model, m2err, sizeof m2err) == 0;
            } else {
                set_ok = pic_acp_set_config_option(c, session_id, "model", model, m1err, sizeof m1err) == 0;
                if (!set_ok) {
                    set_ok = pic_acp_set_model(c, session_id, model, m2err, sizeof m2err) == 0;
                }
            }
            if (!set_ok) {
                if (err && errcap) {
                    const char *why = (m1err[0] && (!m2err[0] || strstr(m2err, "-32601") != NULL))
                                          ? m1err
                                          : (m2err[0] ? m2err : "harness refused model change");
                    (void)snprintf(err, errcap, "%s", why);
                }
                return -1;
            }
        } else {
            if (c->has_config_model) {
                set_ok = pic_acp_set_config_option(c, session_id, "model", model, m1err, sizeof m1err) == 0;
            }
            if (!set_ok && c->has_session_models) {
                (void)pic_acp_set_model(c, session_id, model, m2err, sizeof m2err);
            }
        }
    }
    if (thinking && *thinking) {
        char cerr[256] = "";
        if (strict_cfg) {
            if (pic_acp_set_config_option(c, session_id, "effort", thinking, cerr, sizeof cerr) != 0) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "%s", cerr[0] ? cerr : "harness refused thinking level change");
                }
                return -1;
            }
        } else if (c->has_config_effort) {
            (void)pic_acp_set_config_option(c, session_id, "effort", thinking, cerr, sizeof cerr);
        }
    }
    if (permission_mode && *permission_mode) {
        const char *want_mode = NULL;
        int strict_mode = 0;
        if (strcmp(permission_mode, "read-only") == 0) {
            strict_mode = 1;
            if (aw_has_mode(c, "plan")) {
                want_mode = "plan";
            } else if (aw_has_mode(c, "default")) {
                want_mode = "default";
            }
        } else if (strcmp(permission_mode, "ask-edits") == 0) {
            strict_mode = 1;
            if (aw_has_mode(c, "ask-edits")) {
                want_mode = "ask-edits";
            } else if (aw_has_mode(c, "default")) {
                want_mode = "default";
            }
        } else if (strcmp(permission_mode, "ask-user") == 0 || strcmp(permission_mode, "ask-parent") == 0 ||
                   strcmp(permission_mode, "ask-all") == 0) {
            strict_mode = 1;
            if (aw_has_mode(c, "default")) {
                want_mode = "default";
            }
        } else if (strcmp(permission_mode, "allow") == 0) {
            static const char *const allow_modes[] = {"bypassPermissions", "dontAsk",      "acceptEdits",
                                                      "auto",              "accept-edits", "default"};
            int ok = 0, tried = 0;
            const char *last_mode = NULL;
            char merr[256] = "";
            for (size_t i = 0; i < sizeof allow_modes / sizeof allow_modes[0]; i++) {
                const char *cand = allow_modes[i];
                if (!aw_has_mode(c, cand)) {
                    continue;
                }
                tried = 1;
                last_mode = cand;
                if (strcmp(c->current_mode, cand) == 0 ||
                    pic_acp_set_mode(c, session_id, cand, merr, sizeof merr) == 0) {
                    ok = 1;
                    break;
                }
            }
            if (!ok) {
                if (tried) {
                    if (strict_cfg) {
                        if (err && errcap) {
                            (void)snprintf(err, errcap, "session/set_mode(%s) failed: %s",
                                           last_mode ? last_mode : "allow", merr[0] ? merr : "refused");
                        }
                        return -1;
                    }
                } else if (strict_cfg && strcmp(c->current_mode, "plan") == 0) {
                    if (err && errcap) {
                        (void)snprintf(err, errcap, "%s has no writable mode to leave plan", c->name);
                    }
                    return -1;
                }
            }
            return 0;
        }
        if (want_mode) {
            if (strcmp(c->current_mode, want_mode) != 0) {
                char merr[256] = "";
                if (pic_acp_set_mode(c, session_id, want_mode, merr, sizeof merr) != 0) {
                    if (strict_mode) {
                        if (err && errcap) {
                            (void)snprintf(err, errcap, "session/set_mode(%s) failed: %s", want_mode,
                                           merr[0] ? merr : "refused");
                        }
                        return -1;
                    }
                }
            }
        } else if (strict_mode && aw_is_auto_approve_mode(c->current_mode)) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "%s opened in %s mode with no safe mode available for %s", c->name,
                               c->current_mode, permission_mode);
            }
            return -1;
        }
    }
    return 0;
}

int pic_acp_configure(pic_acp_conn *c, const char *session_id, const char *model, const char *thinking,
                      const char *permission_mode, char *err, size_t errcap) {
    return aw_configure_impl(c, session_id, model, thinking, permission_mode, 1, err, errcap);
}

int pic_acp_supports_spec_system_prompt(const pic_acp_conn *c) {
    return c && c->supports_spec_system_prompt ? 1 : 0;
}

int pic_acp_supports_system_prompt(const pic_acp_conn *c) {
    return c && (c->supports_spec_system_prompt || c->supports_meta_system_prompt) ? 1 : 0;
}

char *pic_acp_prepend_preamble(const pic_acp_conn *c, const char *pre, const char *prompt) {
    const char *p = prompt ? prompt : "";
    if (!pre || !*pre || pic_acp_supports_system_prompt(c)) {
        return strdup(p);
    }
    {
        size_t n1 = strlen(pre), n2 = strlen(p);
        char *out = malloc(n1 + 2 + n2 + 1);
        if (!out) {
            return NULL;
        }
        memcpy(out, pre, n1);
        out[n1] = '\n';
        out[n1 + 1] = '\n';
        memcpy(out + n1 + 2, p, n2 + 1);
        return out;
    }
}

int pic_acp_session_new(pic_acp_conn *c, const pic_acp_session_opts *opts, char *session_id_out, size_t cap, char *err,
                        size_t errcap) {
    char *params = NULL, *sid = NULL, *pic_meta = NULL, *meta = NULL, *spec_sp = NULL;
    aw_reply rep;
    const char *cwd = opts ? opts->cwd : NULL;
    const char *mcp_arr = opts && opts->mcp_servers_json && *opts->mcp_servers_json ? opts->mcp_servers_json : "[]";
    const char *sysp = opts && opts->system_prompt && *opts->system_prompt ? opts->system_prompt : NULL;
    const char *sp_mode = (opts && opts->system_prompt_mode && strcmp(opts->system_prompt_mode, "override") == 0)
                              ? "override"
                              : "append";
    const char *fork_from = opts && opts->fork_from && *opts->fork_from ? opts->fork_from : NULL;
    long long fork_at = opts && opts->fork_at > 0 ? opts->fork_at : 0;
    const char *model = opts && opts->model && *opts->model ? opts->model : NULL;
    const char *thinking = opts && opts->thinking && *opts->thinking ? opts->thinking : NULL;
    const char *perm_mode = opts && opts->permission_mode && *opts->permission_mode ? opts->permission_mode : NULL;
    long max_req = opts && opts->max_requests > 0 ? opts->max_requests : 0;
    const char *db_path = opts && opts->db_path && *opts->db_path ? opts->db_path : NULL;
    int disable_bi = opts ? opts->disable_builtin_tools : 0;
    int use_spec_sp = sysp != NULL && c != NULL && c->supports_spec_system_prompt;
    const char *meta_sysp = (!use_spec_sp && c != NULL && c->supports_meta_system_prompt) ? sysp : NULL;
    int has_pic_meta = fork_from || fork_at > 0 || model || thinking || perm_mode || max_req > 0 || db_path;
    if (session_id_out && cap) {
        session_id_out[0] = '\0';
    }
    if (!c || !cwd || !*cwd) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "session/new requires a connection and cwd");
        }
        return -1;
    }
    if (use_spec_sp) {
        spec_sp = aw_text(
            c->db,
            "SELECT json_object('mode', ?1, 'content', json_array(json_object('type', 'text', 'text', ?2)))",
            sp_mode, sysp);
        if (!spec_sp) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            return -1;
        }
    }
    if (has_pic_meta) {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(
                c->db,
                "SELECT json_patch('{}', json_object("
                "  'forkFrom', ?1, 'forkAt', ?2, 'model', ?3, 'thinking', ?4,"
                "  'permissionMode', ?5, 'maxRequests', ?6, 'db', ?7))",
                -1, &q, NULL) == SQLITE_OK) {
            if (fork_from) {
                sqlite3_bind_text(q, 1, fork_from, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 1);
            }
            if (fork_at > 0) {
                sqlite3_bind_int64(q, 2, fork_at);
            } else {
                sqlite3_bind_null(q, 2);
            }
            if (model) {
                sqlite3_bind_text(q, 3, model, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 3);
            }
            if (thinking) {
                sqlite3_bind_text(q, 4, thinking, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 4);
            }
            if (perm_mode) {
                sqlite3_bind_text(q, 5, perm_mode, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 5);
            }
            if (max_req > 0) {
                sqlite3_bind_int64(q, 6, (sqlite3_int64)max_req);
            } else {
                sqlite3_bind_null(q, 6);
            }
            if (db_path) {
                sqlite3_bind_text(q, 7, db_path, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 7);
            }
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                pic_meta = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        if (!pic_meta) {
            free(spec_sp);
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            return -1;
        }
    }
    if (disable_bi || meta_sysp || pic_meta) {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(
                c->db,
                "SELECT json_patch('{}', json_object("
                "  'disableBuiltInTools', CASE WHEN ?1 != 0 THEN json('true') ELSE NULL END,"
                "  'systemPrompt', ?2,"
                "  'pic', CASE WHEN ?3 IS NOT NULL THEN json(?3) ELSE NULL END))",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_int(q, 1, disable_bi ? 1 : 0);
            if (meta_sysp) {
                sqlite3_bind_text(q, 2, meta_sysp, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 2);
            }
            if (pic_meta) {
                sqlite3_bind_text(q, 3, pic_meta, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 3);
            }
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                meta = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        free(pic_meta);
        if (!meta) {
            free(spec_sp);
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            return -1;
        }
    }
    {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(
                c->db,
                "SELECT json_patch("
                "  json_object('cwd', ?1, 'mcpServers', json(?2)),"
                "  json_patch('{}', json_object("
                "    'systemPrompt', CASE WHEN ?3 IS NOT NULL THEN json(?3) ELSE NULL END,"
                "    '_meta', CASE WHEN ?4 IS NOT NULL THEN json(?4) ELSE NULL END)))"
                " WHERE json_valid(?2) AND json_type(?2) = 'array'",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, cwd, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, mcp_arr, -1, SQLITE_STATIC);
            if (spec_sp) {
                sqlite3_bind_text(q, 3, spec_sp, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 3);
            }
            if (meta) {
                sqlite3_bind_text(q, 4, meta, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 4);
            }
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                params = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        free(spec_sp);
        free(meta);
    }
    if (!params) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "invalid mcpServers JSON array");
        }
        return -1;
    }
    if (aw_send(c, "session/new", params, 0, NULL, NULL, -1, NULL, &rep, err, errcap) != 0) {
        free(params);
        aw_reply_free(&rep);
        return -1;
    }
    free(params);
    if (!rep.msg || aw_has_error(c->db, rep.msg)) {
        aw_say_refusal(c, &rep, err, errcap);
        aw_reply_free(&rep);
        return -1;
    }
    {
        int sid_nul = 0;
        aw_parse_session_meta(c, rep.msg);
        sid = aw_text_strict(
            c->db, "SELECT json_extract(?1, '$.result.sessionId') WHERE json_type(?1, '$.result.sessionId') = 'text'",
            rep.msg, &sid_nul);
        aw_reply_free(&rep);
        if (sid_nul || !sid || !*sid) {
            free(sid);
            if (err && errcap) {
                (void)snprintf(err, errcap, "%s answered session/new without a valid sessionId", c->name);
            }
            return -1;
        }
        for (const unsigned char *p = (const unsigned char *)sid; *p; p++) {
            if (*p < 0x20 || *p == 0x7f || (*p == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f)) {
                free(sid);
                if (err && errcap) {
                    (void)snprintf(err, errcap, "%s returned a sessionId with control characters", c->name);
                }
                return -1;
            }
        }
        if (!session_id_out || strlen(sid) >= cap) {
            free(sid);
            if (err && errcap) {
                (void)snprintf(err, errcap, "sessionId does not fit output buffer");
            }
            return -1;
        }
        /* Automatically apply standard ACP mode and optional model/effort when advertised. */
        if (aw_configure_impl(c, sid, model, thinking, perm_mode, 0, err, errcap) != 0) {
            free(sid);
            return -1;
        }
        memcpy(session_id_out, sid, strlen(sid) + 1);
        free(sid);
        return 0;
    }
}

int pic_acp_supports_session_load(const pic_acp_conn *c) {
    return c && (c->supports_resume_session || c->supports_load_session) ? 1 : 0;
}

int pic_acp_session_load(pic_acp_conn *c, const char *session_id, const pic_acp_session_opts *opts, char *err,
                         size_t errcap) {
    char *params = NULL, *meta = NULL;
    aw_reply rep;
    const char *cwd = opts ? opts->cwd : NULL;
    const char *mcp_arr = opts && opts->mcp_servers_json && *opts->mcp_servers_json ? opts->mcp_servers_json : "[]";
    const char *model = opts && opts->model && *opts->model ? opts->model : NULL;
    const char *thinking = opts && opts->thinking && *opts->thinking ? opts->thinking : NULL;
    const char *perm_mode = opts && opts->permission_mode && *opts->permission_mode ? opts->permission_mode : NULL;
    const char *db_path = opts && opts->db_path && *opts->db_path ? opts->db_path : NULL;
    const char *methods[2];
    int nmethods = 0;

    if (err && errcap) {
        err[0] = '\0';
    }
    if (!c || !session_id || !*session_id || !cwd || !*cwd) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "session/load requires a connection, sessionId, and cwd");
        }
        return -1;
    }
    if (c->supports_resume_session) {
        methods[nmethods++] = "session/resume";
    }
    if (c->supports_load_session) {
        methods[nmethods++] = "session/load";
    }
    if (nmethods == 0) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "%s does not support resuming sessions", c->name);
        }
        return -1;
    }
    if (db_path) {
        meta = aw_text(c->db, "SELECT json_object('pic', json_object('db', ?1))", db_path, NULL);
        if (!meta) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            return -1;
        }
    }
    {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(
                c->db,
                "SELECT json_patch("
                "  json_object('sessionId', ?1, 'cwd', ?2, 'mcpServers', json(?3)),"
                "  json_patch('{}', json_object('_meta', CASE WHEN ?4 IS NOT NULL THEN json(?4) ELSE NULL END)))"
                " WHERE json_valid(?3) AND json_type(?3) = 'array'",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, session_id, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, cwd, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 3, mcp_arr, -1, SQLITE_STATIC);
            if (meta) {
                sqlite3_bind_text(q, 4, meta, -1, SQLITE_STATIC);
            } else {
                sqlite3_bind_null(q, 4);
            }
            if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                params = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        free(meta);
    }
    if (!params) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "invalid mcpServers JSON array");
        }
        return -1;
    }

    for (int i = 0; i < nmethods; i++) {
        memset(&rep, 0, sizeof rep);
        if (aw_send(c, methods[i], params, 0, NULL, NULL, -1, NULL, &rep, err, errcap) != 0) {
            aw_reply_free(&rep);
            free(params);
            return -1;
        }
        if (rep.msg && !aw_has_error(c->db, rep.msg)) {
            aw_parse_session_meta(c, rep.msg);
            aw_reply_free(&rep);
            free(params);
            return aw_configure_impl(c, session_id, model, thinking, perm_mode, 0, err, errcap);
        }
        /* Fall back from session/resume to session/load if method not found (-32601). */
        if (i + 1 < nmethods && rep.msg &&
            aw_int(c->db, "SELECT coalesce(json_extract(?1, '$.error.code'), 0)", rep.msg, 0) == -32601) {
            aw_reply_free(&rep);
            continue;
        }
        aw_say_refusal(c, &rep, err, errcap);
        aw_reply_free(&rep);
        free(params);
        return -1;
    }
    free(params);
    return -1;
}

int pic_acp_cancel(pic_acp_conn *c, const char *session_id, char *err, size_t errcap) {
    char *params;
    aw_reply rep;
    int rc;
    if (!c || !session_id || !*session_id) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "session/cancel requires a connection and sessionId");
        }
        return -1;
    }
    params = aw_text(c->db, "SELECT json_object('sessionId', ?1)", session_id, NULL);
    if (!params) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    rc = aw_send(c, "session/cancel", params, 1, NULL, NULL, -1, NULL, &rep, err, errcap);
    free(params);
    aw_reply_free(&rep);
    return rc;
}

void pic_acp_prompt_result_free(pic_acp_prompt_result *r) {
    if (!r) {
        return;
    }
    free(r->text);
    memset(r, 0, sizeof *r);
}

static char *aw_build_prompt_params(sqlite3 *db, const char *session_id, const char *prompt_text,
                                    const pic_acp_image *images, size_t nimages, char *err, size_t errcap) {
    sqlite3_str *arr = NULL;
    char *blocks = NULL, *params = NULL;
    int any = 0;
    arr = sqlite3_str_new(NULL);
    if (!arr) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return NULL;
    }
    sqlite3_str_appendall(arr, "[");
    if ((prompt_text && *prompt_text) || nimages == 0) {
        char *tb = aw_text(db, "SELECT json_object('type', 'text', 'text', ?1)", prompt_text ? prompt_text : "", NULL);
        if (!tb) {
            sqlite3_free(sqlite3_str_finish(arr));
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            return NULL;
        }
        sqlite3_str_appendall(arr, tb);
        free(tb);
        any = 1;
    }
    for (size_t i = 0; i < nimages; i++) {
        char *ib;
        if (!images[i].mime || !*images[i].mime || !images[i].data_b64 || !*images[i].data_b64) {
            sqlite3_free(sqlite3_str_finish(arr));
            if (err && errcap) {
                (void)snprintf(err, errcap, "image block requires mime and base64 data");
            }
            return NULL;
        }
        ib = aw_text(db, "SELECT json_object('type', 'image', 'data', ?1, 'mimeType', ?2)", images[i].data_b64,
                     images[i].mime);
        if (!ib) {
            sqlite3_free(sqlite3_str_finish(arr));
            if (err && errcap) {
                (void)snprintf(err, errcap, "out of memory");
            }
            return NULL;
        }
        if (any) {
            sqlite3_str_appendall(arr, ",");
        }
        sqlite3_str_appendall(arr, ib);
        free(ib);
        any = 1;
    }
    sqlite3_str_appendall(arr, "]");
    blocks = sqlite3_str_finish(arr);
    if (!blocks) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return NULL;
    }
    params = aw_text(db, "SELECT json_object('sessionId', ?1, 'prompt', json(?2))", session_id, blocks);
    sqlite3_free(blocks);
    if (!params && err && errcap) {
        (void)snprintf(err, errcap, "out of memory");
    }
    return params;
}

int pic_acp_prompt_ex(pic_acp_conn *c, const char *session_id, const char *prompt_text, const pic_acp_image *images,
                      size_t nimages, const pic_acp_callbacks *cb, int stop_fd, pic_acp_prompt_result *out_result,
                      char *err, size_t errcap) {
    char *params, *res_obj = NULL, *stop_reason = NULL;
    aw_reply rep;
    pic_acp_prompt_result local;
    pic_acp_prompt_result *out = out_result ? out_result : &local;
    long long req_id;
    int rc, stopped = 0;
    memset(out, 0, sizeof *out);
    if (err && errcap) {
        err[0] = '\0';
    }
    if (!c || !session_id || !*session_id || (!prompt_text && nimages == 0)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "session/prompt requires connection, sessionId, and prompt");
        }
        return -1;
    }
    params = aw_build_prompt_params(c->db, session_id, prompt_text ? prompt_text : "", images, nimages, err, errcap);
    if (!params) {
        return -1;
    }
    req_id = c->next_id;
    rc = aw_send(c, "session/prompt", params, 0, cb, out, stop_fd, &stopped, &rep, err, errcap);
    free(params);
    if (rc != 0) {
        aw_reply_free(&rep);
        if (stopped) {
            char cerr[160] = "";
            (void)pic_acp_cancel(c, session_id, cerr, sizeof cerr);
            if (c->pipe) {
                /* Drain briefly for the agent's cancelled response so the pipe stays aligned. */
                char *line;
                int drain_stop = 0;
                for (int tries = 0; tries < 8; tries++) {
                    line = aw_pipes->recv(c->pipe, 150, -1, &drain_stop, cerr, sizeof cerr);
                    if (!line) {
                        break;
                    }
                    char *ans = aw_answer_to(c->db, line, req_id);
                    free(line);
                    if (ans) {
                        free(ans);
                        break;
                    }
                }
            }
            out->cancelled = 1;
            (void)snprintf(out->stop_reason, sizeof out->stop_reason, "cancelled");
            if (err && errcap) {
                err[0] = '\0';
            }
            if (!out_result) {
                pic_acp_prompt_result_free(&local);
            }
            return 0;
        }
        if (!out_result) {
            pic_acp_prompt_result_free(&local);
        }
        return -1;
    }
    if (!rep.msg || aw_has_error(c->db, rep.msg)) {
        if (rep.msg && aw_has_error(c->db, rep.msg)) {
            out->recoverable = 1;
            /* Claude Code ACP attaches error.data.rateLimit on rate-limit rejections before any usage_update. */
            char *err_rl = aw_text(
                c->db,
                "SELECT json_extract(?1, '$.error.data.rateLimit') WHERE json_type(?1, '$.error.data.rateLimit') = 'object'",
                rep.msg, NULL);
            if (err_rl) {
                aw_quota_win arr[AW_QUOTA_MAX_WINDOWS];
                int n = 0;
                char qjson[PIC_ACP_QUOTA_CAP];
                if (aw_quota_from_rl_obj(c->db, err_rl, aw_now_ms(), arr, &n) > 0 &&
                    aw_quota_encode(c->db, arr, n, qjson, sizeof qjson) > 0) {
                    aw_apply_quota_json(c->db, qjson, cb, out);
                }
                free(err_rl);
            }
        }
        aw_say_refusal(c, &rep, err, errcap);
        aw_reply_free(&rep);
        if (!out_result) {
            pic_acp_prompt_result_free(&local);
        }
        return -1;
    }
    res_obj = aw_text(c->db, "SELECT json_extract(?1, '$.result')", rep.msg, NULL);
    if (res_obj) {
        aw_extract_usage(c->db, res_obj, out);
        stop_reason = aw_text(c->db, "SELECT coalesce(json_extract(?1, '$.stopReason'), '')", res_obj, NULL);
        if (stop_reason) {
            pic_acp_sanitize(stop_reason, out->stop_reason, sizeof out->stop_reason, sizeof out->stop_reason - 1);
            if (strcmp(out->stop_reason, "cancelled") == 0) {
                out->cancelled = 1;
            }
            free(stop_reason);
        }
        free(res_obj);
    }
    aw_reply_free(&rep);
    if (!out_result) {
        pic_acp_prompt_result_free(&local);
    }
    return 0;
}

int pic_acp_prompt(pic_acp_conn *c, const char *session_id, const char *prompt_text, const pic_acp_callbacks *cb,
                   int stop_fd, pic_acp_prompt_result *out_result, char *err, size_t errcap) {
    return pic_acp_prompt_ex(c, session_id, prompt_text, NULL, 0, cb, stop_fd, out_result, err, errcap);
}

void pic_acp_close(pic_acp_conn *c) {
    if (!c) {
        return;
    }
    if (c->net && c->url && c->http_session[0]) {
        const char *headers[4];
        char sess[300], err[160];
        pic_http_resp r;
        size_t nh = 0;
        (void)snprintf(sess, sizeof sess, "Acp-Session-Id: %s", c->http_session);
        headers[nh++] = sess;
        headers[nh++] = "User-Agent: pic";
        if (c->auth_header && c->auth_header[0]) {
            headers[nh++] = c->auth_header;
        }
        pic_http_resp_init(&r, NULL, NULL);
        (void)pic_http_request(c->net, "DELETE", c->url, headers, nh, NULL, 0, &r, 2, 2, err, sizeof err);
    }
    if (c->pipe && aw_pipes && aw_pipes->stop) {
        aw_pipes->stop(c->pipe);
    }
    pic_net_free(c->net);
    sqlite3_close(c->db);
    if (c->auth_header) {
        aw_wipe(c->auth_header, strlen(c->auth_header));
        free(c->auth_header);
    }
    free(c->url);
    free(c->ca_file);
    free(c->capabilities);
    free(c);
}
