/* Messages API stream decoder. Event order enforced:
 *   message_start (content_block_start delta* content_block_stop)* message_delta* message_stop
 * with ping allowed anywhere and an error event ending the stream. Each block
 * is rebuilt from its content_block_start object with the streamed fields set,
 * so block types and fields pic does not interpret are kept for replay. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1 /* strdup and the rest of POSIX under -std=c11 on glibc */
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anthropic.h"
#include "stripctl.h"

static int an_fail(pic_anthropic *d, const char *fmt, ...) {
    va_list ap;
    if (d->state != -1) {
        va_start(ap, fmt);
        (void)vsnprintf(d->err, sizeof d->err, fmt, ap);
        va_end(ap);
        d->state = -1;
    }
    return -1;
}

static int an_buf_add(pic_anthropic *d, pic_buf *b, const char *s, size_t n) {
    if (n > PIC_MESSAGE_CAP - d->total) {
        return an_fail(d, "assistant message exceeds %u bytes", PIC_MESSAGE_CAP);
    }
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        char *p;
        while (cap < b->len + n + 1) {
            cap *= 2;
        }
        p = realloc(b->buf, cap);
        if (!p) {
            return an_fail(d, "out of memory");
        }
        b->buf = p;
        b->cap = cap;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
    d->total += n;
    return 0;
}

static void buf_reset(pic_anthropic *d, pic_buf *b) {
    d->total -= b->len;
    b->len = 0;
    if (b->buf) {
        b->buf[0] = '\0';
    }
}

static char *an_dup_n(const char *s, size_t n) {
    char *p = malloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = '\0';
    }
    return p;
}

/* Runs one SELECT with nargs text arguments; *out gets column 0 (NULL for SQL
 * NULL). Returns 0, or -1 on malformed JSON or another SQLite error. */
static int an_sql_text(pic_anthropic *d, sqlite3_stmt *cached, const char *sql, char **out, int nargs, ...) {
    sqlite3_stmt *st = cached;
    va_list ap;
    int rc;
    *out = NULL;
    if (!st && sqlite3_prepare_v2(d->db, sql, -1, &st, NULL) != SQLITE_OK) {
        return an_fail(d, "json: %s", sqlite3_errmsg(d->db));
    }
    va_start(ap, nargs);
    for (int i = 1; i <= nargs; i++) {
        const char *s = va_arg(ap, const char *);
        size_t n = va_arg(ap, size_t);
        (void)sqlite3_bind_text(st, i, s, (int)n, SQLITE_STATIC);
    }
    va_end(ap);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) {
        *out = an_dup_n((const char *)sqlite3_column_text(st, 0), (size_t)sqlite3_column_bytes(st, 0));
        if (!*out) {
            rc = SQLITE_NOMEM;
        }
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        an_fail(d, "malformed event JSON");
    }
    (void)sqlite3_reset(st);
    (void)sqlite3_clear_bindings(st);
    if (!cached) {
        sqlite3_finalize(st);
    }
    return d->state == -1 ? -1 : 0;
}

/* json_extract(data, path). */
static int get(pic_anthropic *d, const char *data, size_t len, const char *path, char **out) {
    return an_sql_text(d, d->get, NULL, out, 2, data, len, path, strlen(path));
}

/* A required string field: missing or non-string fails the stream. */
static int need(pic_anthropic *d, const char *data, size_t len, const char *path, char **out) {
    if (get(d, data, len, path, out) != 0) {
        return -1;
    }
    return *out ? 0 : an_fail(d, "event is missing %s", path);
}

int pic_anthropic_init(pic_anthropic *d, sqlite3 *db) {
    memset(d, 0, sizeof *d);
    d->db = db;
    d->open = -1;
    if (sqlite3_prepare_v2(db, "SELECT json_extract(?1, ?2)", -1, &d->get, NULL) != SQLITE_OK) {
        return -1;
    }
    return 0;
}

static void message_free(pic_message *m) {
    free(m->id);
    free(m->model);
    free(m->stop_reason);
    free(m->usage);
    free(m->content);
    free(m->error);
    memset(m, 0, sizeof *m);
}

void pic_anthropic_free(pic_anthropic *d) {
    sqlite3_finalize(d->get);
    free(d->block);
    free(d->block_type);
    free(d->text.buf);
    free(d->extra.buf);
    free(d->content.buf);
    message_free(&d->msg);
    memset(d, 0, sizeof *d);
}

/* Parses $.index and checks it is the expected block. */
static int check_index(pic_anthropic *d, const char *data, size_t len, int want) {
    char *s = NULL, *end;
    long v;
    if (need(d, data, len, "$.index", &s) != 0) {
        return -1;
    }
    v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0' || v != want) {
        free(s);
        return an_fail(d, "content block index out of order (want %d)", want);
    }
    free(s);
    return 0;
}

static int an_block_start(pic_anthropic *d, const char *data, size_t len) {
    char *kind = NULL, *init = NULL;
    int rc;
    if (d->state != 1 || d->open != -1) {
        return an_fail(d, "content_block_start out of order");
    }
    if (check_index(d, data, len, d->blocks) != 0 ||
        an_sql_text(d, NULL, "SELECT CASE json_type(?1, '$.content_block') WHEN 'object' THEN json_extract(?1, '$.content_block') END",
                 &d->block, 1, data, len) != 0) {
        return -1;
    }
    if (!d->block) {
        return an_fail(d, "content_block_start has no content_block object");
    }
    if (need(d, d->block, strlen(d->block), "$.type", &d->block_type) != 0) {
        return -1;
    }
    /* Streamed fields start from whatever the start event carried. */
    kind = d->block_type;
    if (strcmp(kind, "text") == 0 || strcmp(kind, "thinking") == 0) {
        if (get(d, d->block, strlen(d->block), strcmp(kind, "text") == 0 ? "$.text" : "$.thinking", &init) != 0) {
            return -1;
        }
        rc = init ? an_buf_add(d, &d->text, init, strlen(init)) : 0;
        free(init);
        if (rc != 0) {
            return -1;
        }
    }
    if (strcmp(kind, "thinking") == 0) {
        if (get(d, d->block, strlen(d->block), "$.signature", &init) != 0) {
            return -1;
        }
        rc = init ? an_buf_add(d, &d->extra, init, strlen(init)) : 0;
        free(init);
        if (rc != 0) {
            return -1;
        }
    }
    d->open = d->blocks;
    d->extra_is_input = 0;
    return 0;
}

static int block_delta(pic_anthropic *d, const char *data, size_t len) {
    char *kind = NULL, *piece = NULL;
    const char *want_block, *field;
    pic_buf *into;
    int rc;
    if (d->state != 1 || d->open == -1) {
        return an_fail(d, "content_block_delta outside a block");
    }
    if (check_index(d, data, len, d->open) != 0 || need(d, data, len, "$.delta.type", &kind) != 0) {
        free(kind);
        return -1;
    }
    if (strcmp(kind, "text_delta") == 0) {
        want_block = "text", field = "$.delta.text", into = &d->text;
    } else if (strcmp(kind, "thinking_delta") == 0) {
        want_block = "thinking", field = "$.delta.thinking", into = &d->text;
    } else if (strcmp(kind, "signature_delta") == 0) {
        want_block = "thinking", field = "$.delta.signature", into = &d->extra;
    } else if (strcmp(kind, "citations_delta") == 0) { /* a text block's sources, kept for replay */
        want_block = "text", field = "$.delta.citation", into = &d->extra;
        if (d->extra.len > 0 && an_buf_add(d, &d->extra, ",", 1) != 0) {
            free(kind);
            return -1;
        }
    } else if (strcmp(kind, "input_json_delta") == 0) {
        want_block = NULL, field = "$.delta.partial_json", into = &d->extra;
        d->extra_is_input = 1;
    } else {
        rc = an_fail(d, "unsupported delta type %.40s", kind);
        free(kind);
        return rc;
    }
    free(kind);
    if (want_block && strcmp(d->block_type, want_block) != 0) {
        return an_fail(d, "delta does not match %.40s block", d->block_type);
    }
    if (!want_block && strcmp(d->block_type, "text") == 0) {
        return an_fail(d, "input_json_delta in a text block");
    }
    if (need(d, data, len, field, &piece) != 0) {
        return -1;
    }
    if (d->on_delta && into == &d->text) {
        d->on_delta(d->delta_ctx, strcmp(d->block_type, "thinking") == 0, piece, strlen(piece));
    }
    rc = an_buf_add(d, into, piece, strlen(piece));
    free(piece);
    return rc;
}

static int block_stop(pic_anthropic *d, const char *data, size_t len) {
    const char *b = d->block, *t = d->text.buf ? d->text.buf : "", *x = d->extra.buf ? d->extra.buf : "";
    char *final = NULL;
    int rc;
    if (d->state != 1 || d->open == -1) {
        return an_fail(d, "content_block_stop outside a block");
    }
    if (check_index(d, data, len, d->open) != 0) {
        return -1;
    }
    if (strcmp(d->block_type, "text") == 0) {
        rc = x[0] ? an_sql_text(d, NULL, "SELECT json_set(?1, '$.text', ?2, '$.citations', json('[' || ?3 || ']'))", &final, 3, b,
                                strlen(b), t, d->text.len, x, d->extra.len)
                  : an_sql_text(d, NULL, "SELECT json_set(?1, '$.text', ?2)", &final, 2, b, strlen(b), t, d->text.len);
    } else if (strcmp(d->block_type, "thinking") == 0) {
        rc = an_sql_text(d, NULL, "SELECT json_set(?1, '$.thinking', ?2, '$.signature', ?3)", &final, 3, b, strlen(b), t,
                      d->text.len, x, d->extra.len);
    } else if (d->extra_is_input) {
        /* Input that is not valid JSON (a stream cut by max_tokens) is kept as
         * a string under a marker key, so the tool rejects it and the history
         * still replays as valid JSON. */
        rc = an_sql_text(d, NULL,
                      "SELECT json_set(?1, '$.input', CASE WHEN json_valid(?2) THEN json(?2) "
                      "ELSE json_object('pic_invalid_input', ?2) END)",
                      &final, 2, b, strlen(b), x, d->extra.len);
    } else {
        rc = an_sql_text(d, NULL, "SELECT json(?1)", &final, 1, b, strlen(b));
    }
    if (rc != 0) {
        free(final);
        return -1;
    }
    if (!final) {
        return an_fail(d, "could not rebuild content block");
    }
    rc = (d->blocks > 0 ? an_buf_add(d, &d->content, ",", 1) : 0) || an_buf_add(d, &d->content, final, strlen(final));
    free(final);
    if (rc != 0) {
        return -1;
    }
    free(d->block);
    free(d->block_type);
    d->block = d->block_type = NULL;
    buf_reset(d, &d->text);
    buf_reset(d, &d->extra);
    d->open = -1;
    d->blocks++;
    return 0;
}

static int an_message_start(pic_anthropic *d, const char *data, size_t len) {
    if (d->state != 0) {
        return an_fail(d, "message_start out of order");
    }
    if (need(d, data, len, "$.message.id", &d->msg.id) != 0 || get(d, data, len, "$.message.model", &d->msg.model) != 0 ||
        an_sql_text(d, NULL, "SELECT CASE json_type(?1, '$.message.usage') WHEN 'object' THEN json_extract(?1, '$.message.usage') END",
                 &d->msg.usage, 1, data, len) != 0) {
        return -1;
    }
    d->state = 1;
    return an_buf_add(d, &d->content, "[", 1);
}

static int message_delta(pic_anthropic *d, const char *data, size_t len) {
    char *reason = NULL, *usage = NULL;
    if (d->state != 1 || d->open != -1) {
        return an_fail(d, "message_delta out of order");
    }
    if (get(d, data, len, "$.delta.stop_reason", &reason) != 0) {
        return -1;
    }
    if (reason) {
        free(d->msg.stop_reason);
        d->msg.stop_reason = reason;
    }
    if (an_sql_text(d, NULL,
                 "SELECT CASE json_type(?1, '$.usage') WHEN 'object' "
                 "THEN json_patch(coalesce(?2, '{}'), json_extract(?1, '$.usage')) END",
                 &usage, 2, data, len, d->msg.usage, d->msg.usage ? strlen(d->msg.usage) : (size_t)0) != 0) {
        return -1;
    }
    if (usage) {
        free(d->msg.usage);
        d->msg.usage = usage;
    }
    return 0;
}

static int stream_error(pic_anthropic *d, const char *data, size_t len) {
    char *type = NULL, *message = NULL, *no_retry = NULL;
    size_t n;
    if (get(d, data, len, "$.error.type", &type) != 0 || get(d, data, len, "$.error.message", &message) != 0 ||
        an_sql_text(d, NULL, "SELECT CASE WHEN json_type(?1,'$.error.retryable')='false' THEN 'x' END", &no_retry, 1, data,
                    len) != 0) {
        free(type);
        free(message);
        free(no_retry);
        return -1;
    }
    d->msg.final_error = no_retry != NULL;
    free(no_retry);
    n = strlen(type ? type : "error") + strlen(message ? message : "") + 3;
    d->msg.error = malloc(n);
    if (d->msg.error) {
        (void)snprintf(d->msg.error, n, "%s: %s", type ? type : "error", message ? message : "");
    }
    free(type);
    free(message);
    d->state = 2;
    return d->msg.error ? 0 : an_fail(d, "out of memory");
}

int pic_anthropic_event(void *ctx, const char *event, const char *data, size_t len) {
    pic_anthropic *d = ctx;
    char *type = NULL;
    int rc;
    if (d->state == -1) {
        return -1;
    }
    if (d->state == 2) {
        return an_fail(d, "event after the message ended");
    }
    if (need(d, data, len, "$.type", &type) != 0) {
        return -1;
    }
    if (strcmp(event, "message") != 0 && strcmp(event, type) != 0) {
        rc = an_fail(d, "event %.40s carries type %.40s", event, type);
    } else if (strcmp(type, "ping") == 0) {
        rc = 0;
    } else if (strcmp(type, "message_start") == 0) {
        rc = an_message_start(d, data, len);
    } else if (strcmp(type, "content_block_start") == 0) {
        rc = an_block_start(d, data, len);
    } else if (strcmp(type, "content_block_delta") == 0) {
        rc = block_delta(d, data, len);
    } else if (strcmp(type, "content_block_stop") == 0) {
        rc = block_stop(d, data, len);
    } else if (strcmp(type, "message_delta") == 0) {
        rc = message_delta(d, data, len);
    } else if (strcmp(type, "message_stop") == 0) {
        if (d->state != 1 || d->open != -1) {
            rc = an_fail(d, "message_stop out of order");
        } else if ((rc = an_buf_add(d, &d->content, "]", 1)) == 0) {
            d->msg.content = d->content.buf;
            d->content.buf = NULL;
            d->content.len = d->content.cap = 0;
            d->state = 2;
        }
    } else if (strcmp(type, "error") == 0) {
        rc = stream_error(d, data, len);
    } else {
        rc = 0; /* new event types are allowed by the API's versioning policy */
    }
    free(type);
    return rc;
}

int pic_anthropic_finish(pic_anthropic *d) {
    if (d->state == 2) {
        return 0;
    }
    return an_fail(d, "stream ended before message_stop");
}

char *pic_anthropic_neutral(sqlite3 *db, const char *native) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    (void)pic_strip_register(db); /* a search's titles and queries come from the open web */
    if (sqlite3_prepare_v2(
            db,
            "SELECT coalesce(json_group_array(json(x)), '[]') FROM (SELECT CASE json_extract(value,'$.type')"
            " WHEN 'text' THEN json_object('type','text','text',json_extract(value,'$.text'))"
            " WHEN 'thinking' THEN json_object('type','thinking','thinking',coalesce(json_extract(value,'$.thinking'),''),"
            "   'signature',json_extract(value,'$.signature'))"
            " WHEN 'redacted_thinking' THEN json_object('type','thinking','thinking','','signature',"
            "   json_extract(value,'$.data'),'redacted',json('true'))"
            " WHEN 'server_tool_use' THEN CASE WHEN json_extract(value,'$.name') = 'web_search' THEN json_object('type','text',"
            "   'text','Searched the web for: ' || pic_strip(coalesce(json_extract(value,'$.input.query'),'')) || char(10)) END"
            " WHEN 'web_search_tool_result' THEN json_object('type','text','text',CASE json_type(value,'$.content')"
            "   WHEN 'array' THEN 'Sources:' || coalesce((SELECT group_concat(char(10) || (r.key + 1) || '. ' ||"
            "     pic_strip(coalesce(json_extract(r.value,'$.title'),'')) || char(10) || '   ' ||"
            "     pic_strip(coalesce(json_extract(r.value,'$.url'),'')), '')"
            "     FROM json_each(o.value,'$.content') r), '') || char(10,10)"
            "   ELSE 'The search failed: ' || pic_strip(coalesce(json_extract(value,'$.content.error_code'),'an error')) END)"
            " WHEN 'tool_use' THEN json_object('type','toolCall','id',coalesce(json_extract(value,'$.id'),''),"
            "   'name',coalesce(json_extract(value,'$.name'),''),'arguments',"
            "   CASE json_type(value,'$.input') WHEN 'object' THEN json(json_extract(value,'$.input'))"
            "   ELSE json_object('pic_invalid_input', json_extract(value,'$.input')) END)"
            " END AS x FROM json_each(?1) o ORDER BY o.key) WHERE x IS NOT NULL",
            -1, &q, NULL) != SQLITE_OK) {
        return NULL;
    }
    sqlite3_bind_text(q, 1, native, -1, SQLITE_STATIC);
    if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
        const char *t = (const char *)sqlite3_column_text(q, 0);
        out = malloc(strlen(t) + 1);
        if (out) {
            memcpy(out, t, strlen(t) + 1);
        }
    }
    sqlite3_finalize(q);
    return out;
}

const char *pic_anthropic_cache_control(int long_ttl) {
    return long_ttl ? "{\"type\":\"ephemeral\",\"ttl\":\"1h\"}" : "{\"type\":\"ephemeral\"}";
}
