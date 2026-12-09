/* Generic ACP harness registry (acp.h): picu_harness rows in ~/.pic/pic.sqlite, sealed credentials
 * under internal provider "_acp_<name>", live connection opener, test probe, and RPC commands. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "acp.h"
#include "cred.h"
#include "endpoints.h"
#include "platform.h"
#include "provider_http.h"
#include "sqlite3.h"
#include "userdb.h"

static char ah_self_exe[PATH_MAX];

void pic_acp_set_self_exe(const char *path) {
    if (path && *path) {
        (void)snprintf(ah_self_exe, sizeof ah_self_exe, "%s", path);
    } else {
        ah_self_exe[0] = '\0';
    }
}

static long long ah_now_ms(void) { return (long long)(pic_platform_get()->wall_ns() / 1000000); }

static sqlite3 *ah_db(char *err, size_t errcap) {
    sqlite3 *db = pic_userdb(err, errcap);
    if (!db) {
        return NULL;
    }
    if (sqlite3_exec(db,
                     "CREATE TABLE IF NOT EXISTS picu_harness("
                     " name TEXT PRIMARY KEY,"
                     " kind TEXT NOT NULL CHECK(kind IN ('stdio', 'http')),"
                     " command_json TEXT,"
                     " url TEXT,"
                     " ca_file TEXT,"
                     " basic_user TEXT,"
                     " added_ms INTEGER NOT NULL,"
                     " agent_name TEXT,"
                     " agent_version TEXT,"
                     " capabilities TEXT,"
                     " checked_ms INTEGER,"
                     " error TEXT,"
                     " quota_json TEXT)",
                     NULL, NULL, NULL) != SQLITE_OK) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot prepare picu_harness in ~/.pic/pic.sqlite: %s", sqlite3_errmsg(db));
        }
        return NULL;
    }
    {
        sqlite3_stmt *q = NULL;
        int has_quota = 0;
        if (sqlite3_prepare_v2(db, "PRAGMA table_info(picu_harness)", -1, &q, NULL) == SQLITE_OK) {
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *col = (const char *)sqlite3_column_text(q, 1);
                if (col && strcmp(col, "quota_json") == 0) {
                    has_quota = 1;
                    break;
                }
            }
        }
        sqlite3_finalize(q);
        if (!has_quota) {
            (void)sqlite3_exec(db, "ALTER TABLE picu_harness ADD COLUMN quota_json TEXT", NULL, NULL, NULL);
        }
    }
    return db;
}

int pic_acp_name_check(const char *name, char *err, size_t errcap) {
    size_t n;
    if (!name) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "a harness name is 1-32 of a-z, 0-9, '-', '_' and '.', starting with a letter or digit");
        }
        return -1;
    }
    n = strlen(name);
    if (n == 0 || n >= PIC_ACP_NAME_CAP || !(islower((unsigned char)name[0]) || isdigit((unsigned char)name[0]))) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "a harness name is 1-32 of a-z, 0-9, '-', '_' and '.', starting with a letter or digit");
        }
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(islower(c) || isdigit(c) || c == '-' || c == '_' || c == '.')) {
            if (err && errcap) {
                (void)snprintf(err, errcap,
                               "a harness name is 1-32 of a-z, 0-9, '-', '_' and '.', starting with a letter or digit");
            }
            return -1;
        }
    }
    return 0;
}

int pic_acp_cred_name(const char *name, char *out, size_t cap) {
    int n;
    if (!name || !*name || !out || !cap) {
        return -1;
    }
    n = snprintf(out, cap, "%s%s", PIC_ACP_CRED_PREFIX, name);
    if (n < 0 || (size_t)n >= cap || (size_t)n >= PIC_CRED_PROVIDER_CAP) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

static int ah_has_key(const char *name) {
    char cred[PIC_CRED_PROVIDER_CAP];
    return pic_acp_cred_name(name, cred, sizeof cred) == 0 && pic_cred_stored(cred);
}

int pic_acp_harnesses_each(int (*fn)(void *ctx, const pic_acp_harness *h), void *ctx) {
    sqlite3 *db = ah_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    if (!db || sqlite3_prepare_v2(db,
                                  "SELECT name, kind, command_json, url, ca_file, basic_user, added_ms,"
                                  " agent_name, agent_version, capabilities, coalesce(checked_ms, 0), error,"
                                  " quota_json"
                                  " FROM picu_harness ORDER BY name",
                                  -1, &q, NULL) != SQLITE_OK) {
        sqlite3_finalize(q);
        return -1;
    }
    while (sqlite3_step(q) == SQLITE_ROW) {
        pic_acp_harness h;
        h.name = (const char *)sqlite3_column_text(q, 0);
        h.kind = (const char *)sqlite3_column_text(q, 1);
        h.command_json = (const char *)sqlite3_column_text(q, 2);
        h.url = (const char *)sqlite3_column_text(q, 3);
        h.ca_file = (const char *)sqlite3_column_text(q, 4);
        h.basic_user = (const char *)sqlite3_column_text(q, 5);
        h.added_ms = sqlite3_column_int64(q, 6);
        h.agent_name = (const char *)sqlite3_column_text(q, 7);
        h.agent_version = (const char *)sqlite3_column_text(q, 8);
        h.capabilities = (const char *)sqlite3_column_text(q, 9);
        h.checked_ms = sqlite3_column_int64(q, 10);
        h.error = (const char *)sqlite3_column_text(q, 11);
        h.quota_json = (const char *)sqlite3_column_text(q, 12);
        h.has_key = ah_has_key(h.name);
        if (fn(ctx, &h)) {
            break;
        }
    }
    sqlite3_finalize(q);
    return 0;
}

int pic_acp_harness_add_stdio(const char *name, const char *const *argv, size_t argc, char *err, size_t errcap) {
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    sqlite3_str *s;
    char *cmd_json = NULL, cred[PIC_CRED_PROVIDER_CAP];
    int rc = -1;
    if (pic_acp_name_check(name, err, errcap) != 0) {
        return -1;
    }
    if (!argv || argc == 0 || !argv[0] || !argv[0][0]) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "stdio harness requires a command");
        }
        return -1;
    }
    for (size_t i = 0; i < argc; i++) {
        if (!argv[i]) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "invalid command argument");
            }
            return -1;
        }
        for (const char *p = argv[i]; *p; p++) {
            if ((unsigned char)*p < 0x20 || *p == 0x7f) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "command argument has a control character in it");
                }
                return -1;
            }
        }
    }
    if (!(db = ah_db(err, errcap))) {
        return -1;
    }
    s = sqlite3_str_new(NULL);
    sqlite3_str_appendall(s, "[");
    for (size_t i = 0; i < argc; i++) {
        if (i) {
            sqlite3_str_appendall(s, ",");
        }
        pic_rpc_quote(s, argv[i]);
    }
    sqlite3_str_appendall(s, "]");
    cmd_json = sqlite3_str_finish(s);
    if (!cmd_json) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "out of memory");
        }
        return -1;
    }
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO picu_harness(name, kind, command_json, added_ms) VALUES(?1, 'stdio', ?2, ?3)"
                           " ON CONFLICT(name) DO UPDATE SET kind = 'stdio', command_json = excluded.command_json,"
                           " url = NULL, ca_file = NULL, basic_user = NULL,"
                           " agent_name = iif(kind = 'stdio' AND command_json = excluded.command_json, agent_name, NULL),"
                           " agent_version = iif(kind = 'stdio' AND command_json = excluded.command_json, agent_version, NULL),"
                           " capabilities = iif(kind = 'stdio' AND command_json = excluded.command_json, capabilities, NULL),"
                           " checked_ms = iif(kind = 'stdio' AND command_json = excluded.command_json, checked_ms, NULL),"
                           " error = iif(kind = 'stdio' AND command_json = excluded.command_json, error, NULL)",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, cmd_json, -1, SQLITE_STATIC);
        sqlite3_bind_int64(q, 3, ah_now_ms());
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    if (rc != 0 && err && errcap) {
        (void)snprintf(err, errcap, "cannot save the harness in ~/.pic/pic.sqlite: %s", sqlite3_errmsg(db));
    }
    sqlite3_finalize(q);
    sqlite3_free(cmd_json);
    if (rc == 0 && pic_acp_cred_name(name, cred, sizeof cred) == 0) {
        (void)pic_cred_logout(cred);
    }
    return rc;
}

int pic_acp_harness_add_http(const char *name, const char *url, const char *ca_file, const char *user, const char *key,
                             char *err, size_t errcap) {
    char norm[PIC_ENDPOINT_URL_CAP], ca_norm[PIC_ENDPOINT_CA_CAP] = "";
    char cred[PIC_CRED_PROVIDER_CAP], joined[PIC_CRED_KEY_CAP + 1];
    char prev_url[PIC_ENDPOINT_URL_CAP] = "", prev_kind[16] = "";
    int clear_ca = ca_file && (!*ca_file || strcmp(ca_file, "none") == 0);
    int url_changed = 0, existed = 0, rc = -1;
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    if (pic_acp_name_check(name, err, errcap) != 0 ||
        pic_endpoint_url_check(url ? url : "", norm, sizeof norm, err, errcap) != 0 ||
        (!clear_ca && pic_endpoint_ca_check(ca_file, ca_norm, sizeof ca_norm, err, errcap) != 0)) {
        return -1;
    }
    /* http.c requires a path ('/' after host[:port]); normalize pathless URLs consistently. */
    {
        const char *scheme = strstr(norm, "://");
        if (scheme && !strchr(scheme + 3, '/')) {
            size_t nlen = strlen(norm);
            if (nlen + 1 >= sizeof norm) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "the URL is longer than %d bytes", PIC_ENDPOINT_URL_CAP - 1);
                }
                return -1;
            }
            norm[nlen] = '/';
            norm[nlen + 1] = '\0';
        }
    }
    if (pic_acp_cred_name(name, cred, sizeof cred) != 0) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "harness name is too long");
        }
        return -1;
    }
    if (user && (!key || pic_endpoint_basic_check(user, key, err, errcap) != 0)) {
        if (!key && err && errcap) {
            (void)snprintf(err, errcap, "the password is empty");
        }
        return -1;
    }
    if (!(db = ah_db(err, errcap))) {
        return -1;
    }
    if (sqlite3_prepare_v2(db, "SELECT kind, coalesce(url, '') FROM picu_harness WHERE name = ?1", -1, &q, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            existed = 1;
            (void)snprintf(prev_kind, sizeof prev_kind, "%s", (const char *)sqlite3_column_text(q, 0));
            (void)snprintf(prev_url, sizeof prev_url, "%s", (const char *)sqlite3_column_text(q, 1));
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    url_changed = existed && (strcmp(prev_kind, "http") != 0 || strcmp(prev_url, norm) != 0);

    joined[0] = '\0';
    if (user) {
        (void)snprintf(joined, sizeof joined, "%s:%s", user, key);
        if (pic_cred_login_exact(cred, joined, err, errcap) != 0) {
            pic_cred_wipe(joined, sizeof joined);
            return -1;
        }
        pic_cred_wipe(joined, sizeof joined);
    } else if (key) {
        if (pic_cred_login(cred, key, err, errcap) != 0) {
            return -1;
        }
    } else if (url_changed) {
        (void)pic_cred_logout(cred);
    }

    if (sqlite3_prepare_v2(db,
                           "INSERT INTO picu_harness(name, kind, url, ca_file, basic_user, added_ms)"
                           " VALUES(?1, 'http', ?2, ?3, ?4, ?5)"
                           " ON CONFLICT(name) DO UPDATE SET kind = 'http', command_json = NULL, url = excluded.url,"
                           " ca_file = CASE WHEN ?6 = 1 THEN NULL WHEN ?3 IS NOT NULL THEN ?3"
                           "                WHEN kind = 'http' AND url = excluded.url THEN ca_file ELSE NULL END,"
                           " basic_user = CASE WHEN ?7 = 1 THEN ?4"
                           "                   WHEN kind = 'http' AND url = excluded.url THEN basic_user ELSE NULL END,"
                           " agent_name = iif(kind = 'http' AND url = excluded.url, agent_name, NULL),"
                           " agent_version = iif(kind = 'http' AND url = excluded.url, agent_version, NULL),"
                           " capabilities = iif(kind = 'http' AND url = excluded.url, capabilities, NULL),"
                           " checked_ms = iif(kind = 'http' AND url = excluded.url, checked_ms, NULL),"
                           " error = iif(kind = 'http' AND url = excluded.url, error, NULL)",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, norm, -1, SQLITE_STATIC);
        if (ca_norm[0]) {
            sqlite3_bind_text(q, 3, ca_norm, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 3);
        }
        if (user) {
            sqlite3_bind_text(q, 4, user, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 4);
        }
        sqlite3_bind_int64(q, 5, ah_now_ms());
        sqlite3_bind_int(q, 6, clear_ca ? 1 : 0);
        sqlite3_bind_int(q, 7, (key != NULL || user != NULL) ? 1 : 0);
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    if (rc != 0 && err && errcap) {
        (void)snprintf(err, errcap, "cannot save the harness in ~/.pic/pic.sqlite: %s", sqlite3_errmsg(db));
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_acp_harness_remove(const char *name) {
    sqlite3 *db = ah_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    char cred[PIC_CRED_PROVIDER_CAP];
    int rc = -1;
    if (!name || !*name) {
        return -1;
    }
    if (db && sqlite3_prepare_v2(db, "DELETE FROM picu_harness WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        rc = sqlite3_step(q) == SQLITE_DONE ? (sqlite3_changes(db) > 0 ? 1 : 0) : -1;
    }
    sqlite3_finalize(q);
    if (rc == 1 && pic_acp_cred_name(name, cred, sizeof cred) == 0 && pic_cred_logout(cred) < 0) {
        rc = -1;
    }
    return rc;
}

static void ah_free_argv(char **argv, size_t argc) {
    if (!argv) {
        return;
    }
    for (size_t i = 0; i < argc; i++) {
        free(argv[i]);
    }
    free(argv);
}

/* Parses a JSON array of strings into a NULL-terminated argv. Rejects any non-string element. */
static char **ah_parse_argv(sqlite3 *db, const char *json, size_t *argc_out) {
    sqlite3_stmt *q = NULL;
    char **argv = NULL;
    size_t n = 0;
    *argc_out = 0;
    if (!json || sqlite3_prepare_v2(db,
                                    "SELECT type, value FROM json_each(?1) WHERE json_valid(?1)"
                                    " AND json_type(?1) = 'array' ORDER BY key",
                                    -1, &q, NULL) != SQLITE_OK) {
        sqlite3_finalize(q);
        return NULL;
    }
    sqlite3_bind_text(q, 1, json, -1, SQLITE_STATIC);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *ty = (const char *)sqlite3_column_text(q, 0);
        const char *s = (const char *)sqlite3_column_text(q, 1);
        char **grown;
        if (!ty || strcmp(ty, "text") != 0) {
            ah_free_argv(argv, n);
            sqlite3_finalize(q);
            return NULL;
        }
        grown = realloc(argv, (n + 2) * sizeof *grown);
        if (!grown) {
            ah_free_argv(argv, n);
            sqlite3_finalize(q);
            return NULL;
        }
        argv = grown;
        if (!(argv[n] = strdup(s ? s : ""))) {
            ah_free_argv(argv, n);
            sqlite3_finalize(q);
            return NULL;
        }
        argv[++n] = NULL;
    }
    sqlite3_finalize(q);
    *argc_out = n;
    return argv;
}

pic_acp_conn *pic_acp_harness_open_env(const char *name, const char *cwd, const char *const *env, const char *db_path,
                                       int timeout_ms, char *err, size_t errcap) {
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    char kind[16] = "", url[PIC_ENDPOINT_URL_CAP] = "", ca_file[PIC_ENDPOINT_CA_CAP] = "", basic_user[128] = "";
    char *cmd_json = NULL;
    int found = 0;
    pic_acp_target t;
    pic_acp_conn *ac = NULL;
    if (err && errcap) {
        err[0] = '\0';
    }
    if (!name || !*name) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "missing harness name");
        }
        return NULL;
    }
    if (!(db = ah_db(err, errcap))) {
        return NULL;
    }
    if (sqlite3_prepare_v2(db,
                           "SELECT kind, command_json, coalesce(url, ''), coalesce(ca_file, ''), coalesce(basic_user, '')"
                           " FROM picu_harness WHERE name = ?1",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *cj = (const char *)sqlite3_column_text(q, 1);
            (void)snprintf(kind, sizeof kind, "%s", (const char *)sqlite3_column_text(q, 0));
            cmd_json = cj ? strdup(cj) : NULL;
            (void)snprintf(url, sizeof url, "%s", (const char *)sqlite3_column_text(q, 2));
            (void)snprintf(ca_file, sizeof ca_file, "%s", (const char *)sqlite3_column_text(q, 3));
            (void)snprintf(basic_user, sizeof basic_user, "%s", (const char *)sqlite3_column_text(q, 4));
            found = 1;
        }
    }
    sqlite3_finalize(q);
    if (!found) {
        free(cmd_json);
        if (strcmp(name, "pic") == 0) {
            if (!pic_acp_stdio_available()) {
                if (err && errcap) {
                    (void)snprintf(
                        err, errcap,
                        "this build cannot start local pic acp processes; register a remote pic harness via: pic harnesses add pic URL");
                }
                return NULL;
            }
            if (!ah_self_exe[0]) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "cannot resolve pic executable path for built-in pic harness");
                }
                return NULL;
            }
            {
                const char *argv_pic[8];
                size_t na = 0;
                argv_pic[na++] = ah_self_exe;
                argv_pic[na++] = "acp";
                if (cwd && cwd[0]) {
                    argv_pic[na++] = "-C";
                    argv_pic[na++] = cwd;
                }
                if (db_path && db_path[0]) {
                    argv_pic[na++] = "--db";
                    argv_pic[na++] = db_path;
                }
                argv_pic[na] = NULL;
                memset(&t, 0, sizeof t);
                t.name = "pic";
                t.argv = argv_pic;
                t.env = env;
                t.cwd = cwd;
                t.timeout_ms = timeout_ms;
                return pic_acp_open(&t, err, errcap);
            }
        }
        if (err && errcap) {
            (void)snprintf(err, errcap, "no harness is saved as %s (pic harnesses list)", name);
        }
        return NULL;
    }
    memset(&t, 0, sizeof t);
    t.name = name;
    t.cwd = cwd;
    t.timeout_ms = timeout_ms;
    if (strcmp(kind, "stdio") == 0) {
        size_t argc = 0;
        char **argv = ah_parse_argv(db, cmd_json, &argc);
        free(cmd_json);
        if (!argv || argc == 0) {
            ah_free_argv(argv, argc);
            if (err && errcap) {
                (void)snprintf(err, errcap, "harness %s has an invalid command", name);
            }
            return NULL;
        }
        t.argv = (const char *const *)argv;
        t.env = env;
        ac = pic_acp_open(&t, err, errcap);
        ah_free_argv(argv, argc);
        return ac;
    }
    free(cmd_json);
    {
        char cred[PIC_CRED_PROVIDER_CAP], key[PIC_CRED_TOKEN_CAP], auth[PIC_CRED_TOKEN_CAP + 32];
        int got = 1;
        key[0] = auth[0] = '\0';
        t.url = url;
        t.ca_file = ca_file[0] ? ca_file : NULL;
        if (pic_acp_cred_name(name, cred, sizeof cred) == 0 && pic_cred_stored(cred)) {
            got = pic_cred_get(cred, "", "", key, sizeof key, err, errcap);
            if (got < 0) {
                pic_cred_wipe(key, sizeof key);
                return NULL;
            }
            if (got == 0) {
                pic_auth_line(basic_user[0] ? PIC_AUTH_BASIC : PIC_AUTH_BEARER, key, auth, sizeof auth);
                t.auth_header = auth;
            }
        }
        ac = pic_acp_open(&t, err, errcap);
        if (!ac && got == 0 && err && errcap) {
            pic_cred_scrub(err, key);
            if (basic_user[0]) {
                const char *colon = strchr(key, ':');
                if (colon && colon[1]) {
                    pic_cred_scrub(err, colon + 1);
                }
            }
            {
                const char *sp = strrchr(auth, ' ');
                if (sp && sp[1]) {
                    pic_cred_scrub(err, sp + 1);
                }
            }
        }
        pic_cred_wipe(key, sizeof key);
        pic_cred_wipe(auth, sizeof auth);
        return ac;
    }
}

pic_acp_conn *pic_acp_harness_open(const char *name, const char *cwd, int timeout_ms, char *err, size_t errcap) {
    return pic_acp_harness_open_env(name, cwd, NULL, NULL, timeout_ms, err, errcap);
}

const char *pic_acp_harness_transport(const char *name) {
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    int is_http = 0;
    if (!name || !*name) {
        return "stdio";
    }
    db = ah_db(NULL, 0);
    if (db && sqlite3_prepare_v2(db, "SELECT kind FROM picu_harness WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0) &&
            strcmp((const char *)sqlite3_column_text(q, 0), "http") == 0) {
            is_http = 1;
        }
    }
    sqlite3_finalize(q);
    return is_http ? "remote" : "stdio";
}

int pic_acp_harness_exists(const char *name) {
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    int exists = 0;
    if (!name || !*name) {
        return 0;
    }
    if (strcmp(name, "pic") == 0) {
        return 1;
    }
    db = ah_db(NULL, 0);
    if (db && sqlite3_prepare_v2(db, "SELECT 1 FROM picu_harness WHERE name = ?1 LIMIT 1", -1, &q, NULL) ==
                  SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            exists = 1;
        }
    }
    sqlite3_finalize(q);
    return exists;
}

static void ah_record_test(const char *name, const char *agent_name, const char *agent_version,
                           const char *capabilities, const char *error) {
    sqlite3 *db = ah_db(NULL, 0);
    sqlite3_stmt *q = NULL;
    char clean_err[256] = "";
    if (!db) {
        return;
    }
    if (error) {
        pic_acp_sanitize(error, clean_err, sizeof clean_err, sizeof clean_err - 1);
    }
    if (sqlite3_prepare_v2(db,
                           error ? "UPDATE picu_harness SET checked_ms = ?2, error = ?3 WHERE name = ?1"
                                 : "UPDATE picu_harness SET agent_name = ?2, agent_version = ?3,"
                                   " capabilities = ?4, checked_ms = ?5, error = NULL WHERE name = ?1",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (error) {
            sqlite3_bind_int64(q, 2, ah_now_ms());
            sqlite3_bind_text(q, 3, clean_err[0] ? clean_err : "test failed", -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_text(q, 2, agent_name ? agent_name : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 3, agent_version ? agent_version : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 4, capabilities ? capabilities : "{}", -1, SQLITE_STATIC);
            sqlite3_bind_int64(q, 5, ah_now_ms());
        }
        (void)sqlite3_step(q);
    }
    sqlite3_finalize(q);
}

static int ah_test_probe(const char *name, char *summary, size_t scap, char *aname, size_t ancap, char *aver,
                         size_t avcap, char **caps_out, char *err, size_t errcap) {
    char local_err[PIC_ERR_CAP] = "";
    char *ebuf = err && errcap ? err : local_err;
    size_t ecap = err && errcap ? errcap : sizeof local_err;
    pic_acp_conn *ac;
    if (summary && scap) {
        summary[0] = '\0';
    }
    if (aname && ancap) {
        aname[0] = '\0';
    }
    if (aver && avcap) {
        aver[0] = '\0';
    }
    if (caps_out) {
        *caps_out = NULL;
    }
    ac = pic_acp_harness_open(name, NULL, 15000, ebuf, ecap);
    if (!ac) {
        char clean[PIC_ERR_CAP];
        pic_acp_sanitize(ebuf, clean, sizeof clean, sizeof clean - 1);
        (void)snprintf(ebuf, ecap, "%s", clean[0] ? clean : "test failed");
        ah_record_test(name, NULL, NULL, NULL, ebuf);
        return -1;
    }
    ah_record_test(name, pic_acp_agent_name(ac), pic_acp_agent_version(ac), pic_acp_capabilities(ac), NULL);
    if (aname && ancap) {
        (void)snprintf(aname, ancap, "%s", pic_acp_agent_name(ac));
    }
    if (aver && avcap) {
        (void)snprintf(aver, avcap, "%s", pic_acp_agent_version(ac));
    }
    if (caps_out) {
        *caps_out = strdup(pic_acp_capabilities(ac));
    }
    if (summary && scap) {
        const char *an = pic_acp_agent_name(ac), *av = pic_acp_agent_version(ac);
        int pv = pic_acp_protocol_version(ac);
        if (an[0] && av[0]) {
            (void)snprintf(summary, scap, "%s %s (ACP v%d)", an, av, pv);
        } else if (an[0]) {
            (void)snprintf(summary, scap, "%s (ACP v%d)", an, pv);
        } else {
            (void)snprintf(summary, scap, "%s (ACP v%d)", name, pv);
        }
    }
    pic_acp_close(ac);
    return 0;
}

int pic_acp_harness_test(const char *name, char *summary, size_t scap, char *err, size_t errcap) {
    return ah_test_probe(name, summary, scap, NULL, 0, NULL, 0, NULL, err, errcap);
}

/* ---- RPC commands -------------------------------------------------------------------------- */

static int ah_rpc_done(pic_rpc_call *c, sqlite3_str *t) {
    char *res = sqlite3_str_finish(t);
    c->data = res ? strdup(res) : NULL;
    sqlite3_free(res);
    return c->data ? 0 : -1;
}

static int ah_rpc_row(void *ctx, const pic_acp_harness *h) {
    sqlite3_str *t = ctx;
    if (sqlite3_str_length(t) > 14) {
        sqlite3_str_appendall(t, ",");
    }
    sqlite3_str_appendall(t, "{\"name\":");
    pic_rpc_quote(t, h->name);
    sqlite3_str_appendall(t, ",\"kind\":");
    pic_rpc_quote(t, h->kind);
    sqlite3_str_appendall(t, ",\"command\":");
    if (h->command_json && h->command_json[0]) {
        sqlite3_str_appendall(t, h->command_json);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"url\":");
    if (h->url && h->url[0]) {
        pic_rpc_quote(t, h->url);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"caFile\":");
    if (h->ca_file && h->ca_file[0]) {
        pic_rpc_quote(t, h->ca_file);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendf(t, ",\"hasKey\":%s,\"basicUser\":", h->has_key ? "true" : "false");
    if (h->basic_user && h->basic_user[0]) {
        pic_rpc_quote(t, h->basic_user);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendf(t, ",\"addedAt\":%lld,\"agentName\":", h->added_ms);
    if (h->agent_name && h->agent_name[0]) {
        pic_rpc_quote(t, h->agent_name);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"agentVersion\":");
    if (h->agent_version && h->agent_version[0]) {
        pic_rpc_quote(t, h->agent_version);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"capabilities\":");
    if (h->capabilities && h->capabilities[0]) {
        sqlite3_str_appendall(t, h->capabilities);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"checkedAt\":");
    if (h->checked_ms) {
        sqlite3_str_appendf(t, "%lld", h->checked_ms);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"error\":");
    if (h->error && h->error[0]) {
        pic_rpc_quote(t, h->error);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendf(t, ",\"quotaWindows\":%s}",
                        (h->quota_json && h->quota_json[0] == '[') ? h->quota_json : "[]");
    return 0;
}

int pic_acp_harness_quota_get(const char *name, char *out, size_t cap) {
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    int got = 0;
    if (out && cap) {
        out[0] = '\0';
    }
    if (!name || !*name || !out || cap < 3) {
        return 0;
    }
    if (!(db = ah_db(NULL, 0))) {
        return 0;
    }
    if (sqlite3_prepare_v2(db, "SELECT coalesce(quota_json, '') FROM picu_harness WHERE name = ?1", -1, &q, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *qj = (const char *)sqlite3_column_text(q, 0);
            if (qj && qj[0] == '[') {
                (void)snprintf(out, cap, "%s", qj);
                got = 1;
            }
        }
    }
    sqlite3_finalize(q);
    return got;
}

int pic_acp_harness_quota_merge(const char *name, const char *incoming_json, char *merged_out, size_t cap) {
    char existing[PIC_ACP_QUOTA_CAP] = "";
    char merged[PIC_ACP_QUOTA_CAP] = "";
    int n;
    if (merged_out && cap) {
        merged_out[0] = '\0';
    }
    if (!incoming_json || incoming_json[0] != '[') {
        return 0;
    }
    if (name && *name) {
        (void)pic_acp_harness_quota_get(name, existing, sizeof existing);
    }
    n = pic_acp_quota_merge_json(existing, incoming_json, merged, sizeof merged);
    if (n <= 0) {
        return 0;
    }
    if (name && *name) {
        sqlite3 *db = ah_db(NULL, 0);
        sqlite3_stmt *q = NULL;
        if (db &&
            sqlite3_prepare_v2(db, "UPDATE picu_harness SET quota_json = ?2 WHERE name = ?1", -1, &q, NULL) ==
                SQLITE_OK) {
            sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, merged, -1, SQLITE_STATIC);
            (void)sqlite3_step(q);
        }
        sqlite3_finalize(q);
    }
    if (merged_out && cap) {
        (void)snprintf(merged_out, cap, "%s", merged);
    }
    return n;
}

static int ah_get_answer(pic_rpc_call *c) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "{\"harnesses\":[");
    if (pic_acp_harnesses_each(ah_rpc_row, t) != 0) {
        sqlite3_free(sqlite3_str_finish(t));
        (void)snprintf(c->err, sizeof c->err, "cannot read ~/.pic/pic.sqlite");
        return -1;
    }
    sqlite3_str_appendall(t, "]}");
    return ah_rpc_done(c, t);
}

static int ah_json_is_null(const char *json, const char *path) {
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    int is_null = 0;
    if (json && sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT json_type(?1, ?2) = 'null' WHERE json_valid(?1)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, json, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            is_null = sqlite3_column_int(q, 0) != 0;
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    return is_null;
}

static int ah_add_answer(pic_rpc_call *c) {
    char *name = pic_rpc_text(c, "$.name"), *url = pic_rpc_text(c, "$.url"), *ca = pic_rpc_text(c, "$.caFile"),
         *key = pic_rpc_text(c, "$.key"), *user = pic_rpc_text(c, "$.user"), *pass = pic_rpc_text(c, "$.password");
    sqlite3 *mem = NULL;
    sqlite3_stmt *q = NULL;
    char *cmd_arr = NULL;
    int rc = -1;
    if (c->line && sqlite3_open_v2(":memory:", &mem, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(mem,
                           "SELECT json(json_extract(?1, '$.command')) WHERE json_valid(?1)"
                           " AND json_type(?1, '$.command') = 'array'",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, c->line, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            cmd_arr = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    if (!name) {
        (void)snprintf(c->err, sizeof c->err, "add_harness needs name");
    } else if (url && cmd_arr) {
        (void)snprintf(c->err, sizeof c->err, "add_harness takes either url or command, not both");
    } else if (!url && !cmd_arr) {
        (void)snprintf(c->err, sizeof c->err, "add_harness needs url or command");
    } else if (cmd_arr) {
        size_t argc = 0;
        char **argv = ah_parse_argv(mem, cmd_arr, &argc);
        if (!argv || argc == 0) {
            (void)snprintf(c->err, sizeof c->err, "add_harness command must be a non-empty array of strings");
        } else if (pic_acp_harness_add_stdio(name, (const char *const *)argv, argc, c->err, sizeof c->err) == 0) {
            sqlite3_str *t = sqlite3_str_new(NULL);
            sqlite3_str_appendall(t, "{\"name\":");
            pic_rpc_quote(t, name);
            sqlite3_str_appendall(t, ",\"kind\":\"stdio\",\"command\":");
            sqlite3_str_appendall(t, cmd_arr);
            sqlite3_str_appendall(t, ",\"url\":null}");
            rc = ah_rpc_done(c, t);
        }
        ah_free_argv(argv, argc);
    } else {
        const char *ca_arg = ca ? ca : (ah_json_is_null(c->line, "$.caFile") ? "" : NULL);
        if (user && *user && !(pass && *pass)) {
            (void)snprintf(c->err, sizeof c->err, "add_harness with a user needs its password");
        } else if (pic_acp_harness_add_http(name, url, ca_arg, user && *user ? user : NULL,
                                            user && *user ? pass : (key && *key ? key : NULL), c->err,
                                            sizeof c->err) == 0) {
            sqlite3_str *t = sqlite3_str_new(NULL);
            sqlite3_str_appendall(t, "{\"name\":");
            pic_rpc_quote(t, name);
            sqlite3_str_appendall(t, ",\"kind\":\"http\",\"command\":null,\"url\":");
            pic_rpc_quote(t, url);
            sqlite3_str_appendall(t, "}");
            rc = ah_rpc_done(c, t);
        }
    }
    if (key) {
        pic_cred_wipe(key, strlen(key));
    }
    if (pass) {
        pic_cred_wipe(pass, strlen(pass));
    }
    free(name);
    free(url);
    free(ca);
    free(key);
    free(user);
    free(pass);
    free(cmd_arr);
    sqlite3_close(mem);
    return rc;
}

static int ah_remove_answer(pic_rpc_call *c) {
    char *name = pic_rpc_text(c, "$.name");
    int named = name != NULL, r = named ? pic_acp_harness_remove(name) : -1;
    free(name);
    if (r < 0) {
        (void)snprintf(c->err, sizeof c->err,
                       named ? "cannot remove the harness from ~/.pic/pic.sqlite" : "remove_harness needs name");
        return -1;
    }
    c->data = strdup(r ? "{\"removed\":true}" : "{\"removed\":false}");
    return c->data ? 0 : -1;
}

typedef struct {
    const char *want;
    sqlite3_str *out;
    int found;
} ah_test_find;

static int ah_test_emit(void *ctx, const pic_acp_harness *h) {
    ah_test_find *f = ctx;
    if (strcmp(h->name, f->want) != 0) {
        return 0;
    }
    f->found = 1;
    sqlite3_str_appendall(f->out, "{\"name\":");
    pic_rpc_quote(f->out, h->name);
    sqlite3_str_appendf(f->out, ",\"ok\":%s,\"agentName\":", h->error ? "false" : "true");
    if (h->agent_name && h->agent_name[0]) {
        pic_rpc_quote(f->out, h->agent_name);
    } else {
        sqlite3_str_appendall(f->out, "null");
    }
    sqlite3_str_appendall(f->out, ",\"agentVersion\":");
    if (h->agent_version && h->agent_version[0]) {
        pic_rpc_quote(f->out, h->agent_version);
    } else {
        sqlite3_str_appendall(f->out, "null");
    }
    sqlite3_str_appendall(f->out, ",\"capabilities\":");
    if (h->capabilities && h->capabilities[0]) {
        sqlite3_str_appendall(f->out, h->capabilities);
    } else {
        sqlite3_str_appendall(f->out, "null");
    }
    sqlite3_str_appendall(f->out, ",\"error\":");
    if (h->error && h->error[0]) {
        pic_rpc_quote(f->out, h->error);
    } else {
        sqlite3_str_appendall(f->out, "null");
    }
    sqlite3_str_appendall(f->out, "}");
    return 1;
}

static int ah_test_answer(pic_rpc_call *c) {
    char *name = pic_rpc_text(c, "$.name");
    char summary[256] = "", terr[PIC_ERR_CAP] = "", aname[128] = "", aver[64] = "";
    char *caps = NULL;
    sqlite3_str *t;
    ah_test_find f;
    int trc;
    if (!name || !*name) {
        free(name);
        (void)snprintf(c->err, sizeof c->err, "test_harness needs name");
        return -1;
    }
    trc = ah_test_probe(name, summary, sizeof summary, aname, sizeof aname, aver, sizeof aver, &caps, terr, sizeof terr);
    t = sqlite3_str_new(NULL);
    f.want = name;
    f.out = t;
    f.found = 0;
    (void)pic_acp_harnesses_each(ah_test_emit, &f);
    if (!f.found) {
        if (strcmp(name, "pic") == 0) {
            sqlite3_str_appendall(t, "{\"name\":\"pic\",\"ok\":");
            sqlite3_str_appendall(t, trc == 0 ? "true" : "false");
            sqlite3_str_appendall(t, ",\"agentName\":");
            if (trc == 0 && aname[0]) {
                pic_rpc_quote(t, aname);
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendall(t, ",\"agentVersion\":");
            if (trc == 0 && aver[0]) {
                pic_rpc_quote(t, aver);
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendall(t, ",\"capabilities\":");
            if (trc == 0 && caps && caps[0]) {
                sqlite3_str_appendall(t, caps);
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendall(t, ",\"error\":");
            if (trc != 0 && terr[0]) {
                pic_rpc_quote(t, terr);
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendall(t, "}");
            free(caps);
            free(name);
            return ah_rpc_done(c, t);
        }
        free(caps);
        sqlite3_free(sqlite3_str_finish(t));
        free(name);
        (void)snprintf(c->err, sizeof c->err, "%s", terr[0] ? terr : "no such harness");
        return -1;
    }
    free(caps);
    free(name);
    return ah_rpc_done(c, t);
}

#define AH_FLAGS (PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE)
const pic_rpc_command pic_get_harnesses_rpc = {"get_harnesses", "the saved ACP harnesses", AH_FLAGS, ah_get_answer};
const pic_rpc_command pic_add_harness_rpc = {"add_harness", "save a stdio or remote HTTP+SSE ACP harness", AH_FLAGS,
                                             ah_add_answer};
const pic_rpc_command pic_remove_harness_rpc = {"remove_harness", "forget an ACP harness and its key", AH_FLAGS,
                                                ah_remove_answer};
const pic_rpc_command pic_test_harness_rpc = {"test_harness", "connect to an ACP harness and run initialize", AH_FLAGS,
                                              ah_test_answer};
