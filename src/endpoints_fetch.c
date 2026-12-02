/* Saved model endpoints: fetching a list from GET {URL}/models (the OpenAI shape: data[].id and
 * owned_by), adding one, and the RPC commands (endpoints.h). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anthropic.h"
#include "cred.h"
#include "endpoints.h"
#include "http.h"
#include "image.h"
#include "net.h"
#include "platform.h"
#include "provider_http.h"
#include "sqlite3.h"
#include "userdb.h"

#define EP_BODY_CAP (4u << 20)
#define EP_STATUS_FRESH_MS 600000LL
#define EP_PROBE_TIMEOUT 5

typedef struct {
    char *buf;
    size_t len;
    int too_big;
} ep_body;

static int ep_on_body(void *ctx, const char *bytes, size_t n) {
    ep_body *b = ctx;
    char *grown;
    if (b->len + n > EP_BODY_CAP) {
        b->too_big = 1;
        return 1;
    }
    if (!(grown = realloc(b->buf, b->len + n + 1))) {
        return 1;
    }
    b->buf = grown;
    memcpy(b->buf + b->len, bytes, n);
    b->len += n;
    b->buf[b->len] = '\0';
    return 0;
}

/* The list in BODY as [{id, owned_by[, apis]}] (malloc'd), or NULL when it is not a model list. */
static char *ep_list(sqlite3 *db, const char *body) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT (SELECT json_group_array("
            "   CASE WHEN apis IS NOT NULL THEN json_object('id', id, 'owned_by', owned_by, 'apis', json(apis))"
            "        ELSE json_object('id', id, 'owned_by', owned_by) END)"
            "  FROM (SELECT json_extract(m.value, '$.id') AS id,"
            "    CASE json_type(m.value, '$.owned_by') WHEN 'text' THEN json_extract(m.value, '$.owned_by') END AS owned_by,"
            "    (SELECT CASE WHEN count(*) > 0 THEN json_group_array(a.value) END"
            "     FROM json_each(CASE"
            "       WHEN json_type(m.value, '$.valet_apis') = 'array' THEN json_extract(m.value, '$.valet_apis')"
            "       WHEN json_type(m.value, '$.apis') = 'array' THEN json_extract(m.value, '$.apis')"
            "       ELSE '[]' END) a WHERE a.type = 'text') AS apis"
            "   FROM json_each(?1, '$.data') m WHERE json_type(m.value, '$.id') = 'text'))"
            " WHERE json_valid(?1) AND json_type(?1, '$.data') = 'array'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, body, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

/* A refusal's own words, short: the error message of an OpenAI-style error body, or "". */
static void ep_reason(sqlite3 *db, const char *body, char *out, size_t cap) {
    sqlite3_stmt *q = NULL;
    out[0] = '\0';
    if (body && sqlite3_prepare_v2(db,
                                   "SELECT coalesce(json_extract(?1, '$.error.message'), json_extract(?1, '$.error'),"
                                   " json_extract(?1, '$.message')) WHERE json_valid(?1)",
                                   -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, body, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) == SQLITE_TEXT) {
            (void)snprintf(out, cap, ": %.160s", (const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
}

int pic_endpoint_ca_check(const char *ca_file, char *out, size_t cap, char *err, size_t errcap) {
    char resolved[PATH_MAX];
    pic_net *net;
    size_t n;
    if (out && cap) {
        out[0] = '\0';
    }
    if (!ca_file) {
        return 0;
    }
    if (!*ca_file) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "--ca needs a file path (or none to clear)");
        }
        return -1;
    }
    for (const char *p = ca_file; *p; p++) {
        if ((unsigned char)*p < ' ' || *p == 0x7f) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "the CA path has a control character in it");
            }
            return -1;
        }
    }
    if (!realpath(ca_file, resolved)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot read %s: %s", ca_file, strerror(errno));
        }
        return -1;
    }
    n = strlen(resolved);
    if (n >= PIC_ENDPOINT_CA_CAP || (out && n >= cap)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "the CA path is longer than %d bytes", PIC_ENDPOINT_CA_CAP - 1);
        }
        return -1;
    }
    if (!(net = pic_net_new_ca(resolved, err, errcap))) {
        return -1;
    }
    pic_net_free(net);
    if (out && cap) {
        (void)snprintf(out, cap, "%s", resolved);
    }
    return 0;
}

int pic_endpoint_refresh(const char *name, int *count, char *err, size_t errcap) {
    char base[PIC_ENDPOINT_URL_CAP], api[PIC_ENDPOINT_API_CAP] = PIC_ENDPOINT_API_DEFAULT;
    char ca_file[PIC_ENDPOINT_CA_CAP] = "";
    char url[PIC_ENDPOINT_URL_CAP + 16], key[PIC_CRED_TOKEN_CAP], auth[PIC_CRED_TOKEN_CAP + 32];
    char herr[256], reason[200];
    const char *headers[4];
    size_t nh = 0;
    ep_body b = {NULL, 0, 0};
    pic_http_resp r;
    pic_net *net;
    sqlite3 *db = NULL;
    char *list = NULL;
    int got, rc = -1, is_anth, has_v1;
    *count = 0;
    err[0] = '\0';
    if (!pic_endpoint_url(name, base, sizeof base)) {
        (void)snprintf(err, errcap, "no endpoint is saved as %s (pic endpoints list)", name);
        return -1;
    }
    (void)pic_endpoint_api(name, api, sizeof api);
    (void)pic_endpoint_ca(name, ca_file, sizeof ca_file);
    is_anth = strcmp(api, "anthropic-messages") == 0;
    {
        size_t blen = strlen(base);
        has_v1 = blen >= 3 && strcmp(base + blen - 3, "/v1") == 0;
    }
    if ((got = pic_cred_get(name, "", "", key, sizeof key, err, errcap)) < 0) {
        (void)pic_endpoint_note(name, NULL, err);
        return -1;
    }
    headers[nh++] = "Accept: application/json";
    headers[nh++] = "User-Agent: pic";
    if (is_anth) {
        headers[nh++] = "anthropic-version: " PIC_ANTHROPIC_VERSION;
    }
    auth[0] = '\0';
    if (got == 0) {
        if (pic_endpoint_basic_user(name, NULL, 0)) {
            pic_auth_line(PIC_AUTH_BASIC, key, auth, sizeof auth);
        } else if (is_anth) {
            pic_auth_line(PIC_AUTH_X_API_KEY, key, auth, sizeof auth);
        } else {
            pic_auth_line(PIC_AUTH_BEARER, key, auth, sizeof auth);
        }
        headers[nh++] = auth;
    }
    (void)snprintf(url, sizeof url, "%s%s", base, is_anth && !has_v1 ? "/v1/models" : "/models");
    if (!(net = pic_net_new_ca(ca_file[0] ? ca_file : NULL, herr, sizeof herr))) {
        (void)snprintf(err, errcap, "%s", herr);
        goto done;
    }
    pic_http_resp_init(&r, ep_on_body, &b);
    if (pic_http_get(net, url, headers, nh, &r, 10, 20, herr, sizeof herr) != 0) {
        (void)snprintf(err, errcap, "%s: %s", url, herr);
    } else if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        (void)snprintf(err, errcap, "out of memory");
    } else if (r.status != 200) {
        int custom_api = strcmp(api, PIC_ENDPOINT_API_DEFAULT) != 0;
        ep_reason(db, b.buf, reason, sizeof reason);
        (void)snprintf(err, errcap, "%s answered HTTP %d%s", url, r.status, reason);
        if (r.status == 401) {
            size_t used = strlen(err);
            if (got == 0 && pic_endpoint_basic_user(name, NULL, 0)) {
                if (custom_api) {
                    (void)snprintf(err + used, errcap - used,
                                   " (the endpoint refused its user and password: pic endpoints add %s %s --api %s --basic sets them again)",
                                   name, base, api);
                } else {
                    (void)snprintf(err + used, errcap - used,
                                   " (the endpoint refused its user and password: pic endpoints add %s %s --basic sets them again)",
                                   name, base);
                }
            } else if (custom_api) {
                (void)snprintf(err + used, errcap - used,
                               got == 0 ? " (the saved key was refused: pic endpoints add %s %s --api %s --key asks for a new one)"
                                        : " (this endpoint has no key saved: pic endpoints add %s %s --api %s --key asks for one)",
                               name, base, api);
            } else {
                (void)snprintf(err + used, errcap - used,
                               got == 0 ? " (the saved key was refused: pic endpoints add %s %s --key asks for a new one)"
                                        : " (this endpoint has no key saved: pic endpoints add %s %s --key asks for one)",
                               name, base);
            }
        } else if (r.status == 403) {
            size_t used = strlen(err);
            (void)snprintf(err + used, errcap - used,
                           " (the endpoint refused the model list or API route: check the endpoint's --api type or grant)");
        }
    } else if (b.too_big || !b.buf || !(list = ep_list(db, b.buf))) {
        (void)snprintf(err, errcap, "%s did not answer with a model list ({\"data\":[{\"id\":...}]})", url);
    } else if (pic_endpoint_note(name, list, NULL) != 0) {
        (void)snprintf(err, errcap, "cannot save the list in ~/.pic/pic.sqlite");
    } else {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(db, "SELECT json_array_length(?1)", -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, list, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                *count = sqlite3_column_int(q, 0);
            }
        }
        sqlite3_finalize(q);
        rc = 0;
    }
    pic_net_free(net);
done:
    if (got == 0) {
        pic_cred_scrub(err, key);
    }
    pic_cred_wipe(key, sizeof key);
    pic_cred_wipe(auth, sizeof auth);
    if (rc != 0) {
        (void)pic_endpoint_note(name, NULL, err);
    }
    free(list);
    free(b.buf);
    sqlite3_close(db);
    {
        const char *nochk = getenv("PIC_NO_KEY_CHECKS");
        if (!(nochk && *nochk)) {
            (void)pic_endpoint_probe_status(name, 0, NULL, 0);
        }
    }
    return rc;
}

/* ---- Valet and CLIProxyAPI status probing ---------------------------------- */

static long long ep_fetch_now_ms(void) { return (long long)(pic_platform_get()->wall_ns() / 1000000); }

/* Strips path components, trailing ".json", and terminal/control chars from a CLIProxyAPI label. */
static void ep_clean_label(const char *raw, char *out, size_t cap) {
    const char *s = raw ? raw : "", *slash;
    size_t n;
    if (!out || !cap) {
        return;
    }
    if ((slash = strrchr(s, '/'))) {
        s = slash + 1;
    }
    if ((slash = strrchr(s, '\\'))) {
        s = slash + 1;
    }
    pic_endpoint_sanitize(s, out, cap, 48);
    n = strlen(out);
    if (n > 5 && out[n - 5] == '.' && (out[n - 4] == 'j' || out[n - 4] == 'J') &&
        (out[n - 3] == 's' || out[n - 3] == 'S') && (out[n - 2] == 'o' || out[n - 2] == 'O') &&
        (out[n - 1] == 'n' || out[n - 1] == 'N')) {
        out[n - 5] = '\0';
    }
}

/* Extracts scheme://host[:port] from URL into out. 0 or -1. */
static int ep_origin(const char *url, char *out, size_t cap) {
    const char *scheme_end = url ? strstr(url, "://") : NULL;
    const char *host, *slash;
    size_t n;
    if (!scheme_end || !out || !cap) {
        return -1;
    }
    host = scheme_end + 3;
    slash = strchr(host, '/');
    n = slash ? (size_t)(slash - url) : strlen(url);
    if (n == 0 || n >= cap) {
        return -1;
    }
    memcpy(out, url, n);
    out[n] = '\0';
    return 0;
}

/* Preserves prior grants/accounts in PREV_JSON while marking reachable=false and error=REASON. */
static char *ep_status_unreachable(sqlite3 *db, const char *prev_json, const char *obj_type, const char *reason) {
    sqlite3_stmt *q = NULL;
    char *out = NULL, clean_reason[164];
    const char *fallback = strcmp(obj_type, "cliproxy.status") == 0
                               ? "{\"object\":\"cliproxy.status\",\"reachable\":false,\"accounts\":[]}"
                               : "{\"object\":\"valet.status\",\"reachable\":false,\"grants\":[]}";
    pic_endpoint_sanitize(reason ? reason : "unreachable", clean_reason, sizeof clean_reason, 160);
    if (!clean_reason[0]) {
        (void)snprintf(clean_reason, sizeof clean_reason, "unreachable");
    }
    if (sqlite3_prepare_v2(db,
                           "SELECT json_set(CASE WHEN ?1 IS NOT NULL AND json_valid(?1) THEN ?1 ELSE ?2 END,"
                           " '$.reachable', json('false'), '$.error', ?3)",
                           -1, &q, NULL) == SQLITE_OK) {
        if (prev_json && *prev_json) {
            sqlite3_bind_text(q, 1, prev_json, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_null(q, 1);
        }
        sqlite3_bind_text(q, 2, fallback, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, clean_reason, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

static const char *ep_col_str(sqlite3_stmt *q, int col) {
    const char *s = (const char *)sqlite3_column_text(q, col);
    return s ? s : "";
}

/* Appends a sanitized JSON array of strings from a Valet grant's apis or notices field. */
static void ep_valet_append_str_array(sqlite3 *db, sqlite3_str *t, const char *grant_json, const char *sql,
                                      size_t max_bytes) {
    sqlite3_stmt *q = NULL;
    int first = 1;
    sqlite3_str_appendall(t, "[");
    if (grant_json && sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, grant_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char clean[128];
            pic_endpoint_sanitize(ep_col_str(q, 0), clean, sizeof clean, max_bytes);
            if (!clean[0]) {
                continue;
            }
            sqlite3_str_appendall(t, first ? "" : ",");
            first = 0;
            pic_rpc_quote(t, clean);
        }
    }
    sqlite3_finalize(q);
    sqlite3_str_appendall(t, "]");
}

/* Appends sanitized, type-checked windows[] from a Valet grant object. */
static void ep_valet_append_windows(sqlite3 *db, sqlite3_str *t, const char *grant_json) {
    sqlite3_stmt *q = NULL;
    int first = 1;
    sqlite3_str_appendall(t, "[");
    if (grant_json &&
        sqlite3_prepare_v2(
            db,
            "SELECT CASE json_type(w.value, '$.name') WHEN 'text' THEN json_extract(w.value, '$.name')"
            "  ELSE CASE json_type(w.value, '$.label') WHEN 'text' THEN json_extract(w.value, '$.label') ELSE '' END END,"
            " CASE WHEN json_type(w.value, '$.used_pct') IN ('integer','real') THEN json_extract(w.value, '$.used_pct') END,"
            " CASE WHEN json_type(w.value, '$.remaining') IN ('integer','real') THEN CAST(json_extract(w.value, '$.remaining') AS INTEGER) END,"
            " CASE WHEN json_type(w.value, '$.limit') IN ('integer','real') THEN CAST(json_extract(w.value, '$.limit') AS INTEGER) END,"
            " CASE WHEN json_type(w.value, '$.reset_ms') IN ('integer','real') THEN CAST(json_extract(w.value, '$.reset_ms') AS INTEGER) ELSE 0 END"
            " FROM json_each(CASE json_type(?1, '$.windows') WHEN 'array' THEN json_extract(?1, '$.windows') ELSE '[]' END) w"
            " WHERE w.type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, grant_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char wname[32];
            pic_endpoint_sanitize(ep_col_str(q, 0), wname, sizeof wname, 24);
            if (!wname[0]) {
                continue;
            }
            sqlite3_str_appendall(t, first ? "{\"name\":" : ",{\"name\":");
            first = 0;
            pic_rpc_quote(t, wname);
            sqlite3_str_appendall(t, ",\"used_pct\":");
            if (sqlite3_column_type(q, 1) == SQLITE_INTEGER || sqlite3_column_type(q, 1) == SQLITE_FLOAT) {
                double pct = sqlite3_column_double(q, 1);
                if (isfinite(pct) && pct >= 0.0 && pct <= 100.0) {
                    sqlite3_str_appendf(t, "%.1f", pct);
                } else {
                    sqlite3_str_appendall(t, "null");
                }
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendall(t, ",\"remaining\":");
            if (sqlite3_column_type(q, 2) == SQLITE_INTEGER) {
                sqlite3_str_appendf(t, "%lld", sqlite3_column_int64(q, 2));
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendall(t, ",\"limit\":");
            if (sqlite3_column_type(q, 3) == SQLITE_INTEGER) {
                sqlite3_str_appendf(t, "%lld", sqlite3_column_int64(q, 3));
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendf(t, ",\"reset_ms\":%lld}", sqlite3_column_int64(q, 4));
        }
    }
    sqlite3_finalize(q);
    sqlite3_str_appendall(t, "]");
}

/* Normalizes a Valet GET /v1/status payload into allowlisted, sanitized non-secret JSON (malloc'd), or NULL. */
static char *ep_valet_normalize(sqlite3 *db, const char *body) {
    sqlite3_stmt *q = NULL;
    sqlite3_str *t;
    char *res, *out = NULL;
    int valid_obj = 0, has_ledger = 0, lvalid = 1, lschema = 0, hb_age = 0, needs_attn = 0, first = 1;
    char maint[40] = "";
    if (!body || !*body) {
        return NULL;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1, json_type(?1, '$.ledger') = 'object',"
            " CASE WHEN json_type(?1, '$.ledger.valid') IN ('true','false','integer') THEN iif(json_extract(?1, '$.ledger.valid'), 1, 0) ELSE 1 END,"
            " CASE WHEN json_type(?1, '$.ledger.schema') IN ('integer','real') THEN CAST(json_extract(?1, '$.ledger.schema') AS INTEGER) ELSE 0 END,"
            " CASE json_type(?1, '$.ledger.maintenance') WHEN 'text' THEN json_extract(?1, '$.ledger.maintenance') ELSE '' END,"
            " CASE WHEN json_type(?1, '$.ledger.heartbeat_age_s') IN ('integer','real') THEN CAST(json_extract(?1, '$.ledger.heartbeat_age_s') AS INTEGER) ELSE 0 END,"
            " CASE WHEN json_type(?1, '$.ledger.needs_attention') IN ('integer','real') THEN CAST(json_extract(?1, '$.ledger.needs_attention') AS INTEGER) ELSE 0 END"
            " WHERE json_valid(?1) AND json_type(?1, '$.object') = 'text' AND json_extract(?1, '$.object') = 'valet.status'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, body, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            valid_obj = 1;
            has_ledger = sqlite3_column_int(q, 1);
            lvalid = sqlite3_column_int(q, 2);
            lschema = sqlite3_column_int(q, 3);
            pic_endpoint_sanitize(ep_col_str(q, 4), maint, sizeof maint, 32);
            hb_age = sqlite3_column_int(q, 5);
            needs_attn = sqlite3_column_int(q, 6);
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (!valid_obj) {
        return NULL;
    }
    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "{\"object\":\"valet.status\",\"reachable\":true,\"error\":null,\"ledger\":");
    if (has_ledger) {
        sqlite3_str_appendf(t, "{\"valid\":%s,\"schema\":%d,\"maintenance\":", lvalid ? "true" : "false", lschema);
        pic_rpc_quote(t, maint);
        sqlite3_str_appendf(t, ",\"heartbeat_age_s\":%d,\"needs_attention\":%d}", hb_age, needs_attn);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"grants\":[");
    if (sqlite3_prepare_v2(
            db,
            "SELECT g.value,"
            " CASE json_type(g.value, '$.alias') WHEN 'text' THEN json_extract(g.value, '$.alias') ELSE '' END,"
            " CASE json_type(g.value, '$.upstream_model') WHEN 'text' THEN json_extract(g.value, '$.upstream_model') ELSE '' END,"
            " CASE json_type(g.value, '$.provider') WHEN 'text' THEN json_extract(g.value, '$.provider') ELSE '' END,"
            " CASE json_type(g.value, '$.kind') WHEN 'text' THEN json_extract(g.value, '$.kind') ELSE '' END,"
            " CASE WHEN json_type(g.value, '$.family') IN ('integer','real') THEN CAST(json_extract(g.value, '$.family') AS INTEGER) ELSE 0 END,"
            " CASE WHEN json_type(g.value, '$.generation') IN ('integer','real') THEN CAST(json_extract(g.value, '$.generation') AS INTEGER) ELSE 0 END,"
            " json_type(g.value, '$.epochs') = 'object',"
            " CASE WHEN json_type(g.value, '$.epochs.connection') IN ('integer','real') THEN CAST(json_extract(g.value, '$.epochs.connection') AS INTEGER) ELSE 0 END,"
            " CASE WHEN json_type(g.value, '$.epochs.family') IN ('integer','real') THEN CAST(json_extract(g.value, '$.epochs.family') AS INTEGER) ELSE 0 END,"
            " CASE WHEN json_type(g.value, '$.epochs.grant') IN ('integer','real') THEN CAST(json_extract(g.value, '$.epochs.grant') AS INTEGER) ELSE 0 END,"
            " CASE WHEN json_type(g.value, '$.enabled') IN ('true','false','integer') THEN iif(json_extract(g.value, '$.enabled'), 1, 0) ELSE 1 END,"
            " CASE WHEN json_type(g.value, '$.retired') IN ('true','false','integer') THEN iif(json_extract(g.value, '$.retired'), 1, 0) ELSE 0 END,"
            " CASE WHEN json_type(g.value, '$.quarantined') IN ('true','false','integer') THEN iif(json_extract(g.value, '$.quarantined'), 1, 0) ELSE 0 END,"
            " CASE WHEN json_type(g.value, '$.due_ms') IN ('integer','real') THEN CAST(json_extract(g.value, '$.due_ms') AS INTEGER) ELSE 0 END,"
            " CASE json_type(g.value, '$.last_outcome') WHEN 'text' THEN json_extract(g.value, '$.last_outcome') ELSE '' END"
            " FROM json_each(CASE json_type(?1, '$.grants') WHEN 'array' THEN json_extract(?1, '$.grants') ELSE '[]' END) g"
            " WHERE g.type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, body, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *gjson = ep_col_str(q, 0);
            char alias[72], upstream[136], prov[56], kind[40], outcome[72];
            int fam = sqlite3_column_int(q, 5), gen = sqlite3_column_int(q, 6);
            int has_ep = sqlite3_column_int(q, 7);
            int ep_c = sqlite3_column_int(q, 8), ep_f = sqlite3_column_int(q, 9), ep_g = sqlite3_column_int(q, 10);
            int enabled = sqlite3_column_int(q, 11), retired = sqlite3_column_int(q, 12), quar = sqlite3_column_int(q, 13);
            long long due_ms = sqlite3_column_int64(q, 14);
            pic_endpoint_sanitize(ep_col_str(q, 1), alias, sizeof alias, 64);
            pic_endpoint_sanitize(ep_col_str(q, 2), upstream, sizeof upstream, 128);
            pic_endpoint_sanitize(ep_col_str(q, 3), prov, sizeof prov, 48);
            pic_endpoint_sanitize(ep_col_str(q, 4), kind, sizeof kind, 32);
            pic_endpoint_sanitize(ep_col_str(q, 15), outcome, sizeof outcome, 64);
            sqlite3_str_appendall(t, first ? "{\"alias\":" : ",{\"alias\":");
            first = 0;
            pic_rpc_quote(t, alias);
            sqlite3_str_appendall(t, ",\"upstream_model\":");
            pic_rpc_quote(t, upstream);
            sqlite3_str_appendall(t, ",\"provider\":");
            pic_rpc_quote(t, prov);
            sqlite3_str_appendall(t, ",\"apis\":");
            ep_valet_append_str_array(
                db, t, gjson,
                "SELECT a.value FROM json_each(CASE json_type(?1, '$.apis') WHEN 'array' THEN json_extract(?1, '$.apis') ELSE '[]' END) a WHERE a.type = 'text'",
                32);
            sqlite3_str_appendall(t, ",\"kind\":");
            pic_rpc_quote(t, kind);
            sqlite3_str_appendf(t, ",\"family\":%d,\"generation\":%d,\"epochs\":", fam, gen);
            if (has_ep) {
                sqlite3_str_appendf(t, "{\"connection\":%d,\"family\":%d,\"grant\":%d}", ep_c, ep_f, ep_g);
            } else {
                sqlite3_str_appendall(t, "null");
            }
            sqlite3_str_appendf(t, ",\"enabled\":%s,\"retired\":%s,\"quarantined\":%s,\"due_ms\":%lld,\"last_outcome\":",
                                enabled ? "true" : "false", retired ? "true" : "false", quar ? "true" : "false", due_ms);
            pic_rpc_quote(t, outcome);
            sqlite3_str_appendall(t, ",\"notices\":");
            ep_valet_append_str_array(
                db, t, gjson,
                "SELECT CASE n.type WHEN 'text' THEN n.value"
                " ELSE coalesce(CASE json_type(n.value, '$.code') WHEN 'text' THEN json_extract(n.value, '$.code') END,"
                "               CASE json_type(n.value, '$.kind') WHEN 'text' THEN json_extract(n.value, '$.kind') END,"
                "               CASE json_type(n.value, '$.message') WHEN 'text' THEN json_extract(n.value, '$.message') END) END"
                " FROM json_each(CASE json_type(?1, '$.notices') WHEN 'array' THEN json_extract(?1, '$.notices') ELSE '[]' END) n",
                64);
            sqlite3_str_appendall(t, ",\"windows\":");
            ep_valet_append_windows(db, t, gjson);
            sqlite3_str_appendall(t, "}");
        }
    }
    sqlite3_finalize(q);
    sqlite3_str_appendall(t, "]}");
    res = sqlite3_str_finish(t);
    out = res ? strdup(res) : NULL;
    sqlite3_free(res);
    return out;
}

/* Normalizes CLIProxyAPI /v0/management/auth-files into non-secret account summaries (malloc'd). */
static char *ep_cliproxy_normalize(sqlite3 *db, const char *body) {
    sqlite3_stmt *q = NULL;
    sqlite3_str *t;
    char *res, *out = NULL;
    int first = 1, valid = 0;
    if (!body || !*body) {
        return NULL;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 WHERE json_valid(?1) AND (json_type(?1) = 'array' OR json_type(?1, '$.files') = 'array'"
            " OR json_type(?1, '$.auth_files') = 'array' OR json_type(?1, '$.data') = 'array')",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, body, -1, SQLITE_STATIC);
        valid = sqlite3_step(q) == SQLITE_ROW;
    }
    sqlite3_finalize(q);
    q = NULL;
    if (!valid) {
        return NULL;
    }
    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "{\"object\":\"cliproxy.status\",\"reachable\":true,\"error\":null,\"accounts\":[");
    if (sqlite3_prepare_v2(
            db,
            "SELECT coalesce(json_extract(a.value, '$.provider'), json_extract(a.value, '$.type'), 'unknown'),"
            " coalesce(json_extract(a.value, '$.type'), json_extract(a.value, '$.provider'), ''),"
            " coalesce(json_extract(a.value, '$.status'), ''),"
            " iif(coalesce(json_extract(a.value, '$.disabled'), 0), 1, 0),"
            " iif(coalesce(json_extract(a.value, '$.unavailable'), 0), 1, 0),"
            " coalesce(json_extract(a.value, '$.label'), json_extract(a.value, '$.name'), '')"
            " FROM json_each(CASE"
            "   WHEN json_type(?1) = 'array' THEN ?1"
            "   WHEN json_type(?1, '$.files') = 'array' THEN json_extract(?1, '$.files')"
            "   WHEN json_type(?1, '$.auth_files') = 'array' THEN json_extract(?1, '$.auth_files')"
            "   WHEN json_type(?1, '$.data') = 'array' THEN json_extract(?1, '$.data')"
            "   ELSE '[]' END) a WHERE a.type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, body, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *prov = (const char *)sqlite3_column_text(q, 0);
            const char *type = (const char *)sqlite3_column_text(q, 1);
            const char *st = (const char *)sqlite3_column_text(q, 2);
            int disabled = sqlite3_column_int(q, 3);
            int unavail = sqlite3_column_int(q, 4);
            const char *raw_lab = (const char *)sqlite3_column_text(q, 5);
            char clean_lab[64], clean_prov[64], clean_type[64], clean_st[32];
            ep_clean_label(raw_lab, clean_lab, sizeof clean_lab);
            ep_clean_label(prov, clean_prov, sizeof clean_prov);
            ep_clean_label(type, clean_type, sizeof clean_type);
            ep_clean_label(st, clean_st, sizeof clean_st);
            if (!clean_prov[0]) {
                (void)snprintf(clean_prov, sizeof clean_prov, "unknown");
            }
            if (!clean_st[0]) {
                (void)snprintf(clean_st, sizeof clean_st, "%s", disabled ? "disabled" : unavail ? "error" : "active");
            }
            sqlite3_str_appendall(t, first ? "{\"provider\":" : ",{\"provider\":");
            first = 0;
            pic_rpc_quote(t, clean_prov);
            sqlite3_str_appendall(t, ",\"type\":");
            pic_rpc_quote(t, clean_type);
            sqlite3_str_appendall(t, ",\"label\":");
            pic_rpc_quote(t, clean_lab[0] ? clean_lab : clean_prov);
            sqlite3_str_appendall(t, ",\"status\":");
            pic_rpc_quote(t, clean_st);
            sqlite3_str_appendf(t, ",\"disabled\":%s,\"unavailable\":%s}", disabled ? "true" : "false",
                                unavail ? "true" : "false");
        }
    }
    sqlite3_finalize(q);
    sqlite3_str_appendall(t, "]}");
    res = sqlite3_str_finish(t);
    out = res ? strdup(res) : NULL;
    sqlite3_free(res);
    return out;
}

static int ep_probe_cliproxy(const char *name, const char *base, const char *ca_file, const char *prev_json, int no_prompt,
                             char *err, size_t errcap) {
    char cred_name[PIC_CRED_PROVIDER_CAP], mkey[PIC_CRED_TOKEN_CAP], auth[PIC_CRED_TOKEN_CAP + 32];
    char origin[PIC_ENDPOINT_URL_CAP], url[PIC_ENDPOINT_URL_CAP + 64], herr[256] = "";
    const char *headers[3];
    ep_body b = {NULL, 0, 0};
    pic_http_resp r;
    pic_net *net = NULL;
    sqlite3 *db = NULL;
    char *snap = NULL;
    int got, rc = 0;
    if (no_prompt && pic_cred_state() != PIC_CRED_OPEN) {
        return 0;
    }
    if (pic_endpoint_mgmt_cred_name(name, cred_name, sizeof cred_name) != 0 ||
        ep_origin(base, origin, sizeof origin) != 0) {
        return -1;
    }
    if ((got = pic_cred_get(cred_name, "", "", mkey, sizeof mkey, herr, sizeof herr)) != 0) {
        pic_cred_wipe(mkey, sizeof mkey);
        if (err && errcap) {
            (void)snprintf(err, errcap, "%s", herr);
        }
        return got < 0 ? -1 : 0;
    }
    pic_auth_line(PIC_AUTH_BEARER, mkey, auth, sizeof auth);
    headers[0] = "Accept: application/json";
    headers[1] = "User-Agent: pic";
    headers[2] = auth;
    (void)snprintf(url, sizeof url, "%s/v0/management/auth-files", origin);
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        rc = -1;
        goto done;
    }
    if (!(net = pic_net_new_ca(ca_file && *ca_file ? ca_file : NULL, herr, sizeof herr))) {
        snap = ep_status_unreachable(db, prev_json, "cliproxy.status", herr);
        if (snap) {
            (void)pic_endpoint_status_note(name, "cliproxy", snap);
        }
        goto done;
    }
    pic_http_resp_init(&r, ep_on_body, &b);
    if (pic_http_get(net, url, headers, 3, &r, EP_PROBE_TIMEOUT, EP_PROBE_TIMEOUT, herr, sizeof herr) != 0) {
        pic_cred_scrub(herr, mkey);
        snap = ep_status_unreachable(db, prev_json, "cliproxy.status", herr);
        if (snap) {
            (void)pic_endpoint_status_note(name, "cliproxy", snap);
        }
    } else if (r.status == 200 && !b.too_big && b.buf && (snap = ep_cliproxy_normalize(db, b.buf)) != NULL) {
        (void)pic_endpoint_status_note(name, "cliproxy", snap);
    } else {
        char why[200];
        if (r.status == 401 || r.status == 403) {
            (void)snprintf(why, sizeof why, "HTTP %d (management key refused)", r.status);
        } else {
            (void)snprintf(why, sizeof why, "HTTP %d", r.status);
        }
        snap = ep_status_unreachable(db, prev_json, "cliproxy.status", why);
        if (snap) {
            (void)pic_endpoint_status_note(name, "cliproxy", snap);
        }
    }
done:
    if (err && errcap && herr[0]) {
        pic_cred_scrub(herr, mkey);
        (void)snprintf(err, errcap, "%s", herr);
    }
    pic_cred_wipe(mkey, sizeof mkey);
    pic_cred_wipe(auth, sizeof auth);
    pic_net_free(net);
    free(snap);
    free(b.buf);
    sqlite3_close(db);
    return rc;
}

int pic_endpoint_probe_status(const char *name, int no_prompt, char *err, size_t errcap) {
    char base[PIC_ENDPOINT_URL_CAP], api[PIC_ENDPOINT_API_CAP] = PIC_ENDPOINT_API_DEFAULT;
    char ca_file[PIC_ENDPOINT_CA_CAP] = "", prev_kind[32] = "";
    char url[PIC_ENDPOINT_URL_CAP + 32], key[PIC_CRED_TOKEN_CAP], auth[PIC_CRED_TOKEN_CAP + 32];
    char herr[256] = "";
    const char *headers[4];
    size_t nh = 0;
    ep_body b = {NULL, 0, 0};
    pic_http_resp r;
    pic_net *net = NULL;
    sqlite3 *db = NULL;
    char *prev_json = NULL, *snap = NULL;
    int got = 1, is_anth, has_v1, was_valet;
    if (err && errcap) {
        err[0] = '\0';
    }
    if (pic_offline()) {
        return 0;
    }
    if (!pic_endpoint_url(name, base, sizeof base)) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "no endpoint is saved as %s", name ? name : "");
        }
        return -1;
    }
    (void)pic_endpoint_api(name, api, sizeof api);
    (void)pic_endpoint_ca(name, ca_file, sizeof ca_file);
    (void)pic_endpoint_status_get(name, prev_kind, sizeof prev_kind, &prev_json, NULL);
    if (pic_endpoint_mgmt_stored(name) && pic_endpoint_is_loopback(base)) {
        int rc = ep_probe_cliproxy(name, base, ca_file, prev_json, no_prompt, err, errcap);
        free(prev_json);
        return rc;
    }
    was_valet = strcmp(prev_kind, "valet") == 0;
    is_anth = strcmp(api, "anthropic-messages") == 0;
    {
        size_t blen = strlen(base);
        has_v1 = blen >= 3 && strcmp(base + blen - 3, "/v1") == 0;
    }
    if (pic_cred_stored(name)) {
        if (no_prompt && pic_cred_state() != PIC_CRED_OPEN) {
            free(prev_json);
            return 0;
        }
        got = pic_cred_get(name, "", "", key, sizeof key, herr, sizeof herr);
        if (got < 0) {
            pic_cred_wipe(key, sizeof key);
            free(prev_json);
            if (err && errcap) {
                (void)snprintf(err, errcap, "%s", herr);
            }
            return -1;
        }
    }
    headers[nh++] = "Accept: application/json";
    headers[nh++] = "User-Agent: pic";
    if (is_anth) {
        headers[nh++] = "anthropic-version: " PIC_ANTHROPIC_VERSION;
    }
    auth[0] = '\0';
    if (got == 0) {
        if (pic_endpoint_basic_user(name, NULL, 0)) {
            pic_auth_line(PIC_AUTH_BASIC, key, auth, sizeof auth);
        } else if (is_anth) {
            pic_auth_line(PIC_AUTH_X_API_KEY, key, auth, sizeof auth);
        } else {
            pic_auth_line(PIC_AUTH_BEARER, key, auth, sizeof auth);
        }
        headers[nh++] = auth;
    }
    (void)snprintf(url, sizeof url, "%s%s", base, is_anth && !has_v1 ? "/v1/status" : "/status");
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        goto done;
    }
    if (!(net = pic_net_new_ca(ca_file[0] ? ca_file : NULL, herr, sizeof herr))) {
        if (was_valet && (snap = ep_status_unreachable(db, prev_json, "valet.status", herr))) {
            (void)pic_endpoint_status_note(name, "valet", snap);
        }
        goto done;
    }
    pic_http_resp_init(&r, ep_on_body, &b);
    if (pic_http_get(net, url, headers, nh, &r, EP_PROBE_TIMEOUT, EP_PROBE_TIMEOUT, herr, sizeof herr) != 0) {
        if (got == 0) {
            pic_cred_scrub(herr, key);
        }
        if (was_valet && (snap = ep_status_unreachable(db, prev_json, "valet.status", herr))) {
            (void)pic_endpoint_status_note(name, "valet", snap);
        }
    } else if (r.status == 200 && !b.too_big && b.buf) {
        if ((snap = ep_valet_normalize(db, b.buf)) != NULL) {
            (void)pic_endpoint_status_note(name, "valet", snap);
        }
    } else if (r.status == 404 || r.status == 405) {
        /* Non-Valet server: ignore silently. */
    } else if (was_valet) {
        char why[200];
        (void)snprintf(why, sizeof why, "HTTP %d", r.status);
        if ((snap = ep_status_unreachable(db, prev_json, "valet.status", why))) {
            (void)pic_endpoint_status_note(name, "valet", snap);
        }
    }
done:
    if (got == 0) {
        pic_cred_wipe(key, sizeof key);
    }
    pic_cred_wipe(auth, sizeof auth);
    pic_net_free(net);
    free(snap);
    free(prev_json);
    free(b.buf);
    sqlite3_close(db);
    return 0;
}

typedef struct {
    const char *only;
    long long now;
    int force;
    char **names;
    size_t n;
} ep_probe_list;

static int ep_collect_probe(void *ctx, const pic_endpoint *e) {
    ep_probe_list *l = ctx;
    char **grown;
    if (l->only && strcmp(l->only, e->name) != 0) {
        return 0;
    }
    if (!l->force && e->status_ms > 0 && l->now - e->status_ms < EP_STATUS_FRESH_MS) {
        return 0;
    }
    grown = realloc(l->names, (l->n + 1) * sizeof *grown);
    if (!grown) {
        return 1;
    }
    l->names = grown;
    if ((l->names[l->n] = strdup(e->name))) {
        l->n++;
    }
    return 0;
}

int pic_endpoints_probe_all(const char *only, int no_prompt, int force) {
    ep_probe_list l = {only, ep_fetch_now_ms(), force, NULL, 0};
    int probed = 0;
    if (pic_offline()) {
        return 0;
    }
    if (pic_endpoints_each(ep_collect_probe, &l) != 0) {
        return -1;
    }
    for (size_t i = 0; i < l.n; i++) {
        if (pic_endpoint_probe_status(l.names[i], no_prompt, NULL, 0) == 0) {
            probed++;
        }
        free(l.names[i]);
    }
    free(l.names);
    return probed;
}

int pic_endpoint_add(const char *name, const char *url, const char *api, const char *ca_file, const char *user,
                     const char *key, const char *mgmt_key, int *count, char *err, size_t errcap) {
    char norm[PIC_ENDPOINT_URL_CAP], ca_norm[PIC_ENDPOINT_CA_CAP] = "", joined[PIC_CRED_KEY_CAP + 1];
    char mgmt_cred[PIC_CRED_PROVIDER_CAP] = "", mgmt_trim[PIC_CRED_KEY_CAP + 64] = "";
    const char *capi;
    int clear_ca = ca_file && (!*ca_file || strcmp(ca_file, "none") == 0);
    int clear_mgmt = mgmt_key && (!*mgmt_key || strcmp(mgmt_key, "none") == 0);
    *count = 0;
    if (pic_endpoint_name_check(name, err, errcap) != 0 || pic_endpoint_url_check(url, norm, sizeof norm, err, errcap) != 0 ||
        !(capi = pic_endpoint_api_check(api, err, errcap)) ||
        (!clear_ca && pic_endpoint_ca_check(ca_file, ca_norm, sizeof ca_norm, err, errcap) != 0)) {
        return -1;
    }
    if (mgmt_key && !clear_mgmt) {
        if (!pic_endpoint_is_loopback(norm)) {
            (void)snprintf(err, errcap, "--mgmt-key is allowed only for loopback endpoints (127.0.0.1, localhost, [::1])");
            return -1;
        }
        if (strlen(mgmt_key) >= sizeof mgmt_trim) {
            (void)snprintf(err, errcap, "the management key is longer than %d bytes", PIC_CRED_KEY_CAP - 1);
            return -1;
        }
        (void)pic_cred_trim(mgmt_key, mgmt_trim, sizeof mgmt_trim);
        if (pic_cred_check("the management key", mgmt_trim, err, errcap) != 0 ||
            pic_endpoint_mgmt_cred_name(name, mgmt_cred, sizeof mgmt_cred) != 0 ||
            pic_cred_prepare(err, errcap) != 0) {
            pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
            return -1;
        }
    }
    if (user && (!key || pic_endpoint_basic_check(user, key, err, errcap) != 0)) {
        pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
        if (!key) {
            (void)snprintf(err, errcap, "the password is empty");
        }
        return -1;
    }
    if (user) {
        (void)snprintf(joined, sizeof joined, "%s:%s", user, key);
        key = joined;
    }
    if (key && (user ? pic_cred_login_exact(name, key, err, errcap) : pic_cred_login(name, key, err, errcap)) != 0) {
        pic_cred_wipe(joined, sizeof joined);
        pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
        return -1;
    }
    pic_cred_wipe(joined, sizeof joined);
    {
        char prev_url[PIC_ENDPOINT_URL_CAP] = "";
        int existed = pic_endpoint_url(name, prev_url, sizeof prev_url);
        if (pic_endpoint_save(name, norm, capi, err, errcap) != 0) {
            pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
            return -1;
        }
        if ((clear_ca || ca_norm[0]) && pic_endpoint_ca_set(name, clear_ca ? NULL : ca_norm) != 0) {
            pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
            if (!existed) {
                (void)pic_endpoint_remove(name);
            }
            (void)snprintf(err, errcap, "cannot save the endpoint in ~/.pic/pic.sqlite");
            return -1;
        }
        if (key && pic_endpoint_basic_set(name, user) != 0) {
            pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
            if (!existed) {
                (void)pic_endpoint_remove(name);
            }
            (void)snprintf(err, errcap, "cannot save the endpoint in ~/.pic/pic.sqlite");
            return -1;
        }
        if (clear_mgmt) {
            (void)pic_endpoint_mgmt_clear(name);
        } else if (mgmt_key) {
            int mrc = pic_cred_login(mgmt_cred, mgmt_trim, err, errcap);
            pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
            if (mrc != 0) {
                if (!existed) {
                    (void)pic_endpoint_remove(name);
                }
                return -1;
            }
        }
    }
    pic_cred_wipe(mgmt_trim, sizeof mgmt_trim);
    return pic_endpoint_refresh(name, count, err, errcap) == 0 ? 0 : 1;
}

/* ---- the RPC commands ------------------------------------------------------ */

static int ep_done(pic_rpc_call *c, sqlite3_str *t) {
    char *res = sqlite3_str_finish(t);
    c->data = res ? strdup(res) : NULL;
    sqlite3_free(res);
    return c->data ? 0 : -1;
}

static int ep_row(void *ctx, const pic_endpoint *e) {
    sqlite3_str *t = ctx;
    if (sqlite3_str_length(t) > 14) {
        sqlite3_str_appendall(t, ",");
    }
    sqlite3_str_appendall(t, "{\"name\":");
    pic_rpc_quote(t, e->name);
    sqlite3_str_appendall(t, ",\"url\":");
    pic_rpc_quote(t, e->url);
    sqlite3_str_appendall(t, ",\"api\":");
    pic_rpc_quote(t, e->api ? e->api : PIC_ENDPOINT_API_DEFAULT);
    sqlite3_str_appendf(t, ",\"hasKey\":%s,\"models\":%s,\"fetchedAt\":", pic_cred_stored(e->name) ? "true" : "false",
                        e->models);
    if (e->fetched_ms) {
        sqlite3_str_appendf(t, "%lld", e->fetched_ms);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"error\":");
    if (e->error) {
        pic_rpc_quote(t, e->error);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendf(t, ",\"hasMgmtKey\":%s,\"mgmtKind\":", pic_endpoint_mgmt_stored(e->name) ? "true" : "false");
    if (e->mgmt_kind && *e->mgmt_kind) {
        pic_rpc_quote(t, e->mgmt_kind);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"statusAt\":");
    if (e->status_ms) {
        sqlite3_str_appendf(t, "%lld", e->status_ms);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"status\":");
    if (e->status_json && *e->status_json) {
        sqlite3_str_appendall(t, e->status_json);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, ",\"caFile\":");
    if (e->ca_file && *e->ca_file) {
        pic_rpc_quote(t, e->ca_file);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    sqlite3_str_appendall(t, "}");
    return 0;
}

/* get_endpoints: {"endpoints": [{name, url, api, hasKey, models: [{id, owned_by}], fetchedAt, error, caFile}]}. */
static int ep_get_answer(pic_rpc_call *c) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "{\"endpoints\":[");
    if (pic_endpoints_each(ep_row, t) != 0) {
        sqlite3_free(sqlite3_str_finish(t));
        (void)snprintf(c->err, sizeof c->err, "cannot read ~/.pic/pic.sqlite");
        return -1;
    }
    sqlite3_str_appendall(t, "]}");
    return ep_done(c, t);
}

/* {"name", "api", "count"} after a fetch that worked; an error otherwise. */
static int ep_counted(pic_rpc_call *c, const char *name, const char *api, int count) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "{\"name\":");
    pic_rpc_quote(t, name);
    sqlite3_str_appendall(t, ",\"api\":");
    pic_rpc_quote(t, api);
    sqlite3_str_appendf(t, ",\"count\":%d}", count);
    return ep_done(c, t);
}

/* 1 when JSON has PATH explicitly set to JSON null (not absent), else 0. */
static int ep_json_is_null(const char *json, const char *path) {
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

/* add_endpoint name url [api] [caFile] [key] [mgmtKey]: saved, then its list fetched. A failed
 * fetch keeps the endpoint and answers {"name", "api", "count": 0, "error"}. */
static int ep_add_answer(pic_rpc_call *c) {
    char *name = pic_rpc_text(c, "$.name"), *url = pic_rpc_text(c, "$.url"), *api = pic_rpc_text(c, "$.api"),
         *ca = pic_rpc_text(c, "$.caFile"), *key = pic_rpc_text(c, "$.key"), *user = pic_rpc_text(c, "$.user"),
         *pass = pic_rpc_text(c, "$.password"), *mgmt = pic_rpc_text(c, "$.mgmtKey");
    const char *capi = NULL, *ca_arg = ca ? ca : (ep_json_is_null(c->line, "$.caFile") ? "" : NULL);
    const char *mgmt_arg = mgmt ? mgmt : (ep_json_is_null(c->line, "$.mgmtKey") ? "" : NULL);
    int count = 0, rc = -1, got;
    if (!name || !url) {
        (void)snprintf(c->err, sizeof c->err, "add_endpoint needs name and url");
    } else if (user && *user && !(pass && *pass)) {
        (void)snprintf(c->err, sizeof c->err, "add_endpoint with a user needs its password");
    } else if (!(capi = pic_endpoint_api_check(api, c->err, sizeof c->err))) {
        rc = -1;
    } else if ((got = pic_endpoint_add(name, url, capi, ca_arg, user && *user ? user : NULL,
                                       user && *user ? pass : key && *key ? key : NULL, mgmt_arg, &count, c->err,
                                       sizeof c->err)) == 0) {
        rc = ep_counted(c, name, capi, count);
    } else if (got == 1) {
        sqlite3_str *t = sqlite3_str_new(NULL);
        sqlite3_str_appendall(t, "{\"name\":");
        pic_rpc_quote(t, name);
        sqlite3_str_appendall(t, ",\"api\":");
        pic_rpc_quote(t, capi);
        sqlite3_str_appendall(t, ",\"count\":0,\"error\":");
        pic_rpc_quote(t, c->err);
        sqlite3_str_appendall(t, "}");
        c->err[0] = '\0';
        rc = ep_done(c, t);
    }
    if (key) {
        pic_cred_wipe(key, strlen(key));
    }
    if (pass) {
        pic_cred_wipe(pass, strlen(pass));
    }
    if (mgmt) {
        pic_cred_wipe(mgmt, strlen(mgmt));
    }
    free(name);
    free(url);
    free(api);
    free(ca);
    free(key);
    free(user);
    free(pass);
    free(mgmt);
    return rc;
}

/* remove_endpoint name: {"removed": true|false}; its stored key goes with it. */
static int ep_remove_answer(pic_rpc_call *c) {
    char *name = pic_rpc_text(c, "$.name");
    int named = name != NULL, r = named ? pic_endpoint_remove(name) : -1;
    free(name);
    if (r < 0) {
        (void)snprintf(c->err, sizeof c->err, named ? "cannot remove the endpoint from ~/.pic/pic.sqlite"
                                                    : "remove_endpoint needs name");
        return -1;
    }
    c->data = strdup(r ? "{\"removed\":true}" : "{\"removed\":false}");
    return c->data ? 0 : -1;
}

typedef struct {
    char **names;
    size_t n;
} ep_names;

static int ep_collect(void *ctx, const pic_endpoint *e) {
    ep_names *l = ctx;
    char **grown = realloc(l->names, (l->n + 1) * sizeof *grown);
    if (!grown) {
        return 1;
    }
    l->names = grown;
    if ((l->names[l->n] = strdup(e->name))) {
        l->n++;
    }
    return 0;
}

/* refresh_endpoints [name]: each (or that) endpoint's list fetched again; {"endpoints":
 * [{name, api, count, error}]}, error null for each that worked. */
static int ep_refresh_answer(pic_rpc_call *c) {
    char *name = pic_rpc_text(c, "$.name");
    ep_names l = {NULL, 0};
    sqlite3_str *t;
    if (name) {
        (void)ep_collect(&l, &(pic_endpoint){.name = name});
    } else {
        (void)pic_endpoints_each(ep_collect, &l);
    }
    free(name);
    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "{\"endpoints\":[");
    for (size_t i = 0; i < l.n; i++) {
        char err[PIC_ERR_CAP], api[PIC_ENDPOINT_API_CAP];
        int has_api = pic_endpoint_api(l.names[i], api, sizeof api);
        int count = 0, rc = pic_endpoint_refresh(l.names[i], &count, err, sizeof err);
        sqlite3_str_appendall(t, i ? ",{\"name\":" : "{\"name\":");
        pic_rpc_quote(t, l.names[i]);
        sqlite3_str_appendall(t, ",\"api\":");
        if (has_api) {
            pic_rpc_quote(t, api);
        } else {
            sqlite3_str_appendall(t, "null");
        }
        sqlite3_str_appendf(t, ",\"count\":%d,\"error\":", count);
        if (rc == 0) {
            sqlite3_str_appendall(t, "null");
        } else {
            pic_rpc_quote(t, err);
        }
        sqlite3_str_appendall(t, "}");
        free(l.names[i]);
    }
    free(l.names);
    sqlite3_str_appendall(t, "]}");
    return ep_done(c, t);
}

#define EP_FLAGS (PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE)
const pic_rpc_command pic_get_endpoints_rpc = {"get_endpoints", "the saved model endpoints and their lists", EP_FLAGS,
                                               ep_get_answer};
const pic_rpc_command pic_add_endpoint_rpc = {"add_endpoint", "save a model endpoint and fetch its list", EP_FLAGS,
                                              ep_add_answer};
const pic_rpc_command pic_remove_endpoint_rpc = {"remove_endpoint", "forget a model endpoint and its key", EP_FLAGS,
                                                 ep_remove_answer};
const pic_rpc_command pic_refresh_endpoints_rpc = {"refresh_endpoints", "fetch the endpoints' lists again", EP_FLAGS,
                                                   ep_refresh_answer};
