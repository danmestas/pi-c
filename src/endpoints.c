/* Saved model endpoints: their rows in ~/.pic/pic.sqlite and the checks on a name and a URL
 * (endpoints.h). Fetching their lists is endpoints_fetch.c's. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cred.h"
#include "endpoints.h"
#include "models.h"
#include "platform.h"
#include "userdb.h"

static long long ep_now_ms(void) { return (long long)(pic_platform_get()->wall_ns() / 1000000); }

/* Ensures picu_endpoint has COL; runs ALTER_SQL if absent. */
static int ep_ensure_col(sqlite3 *db, const char *col, const char *alter_sql, char *err, size_t errcap) {
    sqlite3_stmt *q = NULL;
    int have = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM pragma_table_info('picu_endpoint') WHERE name = ?1", -1, &q, NULL) != SQLITE_OK) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot inspect picu_endpoint in ~/.pic/pic.sqlite: %s", sqlite3_errmsg(db));
        }
        return -1;
    }
    sqlite3_bind_text(q, 1, col, -1, SQLITE_STATIC);
    have = sqlite3_step(q) == SQLITE_ROW;
    sqlite3_finalize(q);
    /* two openers may both get here: the loser's "duplicate column" is no failure */
    if (!have && sqlite3_exec(db, alter_sql, NULL, NULL, NULL) != SQLITE_OK && sqlite3_errcode(db) != SQLITE_ERROR) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot upgrade picu_endpoint in ~/.pic/pic.sqlite: %s", sqlite3_errmsg(db));
        }
        return -1;
    }
    return 0;
}

/* Opens the user database and ensures picu_endpoint has its api, ca_file and status columns
 * (older pic.sqlite lacked them; kept here rather than userdb.c so core stays free of vendor names). */
static sqlite3 *ep_db(char *err, size_t errcap) {
    sqlite3 *db = pic_userdb(err, errcap);
    if (!db) {
        return NULL;
    }
    if (ep_ensure_col(db, "api", "ALTER TABLE picu_endpoint ADD COLUMN api TEXT NOT NULL DEFAULT 'openai-completions'", err,
                      errcap) != 0 ||
        ep_ensure_col(db, "ca_file", "ALTER TABLE picu_endpoint ADD COLUMN ca_file TEXT", err, errcap) != 0 ||
        ep_ensure_col(db, "status_json", "ALTER TABLE picu_endpoint ADD COLUMN status_json TEXT", err, errcap) != 0 ||
        ep_ensure_col(db, "status_ms", "ALTER TABLE picu_endpoint ADD COLUMN status_ms INTEGER", err, errcap) != 0 ||
        ep_ensure_col(db, "mgmt_kind", "ALTER TABLE picu_endpoint ADD COLUMN mgmt_kind TEXT", err, errcap) != 0) {
        return NULL;
    }
    return db;
}

typedef struct {
    const char *name;
    int taken;
} ep_taken;

static int ep_provider_is(void *ctx, const char *provider) {
    ep_taken *t = ctx;
    t->taken |= strcmp(provider, t->name) == 0;
    return t->taken;
}

int pic_endpoint_name_check(const char *name, char *err, size_t errcap) {
    size_t n = strlen(name);
    ep_taken t = {name, 0};
    if (n == 0 || n > 32 || !(islower((unsigned char)name[0]) || isdigit((unsigned char)name[0]))) {
        (void)snprintf(err, errcap, "an endpoint's name is 1-32 of a-z, 0-9, '-', '_' and '.', starting with a letter or digit");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(islower(c) || isdigit(c) || c == '-' || c == '_' || c == '.')) {
            (void)snprintf(err, errcap, "an endpoint's name is 1-32 of a-z, 0-9, '-', '_' and '.', starting with a letter or digit");
            return -1;
        }
    }
    (void)pic_providers_each(ep_provider_is, &t);
    if (t.taken) {
        (void)snprintf(err, errcap, "%s is a provider pic already has; give the endpoint another name", name);
        return -1;
    }
    return 0;
}

int pic_endpoint_url_check(const char *url, char *out, size_t cap, char *err, size_t errcap) {
    const char *host, *end;
    size_t n = strlen(url), hn;
    int tls;
    while (n > 0 && url[n - 1] == '/') {
        n--;
    }
    tls = strncmp(url, "https://", 8) == 0;
    if (!tls && strncmp(url, "http://", 7) != 0) {
        (void)snprintf(err, errcap, "the URL starts with https:// (or http:// to this machine)");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)url[i] <= ' ' || url[i] == 0x7f) {
            (void)snprintf(err, errcap, "the URL has a space or a control character in it");
            return -1;
        }
        if (url[i] == '?' || url[i] == '#') {
            (void)snprintf(err, errcap, "the URL is the API's base, without a query: http://127.0.0.1:8317/v1, say");
            return -1;
        }
    }
    host = url + (tls ? 8 : 7);
    end = host + strcspn(host, "/?#");
    if (end > url + n) {
        end = url + n;
    }
    if (end < host) { /* "https://" with its slashes trimmed: no host, not a negative length */
        end = host;
    }
    if (memchr(host, '@', (size_t)(end - host))) {
        (void)snprintf(err, errcap, "the URL names a user: give the key with --key instead");
        return -1;
    }
    hn = (size_t)(end - host);
    if (hn == 0 || host[0] == ':') {
        (void)snprintf(err, errcap, "the URL has no host");
        return -1;
    }
    if (!tls) {
        size_t h = host[0] == '[' ? strcspn(host, "]") + 1 : strcspn(host, ":/?#");
        if (!((h == 9 && strncmp(host, "127.0.0.1", 9) == 0) || (h == 9 && strncmp(host, "localhost", 9) == 0) ||
              (h == 5 && strncmp(host, "[::1]", 5) == 0))) {
            (void)snprintf(err, errcap, "plain http:// only to this machine (127.0.0.1, localhost); use https://");
            return -1;
        }
    }
    if (n >= cap || n >= PIC_ENDPOINT_URL_CAP) {
        (void)snprintf(err, errcap, "the URL is longer than %d bytes", PIC_ENDPOINT_URL_CAP - 1);
        return -1;
    }
    (void)snprintf(out, cap, "%.*s", (int)n, url);
    return 0;
}

int pic_endpoint_is_loopback(const char *url) {
    const char *host, *end, *after;
    size_t h;
    if (!url) {
        return 0;
    }
    if (strncmp(url, "https://", 8) == 0) {
        host = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        host = url + 7;
    } else {
        return 0;
    }
    end = host + strcspn(host, "/?#");
    if (end == host || *end == '?' || *end == '#' || memchr(host, '@', (size_t)(end - host))) {
        return 0;
    }
    if (host[0] == '[') {
        const char *rb = memchr(host, ']', (size_t)(end - host));
        if (!rb) {
            return 0;
        }
        h = (size_t)(rb - host + 1);
        if (h != 5 || strncmp(host, "[::1]", 5) != 0) {
            return 0;
        }
        after = host + h;
    } else {
        const char *colon = memchr(host, ':', (size_t)(end - host));
        h = colon ? (size_t)(colon - host) : (size_t)(end - host);
        if (!((h == 9 && strncmp(host, "127.0.0.1", 9) == 0) ||
              (h == 9 && strncasecmp(host, "localhost", 9) == 0))) {
            return 0;
        }
        after = host + h;
    }
    if (after == end) {
        return 1;
    }
    if (*after != ':') {
        return 0;
    }
    after++;
    if (after == end || (size_t)(end - after) > 5) {
        return 0;
    }
    {
        unsigned long port = 0;
        for (const char *p = after; p < end; p++) {
            if (!isdigit((unsigned char)*p)) {
                return 0;
            }
            port = port * 10 + (unsigned long)(*p - '0');
        }
        return port >= 1 && port <= 65535;
    }
}

void pic_endpoint_sanitize(const char *src, char *out, size_t cap, size_t max_bytes) {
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
        if ((p[0] == 0x1b && p[1] == '[') || (p[0] == 0xc2 && p[1] == 0x9b)) { /* 7-bit or UTF-8 C1 CSI */
            p += 2;
            while (*p >= 0x20 && *p <= 0x3f) {
                p++;
            }
            if (*p >= 0x40 && *p <= 0x7e) {
                p++;
            }
            continue;
        }
        if ((p[0] == 0x1b && p[1] == ']') || (p[0] == 0xc2 && p[1] == 0x9d)) { /* 7-bit or UTF-8 C1 OSC */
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
        if (p[0] == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) { /* other UTF-8 C1 controls */
            p += 2;
            continue;
        }
        if (p[0] < 0x20 || p[0] == 0x7f) {
            p++;
            continue;
        }
        if (p[0] >= 0x80) {
            size_t clen = (p[0] >= 0xc2 && p[0] <= 0xdf && (p[1] & 0xc0) == 0x80) ? 2
                          : (p[0] >= 0xe0 && p[0] <= 0xef && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) ? 3
                          : (p[0] >= 0xf0 && p[0] <= 0xf4 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 &&
                             (p[3] & 0xc0) == 0x80) ? 4 : 0;
            if (clen == 0) {
                p++;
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

const char *pic_endpoint_api_check(const char *api, char *err, size_t errcap) {
    if (!api) {
        return PIC_ENDPOINT_API_DEFAULT;
    }
    if (strcmp(api, "openai-completions") == 0) {
        return "openai-completions";
    }
    if (strcmp(api, "anthropic-messages") == 0) {
        return "anthropic-messages";
    }
    if (strcmp(api, "openai-responses") == 0) {
        return "openai-responses";
    }
    if (err && errcap) {
        (void)snprintf(err, errcap,
                       "unknown endpoint API '%s' (use openai-completions, anthropic-messages or openai-responses)", api);
    }
    return NULL;
}

int pic_endpoint_mgmt_cred_name(const char *name, char *out, size_t cap) {
    int n;
    if (!name || !*name || !out || !cap) {
        return -1;
    }
    n = snprintf(out, cap, "%s%s", PIC_ENDPOINT_MGMT_PREFIX, name);
    if (n < 0 || (size_t)n >= cap || (size_t)n >= PIC_CRED_PROVIDER_CAP) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

int pic_endpoint_mgmt_stored(const char *name) {
    char cred[PIC_CRED_PROVIDER_CAP];
    return pic_endpoint_mgmt_cred_name(name, cred, sizeof cred) == 0 && pic_cred_stored(cred);
}

int pic_endpoint_mgmt_clear(const char *name) {
    char cred[PIC_CRED_PROVIDER_CAP];
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = 0;
    if (pic_endpoint_mgmt_cred_name(name, cred, sizeof cred) == 0 && pic_cred_logout(cred) < 0) {
        rc = -1;
    }
    if (db && sqlite3_prepare_v2(db,
                                 "UPDATE picu_endpoint SET mgmt_kind = NULL, status_json = NULL, status_ms = NULL"
                                 " WHERE name = ?1 AND mgmt_kind = 'cliproxy'",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) != SQLITE_DONE) {
            rc = -1;
        }
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_endpoint_save(const char *name, const char *url, const char *api, char *err, size_t errcap) {
    char norm[PIC_ENDPOINT_URL_CAP], old_url[PIC_ENDPOINT_URL_CAP] = "";
    const char *capi;
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    int rc = -1, url_changed = 0;
    if (pic_endpoint_name_check(name, err, errcap) != 0 || pic_endpoint_url_check(url, norm, sizeof norm, err, errcap) != 0 ||
        !(capi = pic_endpoint_api_check(api, err, errcap))) {
        return -1;
    }
    if (!(db = ep_db(err, errcap))) {
        return -1;
    }
    if (pic_endpoint_url(name, old_url, sizeof old_url) && strcmp(old_url, norm) != 0) {
        url_changed = 1;
    }
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO picu_endpoint(name, url, api, models, added_ms) VALUES(?1, ?2, ?3, '[]', ?4)"
                           " ON CONFLICT(name) DO UPDATE SET url = excluded.url, api = excluded.api,"
                           " ca_file = iif(url = excluded.url, ca_file, NULL),"
                           " models = iif(url = excluded.url AND api = excluded.api, models, '[]'),"
                           " fetched_ms = iif(url = excluded.url AND api = excluded.api, fetched_ms, NULL),"
                           " error = iif(url = excluded.url AND api = excluded.api, error, NULL),"
                           " status_json = iif(url = excluded.url, status_json, NULL),"
                           " status_ms = iif(url = excluded.url, status_ms, NULL),"
                           " mgmt_kind = iif(url = excluded.url, mgmt_kind, NULL)",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, norm, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, capi, -1, SQLITE_STATIC);
        sqlite3_bind_int64(q, 4, ep_now_ms());
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    if (rc != 0) {
        (void)snprintf(err, errcap, "cannot save the endpoint in ~/.pic/pic.sqlite: %s", sqlite3_errmsg(db));
    } else if (url_changed) {
        (void)pic_endpoint_mgmt_clear(name);
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_endpoint_note(const char *name, const char *models, const char *error) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (db && sqlite3_prepare_v2(db,
                                 models ? "UPDATE picu_endpoint SET models = json(?2), fetched_ms = ?3, error = NULL WHERE name = ?1"
                                        : "UPDATE picu_endpoint SET error = ?4 WHERE name = ?1",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (models) {
            sqlite3_bind_text(q, 2, models, -1, SQLITE_STATIC);
            sqlite3_bind_int64(q, 3, ep_now_ms());
        } else {
            sqlite3_bind_text(q, 4, error ? error : "the fetch failed", -1, SQLITE_STATIC);
        }
        rc = sqlite3_step(q) == SQLITE_DONE && sqlite3_changes(db) == 1 ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_endpoint_basic_user(const char *name, char *user, size_t cap) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (db && sqlite3_prepare_v2(db, "SELECT basic_user FROM picu_endpoint WHERE name = ?1 AND basic_user IS NOT NULL", -1, &q,
                                 NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            if (user && cap) {
                (void)snprintf(user, cap, "%s", (const char *)sqlite3_column_text(q, 0));
            }
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

int pic_endpoint_basic_check(const char *user, const char *password, char *err, size_t errcap) {
    if (!*user || strchr(user, ':')) {
        (void)snprintf(
            err, errcap,
            "HTTP Basic user must be non-empty and cannot contain ':' (pipe 'user\\npassword\\n' on stdin when not on a terminal)");
        return -1;
    }
    if (!*password) {
        (void)snprintf(err, errcap, "the password is empty");
        return -1;
    }
    for (const char *p = user; *p; p++) {
        if ((unsigned char)*p < ' ' || *p == 0x7f) {
            (void)snprintf(err, errcap, "the user has a control character in it");
            return -1;
        }
    }
    for (const char *p = password; *p; p++) {
        if ((unsigned char)*p < ' ' || *p == 0x7f) {
            (void)snprintf(err, errcap, "the password has a control character in it");
            return -1;
        }
    }
    if (strlen(user) + 1 + strlen(password) >= PIC_CRED_KEY_CAP) {
        (void)snprintf(err, errcap, "the user and password are longer than %d bytes together", PIC_CRED_KEY_CAP - 1);
        return -1;
    }
    return 0;
}

int pic_endpoint_basic_set(const char *name, const char *user) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (db && sqlite3_prepare_v2(db, "UPDATE picu_endpoint SET basic_user = ?2 WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (user) {
            sqlite3_bind_text(q, 2, user, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 2);
        }
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_endpoint_remove(const char *name) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    char mgmt[PIC_CRED_PROVIDER_CAP];
    int rc = -1;
    if (db && sqlite3_prepare_v2(db, "DELETE FROM picu_endpoint WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        rc = sqlite3_step(q) == SQLITE_DONE ? sqlite3_changes(db) > 0 : -1;
    }
    sqlite3_finalize(q);
    if (rc == 1) {
        if (pic_cred_logout(name) < 0) {
            rc = -1;
        }
        if (pic_endpoint_mgmt_cred_name(name, mgmt, sizeof mgmt) == 0 && pic_cred_logout(mgmt) < 0) {
            rc = -1;
        }
    }
    return rc;
}

int pic_endpoints_each(int (*fn)(void *ctx, const pic_endpoint *e), void *ctx) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    if (!db || sqlite3_prepare_v2(db,
                                  "SELECT name, url, coalesce(api, 'openai-completions'), ca_file, models, error,"
                                  " json_array_length(models), added_ms, coalesce(fetched_ms, 0),"
                                  " mgmt_kind, status_json, coalesce(status_ms, 0)"
                                  " FROM picu_endpoint ORDER BY name",
                                  -1, &q, NULL) != SQLITE_OK) {
        sqlite3_finalize(q);
        return -1;
    }
    while (sqlite3_step(q) == SQLITE_ROW) {
        pic_endpoint e;
        e.name = (const char *)sqlite3_column_text(q, 0);
        e.url = (const char *)sqlite3_column_text(q, 1);
        e.api = (const char *)sqlite3_column_text(q, 2);
        e.ca_file = (const char *)sqlite3_column_text(q, 3);
        e.models = (const char *)sqlite3_column_text(q, 4);
        e.error = (const char *)sqlite3_column_text(q, 5);
        e.count = sqlite3_column_int(q, 6);
        e.added_ms = sqlite3_column_int64(q, 7);
        e.fetched_ms = sqlite3_column_int64(q, 8);
        e.mgmt_kind = (const char *)sqlite3_column_text(q, 9);
        e.status_json = (const char *)sqlite3_column_text(q, 10);
        e.status_ms = sqlite3_column_int64(q, 11);
        if (fn(ctx, &e)) {
            break;
        }
    }
    sqlite3_finalize(q);
    return 0;
}

int pic_endpoint_status_note(const char *name, const char *mgmt_kind, const char *status_json) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (db && sqlite3_prepare_v2(db,
                                 "UPDATE picu_endpoint SET mgmt_kind = ?2,"
                                 " status_json = CASE WHEN ?3 IS NOT NULL THEN json(?3) ELSE NULL END,"
                                 " status_ms = ?4 WHERE name = ?1",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (mgmt_kind && *mgmt_kind) {
            sqlite3_bind_text(q, 2, mgmt_kind, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 2);
        }
        if (status_json && *status_json) {
            sqlite3_bind_text(q, 3, status_json, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 3);
        }
        sqlite3_bind_int64(q, 4, ep_now_ms());
        rc = sqlite3_step(q) == SQLITE_DONE && sqlite3_changes(db) == 1 ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_endpoint_status_get(const char *name, char *mgmt_kind, size_t kcap, char **status_json, long long *status_ms) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (mgmt_kind && kcap) {
        mgmt_kind[0] = '\0';
    }
    if (status_json) {
        *status_json = NULL;
    }
    if (status_ms) {
        *status_ms = 0;
    }
    if (db && sqlite3_prepare_v2(db,
                                 "SELECT coalesce(mgmt_kind, ''), status_json, coalesce(status_ms, 0)"
                                 " FROM picu_endpoint WHERE name = ?1",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *mk = (const char *)sqlite3_column_text(q, 0);
            const char *sj = (const char *)sqlite3_column_text(q, 1);
            if (mgmt_kind && kcap) {
                (void)snprintf(mgmt_kind, kcap, "%s", mk ? mk : "");
            }
            if (status_json && sj) {
                *status_json = strdup(sj);
            }
            if (status_ms) {
                *status_ms = sqlite3_column_int64(q, 2);
            }
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

int pic_endpoint_ca(const char *name, char *out, size_t cap) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (db && sqlite3_prepare_v2(db, "SELECT ca_file FROM picu_endpoint WHERE name = ?1 AND ca_file IS NOT NULL AND ca_file != ''",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            if (out && cap) {
                (void)snprintf(out, cap, "%s", (const char *)sqlite3_column_text(q, 0));
            }
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

int pic_endpoint_ca_set(const char *name, const char *ca_file) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (db && sqlite3_prepare_v2(db, "UPDATE picu_endpoint SET ca_file = ?2 WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (ca_file && *ca_file) {
            sqlite3_bind_text(q, 2, ca_file, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 2);
        }
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_endpoint_url(const char *name, char *out, size_t cap) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (db && sqlite3_prepare_v2(db, "SELECT url FROM picu_endpoint WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            (void)snprintf(out, cap, "%s", (const char *)sqlite3_column_text(q, 0));
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

int pic_endpoint_api(const char *name, char *out, size_t cap) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (db && sqlite3_prepare_v2(db, "SELECT coalesce(api, 'openai-completions') FROM picu_endpoint WHERE name = ?1", -1, &q,
                                 NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            if (out && cap) {
                (void)snprintf(out, cap, "%s", (const char *)sqlite3_column_text(q, 0));
            }
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

/* Recognized wire APIs for per-model routing on a saved endpoint. */
static int ep_wire_known(const char *s) {
    return s && (strcmp(s, "anthropic-messages") == 0 || strcmp(s, "openai-responses") == 0 ||
                 strcmp(s, "openai-completions") == 0 || strcmp(s, "google-generative-ai") == 0);
}

/* Chooses a model's wire API given the endpoint's default DEF_API and optional APIS_JSON array. */
static void ep_pick_wire(sqlite3 *db, const char *def_api, const char *apis_json, char *out, size_t cap) {
    const char *def = def_api && *def_api ? def_api : PIC_ENDPOINT_API_DEFAULT;
    char first_known[PIC_ENDPOINT_API_CAP] = "";
    int has_def = 0;
    sqlite3_stmt *q = NULL;
    if (!out || !cap) {
        return;
    }
    (void)snprintf(out, cap, "%s", def);
    if (!db || !apis_json || !*apis_json) {
        return;
    }
    if (sqlite3_prepare_v2(db, "SELECT value FROM json_each(?1) WHERE json_valid(?1) AND json_type(?1) = 'array' AND type = 'text' ORDER BY key",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, apis_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *a = (const char *)sqlite3_column_text(q, 0);
            if (!ep_wire_known(a)) {
                continue;
            }
            if (!first_known[0]) {
                (void)snprintf(first_known, sizeof first_known, "%s", a);
            }
            if (strcmp(a, def) == 0) {
                has_def = 1;
            }
        }
    }
    sqlite3_finalize(q);
    if (!has_def && first_known[0]) {
        (void)snprintf(out, cap, "%s", first_known);
    }
}

int pic_endpoint_model_route(const char *name, const char *model_id, char *out, size_t cap, char *owner, size_t owner_cap) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (owner && owner_cap) {
        owner[0] = '\0';
    }
    if (db && sqlite3_prepare_v2(db,
                                 "SELECT def_api, CASE json_type(model, '$.apis') WHEN 'array' THEN json_extract(model, '$.apis') END,"
                                 " CASE json_type(model, '$.owned_by') WHEN 'text' THEN json_extract(model, '$.owned_by') END"
                                 " FROM (SELECT coalesce(e.api, 'openai-completions') AS def_api,"
                                 "  (SELECT m.value FROM json_each(e.models) m"
                                 "   WHERE json_valid(e.models) AND json_extract(m.value, '$.id') = ?2 LIMIT 1) AS model"
                                 "  FROM picu_endpoint e WHERE e.name = ?1)",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, model_id ? model_id : "", -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *def_api = (const char *)sqlite3_column_text(q, 0);
            const char *apis_json = (const char *)sqlite3_column_text(q, 1);
            if (out && cap) {
                ep_pick_wire(db, def_api, apis_json, out, cap);
            }
            if (owner && owner_cap) {
                const char *advertised = (const char *)sqlite3_column_text(q, 2);
                if (advertised && strlen(advertised) == (size_t)sqlite3_column_bytes(q, 2) && strlen(advertised) < owner_cap) {
                    (void)snprintf(owner, owner_cap, "%s", advertised);
                }
            }
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

int pic_endpoint_models_each(int (*fn)(void *ctx, const char *provider, const char *json), void *ctx) {
    sqlite3 *db = ep_db(NULL, 0);
    sqlite3_stmt *q = NULL, *fmt = NULL;
    if (!db || sqlite3_prepare_v2(db,
                                  "SELECT e.name, coalesce(e.api, 'openai-completions'),"
                                  " json_object('id', json_extract(m.value, '$.id'), 'endpoint', e.name,"
                                  "  'ownedBy', json_extract(m.value, '$.owned_by')),"
                                  " CASE json_type(m.value, '$.apis') WHEN 'array' THEN json_extract(m.value, '$.apis') END"
                                  " FROM picu_endpoint e, json_each(e.models) m"
                                  " WHERE json_valid(e.models) AND json_type(m.value, '$.id') = 'text'"
                                  " ORDER BY e.name, m.key",
                                  -1, &q, NULL) != SQLITE_OK) {
        sqlite3_finalize(q);
        return -1;
    }
    (void)sqlite3_prepare_v2(db, "SELECT json_set(?1, '$.wire', ?2)", -1, &fmt, NULL);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *ename = (const char *)sqlite3_column_text(q, 0);
        const char *def_api = (const char *)sqlite3_column_text(q, 1);
        const char *obj = (const char *)sqlite3_column_text(q, 2);
        const char *apis = (const char *)sqlite3_column_text(q, 3);
        char wire[PIC_ENDPOINT_API_CAP] = "";
        int stop = 0;
        if (apis && *apis && fmt) {
            ep_pick_wire(db, def_api, apis, wire, sizeof wire);
        }
        if (wire[0] && def_api && strcmp(wire, def_api) != 0 && fmt) {
            sqlite3_reset(fmt);
            sqlite3_bind_text(fmt, 1, obj, -1, SQLITE_STATIC);
            sqlite3_bind_text(fmt, 2, wire, -1, SQLITE_STATIC);
            if (sqlite3_step(fmt) == SQLITE_ROW && sqlite3_column_text(fmt, 0)) {
                stop = fn(ctx, ename, (const char *)sqlite3_column_text(fmt, 0));
            } else {
                stop = fn(ctx, ename, obj);
            }
        } else {
            stop = fn(ctx, ename, obj);
        }
        if (stop) {
            break;
        }
    }
    sqlite3_finalize(fmt);
    sqlite3_finalize(q);
    return 0;
}
