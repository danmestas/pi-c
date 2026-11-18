/* The durable agent loop. Every state change is one short transaction; no
 * transaction is ever open while the provider or a tool is running. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pic.h"

static int sql_fail(pic_store *s) {
    (void)snprintf(s->err, sizeof s->err, "sql: %s", sqlite3_errmsg(s->db));
    return -1;
}

/* Runs one parameterized statement: 'i' binds an int64, 't' binds text. */
static int run_stmt(pic_store *s, const char *sql, const char *types, ...) {
    sqlite3_stmt *q = NULL;
    va_list ap;
    int rc;
    if (sqlite3_prepare_v2(s->db, sql, -1, &q, NULL) != SQLITE_OK) {
        return sql_fail(s);
    }
    va_start(ap, types);
    for (int i = 0; types[i]; i++) {
        if (types[i] == 'i') {
            sqlite3_bind_int64(q, i + 1, va_arg(ap, sqlite3_int64));
        } else {
            sqlite3_bind_text(q, i + 1, va_arg(ap, const char *), -1, SQLITE_TRANSIENT);
        }
    }
    va_end(ap);
    rc = sqlite3_step(q);
    sqlite3_finalize(q);
    return rc == SQLITE_DONE || rc == SQLITE_ROW ? 0 : sql_fail(s);
}

/* Reads the first column of the first row into *out (0 when NULL or no row). */
static int query_int(pic_store *s, const char *sql, sqlite3_int64 arg, sqlite3_int64 *out) {
    sqlite3_stmt *q = NULL;
    int step;
    *out = 0;
    if (sqlite3_prepare_v2(s->db, sql, -1, &q, NULL) != SQLITE_OK) {
        return sql_fail(s);
    }
    if (sqlite3_bind_parameter_count(q) > 0) {
        sqlite3_bind_int64(q, 1, arg);
    }
    step = sqlite3_step(q);
    if (step == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
        *out = sqlite3_column_int64(q, 0);
    }
    sqlite3_finalize(q);
    return step == SQLITE_ROW || step == SQLITE_DONE ? 0 : sql_fail(s);
}

static int append_entry(pic_store *s, sqlite3_int64 submission, const char *kind, const char *body) {
    return run_stmt(s, "INSERT INTO pic_entry(submission_id,kind,body) VALUES(?,?,?)", "itt", submission,
                    kind, body);
}

static int append_result(pic_store *s, sqlite3_int64 submission, const char *body, sqlite3_int64 effect) {
    return run_stmt(s, "INSERT INTO pic_entry(submission_id,kind,body,effect_id) VALUES(?,'tool_result',?,?)",
                    "iti", submission, body, effect);
}

/* Admission is idempotent per request key: a retry finds the original. */
int pic_submit(pic_store *s, const char *request_key, const char *content, int *duplicate) {
    sqlite3_stmt *q = NULL;
    *duplicate = 0;
    if (pic_begin(s) != 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(s->db, "SELECT content FROM pic_submission WHERE request_key=?", -1, &q, NULL) !=
        SQLITE_OK) {
        int rc = sql_fail(s);
        pic_rollback(s);
        return rc;
    }
    sqlite3_bind_text(q, 1, request_key, -1, SQLITE_STATIC);
    if (sqlite3_step(q) == SQLITE_ROW) {
        const char *existing = (const char *)sqlite3_column_text(q, 0);
        int same = existing && strcmp(existing, content) == 0;
        sqlite3_finalize(q);
        pic_rollback(s);
        if (!same) {
            (void)snprintf(s->err, sizeof s->err, "request key already used with different content");
            return -1;
        }
        *duplicate = 1;
        return 0;
    }
    sqlite3_finalize(q);
    if (run_stmt(s, "INSERT INTO pic_submission(request_key,content,status) VALUES(?,?,'admitted')", "tt",
                 request_key, content) != 0 ||
        append_entry(s, sqlite3_last_insert_rowid(s->db), "user", content) != 0 || pic_commit(s) != 0) {
        pic_rollback(s);
        return -1;
    }
    pic_fault("after-admit");
    return 0;
}

/* A started replay-unsafe effect may or may not have happened: record that and
 * never run it again. A started replay-safe effect is simply run again. */
int pic_recover(pic_store *s) {
    static const char note[] = "error: outcome unknown (interrupted before its result was recorded); not re-run";
    sqlite3_stmt *q = NULL;
    int rc = 0;
    if (pic_begin(s) != 0) {
        return -1;
    }
    if (pic_exec(s, "UPDATE pic_effect SET state='intent' WHERE state='started' AND replay_safe=1") != 0) {
        pic_rollback(s);
        return -1;
    }
    if (sqlite3_prepare_v2(s->db,
                           "SELECT f.id, e.submission_id FROM pic_effect f JOIN pic_entry e ON e.seq=f.entry_seq"
                           " WHERE f.state='started' AND f.replay_safe=0 ORDER BY f.id",
                           -1, &q, NULL) != SQLITE_OK) {
        rc = sql_fail(s);
        pic_rollback(s);
        return rc;
    }
    while (rc == 0 && sqlite3_step(q) == SQLITE_ROW) {
        sqlite3_int64 effect = sqlite3_column_int64(q, 0);
        sqlite3_int64 submission = sqlite3_column_int64(q, 1);
        if (run_stmt(s, "UPDATE pic_effect SET state='unknown', result=? WHERE id=?", "ti", note, effect) != 0 ||
            append_result(s, submission, note, effect) != 0) {
            rc = -1;
        }
    }
    sqlite3_finalize(q);
    if (rc != 0 || pic_commit(s) != 0) {
        pic_rollback(s);
        return -1;
    }
    return 0;
}

/* Commit "started" (from inside the tool, just before its first external
 * effect), act outside any transaction, then commit the result and its
 * transcript entry together. */
typedef struct {
    pic_store *s;
    sqlite3_int64 effect;
    int started;
} started_ctx;

static int commit_started(void *p) {
    started_ctx *c = p;
    if (pic_begin(c->s) != 0 ||
        run_stmt(c->s, "UPDATE pic_effect SET state='started' WHERE id=? AND state='intent'", "i", c->effect) != 0 ||
        sqlite3_changes(c->s->db) != 1 || pic_commit(c->s) != 0) {
        pic_rollback(c->s);
        return -1;
    }
    c->started = 1;
    pic_fault("after-started");
    return 0;
}

static int run_effect(pic_store *s, const char *workspace, int exec_seconds, sqlite3_int64 effect,
                      sqlite3_int64 submission, const char *tool, const char *args) {
    started_ctx ctx = {s, effect, 0};
    pic_tool_hooks hooks = {exec_seconds, commit_started, &ctx};
    char *result = pic_tool_run(workspace, tool, args, &hooks);
    int failed;
    if (!result) {
        if (ctx.started) {
            (void)snprintf(s->err, sizeof s->err, "lost the result of %s; recovery will settle it", tool);
        } else if (!s->err[0]) {
            (void)snprintf(s->err, sizeof s->err, "could not record the start of %s", tool);
        }
        return -1;
    }
    pic_fault("after-exec");
    failed = pic_begin(s) != 0 ||
             run_stmt(s, "UPDATE pic_effect SET state='done', result=? WHERE id=? AND state='started'", "ti",
                      result, effect) != 0 ||
             sqlite3_changes(s->db) != 1 || append_result(s, submission, result, effect) != 0 ||
             pic_commit(s) != 0;
    free(result);
    if (failed) {
        pic_rollback(s);
        return -1;
    }
    pic_fault("after-result");
    return 0;
}

/* Returns 1 when no effect is pending, 0 after running one, -1 on error. */
static int run_pending_effect(pic_store *s, const char *workspace, int exec_seconds, sqlite3_int64 submission) {
    sqlite3_stmt *q = NULL;
    sqlite3_int64 effect = 0;
    char *tool = NULL, *args = NULL;
    int rc, step;
    if (sqlite3_prepare_v2(s->db,
                           "SELECT f.id, f.tool, f.args FROM pic_effect f JOIN pic_entry e ON e.seq=f.entry_seq"
                           " WHERE e.submission_id=? AND f.state='intent' ORDER BY f.id LIMIT 1",
                           -1, &q, NULL) != SQLITE_OK) {
        return sql_fail(s);
    }
    sqlite3_bind_int64(q, 1, submission);
    step = sqlite3_step(q);
    if (step == SQLITE_ROW) {
        effect = sqlite3_column_int64(q, 0);
        tool = strdup((const char *)sqlite3_column_text(q, 1));
        args = strdup((const char *)sqlite3_column_text(q, 2));
        rc = tool && args ? 0 : -1;
    } else {
        rc = step == SQLITE_DONE ? 1 : sql_fail(s); /* an error is never "nothing to do" */
    }
    sqlite3_finalize(q);
    if (rc == 0) {
        rc = run_effect(s, workspace, exec_seconds, effect, submission, tool, args);
    }
    free(tool);
    free(args);
    return rc;
}

/* Asks the provider for the next turn and records its reply durably. */
static int generate(pic_store *s, const char *script, sqlite3_int64 submission) {
    sqlite3_int64 turn = 0;
    pic_reply reply;
    int failed;
    if (query_int(s, "SELECT count(*) FROM pic_entry WHERE submission_id=? AND kind IN ('assistant','answer')",
                  submission, &turn) != 0) {
        return -1;
    }
    if (pic_provider_reply(script, turn, &reply, s->err, sizeof s->err) != 0) {
        return -1;
    }
    if (pic_begin(s) != 0) {
        pic_reply_free(&reply);
        return -1;
    }
    if (reply.kind == PIC_REPLY_TEXT) {
        failed = append_entry(s, submission, "answer", reply.args) != 0 ||
                 run_stmt(s, "UPDATE pic_submission SET status='answered' WHERE id=?", "i", submission) != 0 ||
                 pic_commit(s) != 0;
    } else {
        char *call = sqlite3_mprintf("%s %s", reply.tool, reply.args);
        failed = !call || append_entry(s, submission, "assistant", call) != 0 ||
                 run_stmt(s, "INSERT INTO pic_effect(entry_seq,tool,args,replay_safe,state) VALUES(?,?,?,?,'intent')",
                          "itti", sqlite3_last_insert_rowid(s->db), reply.tool, reply.args,
                          (sqlite3_int64)pic_tool_replay_safe(reply.tool)) != 0 ||
                 pic_commit(s) != 0;
        sqlite3_free(call);
    }
    if (failed) {
        pic_rollback(s);
    } else {
        pic_fault(reply.kind == PIC_REPLY_TEXT ? "after-answer" : "after-assistant");
    }
    pic_reply_free(&reply);
    return failed ? -1 : 0;
}

/* Drives every admitted submission, oldest first, until each is answered. */
int pic_run(pic_store *s, const char *workspace, const char *script, int exec_seconds) {
    for (;;) {
        sqlite3_int64 submission = 0;
        int rc;
        if (query_int(s, "SELECT min(id) FROM pic_submission WHERE status='admitted'", 0, &submission) != 0) {
            return -1;
        }
        if (submission == 0) {
            return 0;
        }
        rc = run_pending_effect(s, workspace, exec_seconds, submission);
        if (rc == 1) {
            rc = generate(s, script, submission);
        }
        if (rc != 0) {
            return -1;
        }
    }
}

/* Canonical journal listing for tests and inspection. */
int pic_dump(pic_store *s) {
    static const char *const queries[] = {
        "SELECT 'submission', id, request_key, status, content FROM pic_submission ORDER BY id",
        "SELECT 'entry', seq, submission_id, kind || coalesce(' effect=' || effect_id, ''), body FROM pic_entry ORDER BY seq",
        "SELECT 'effect', id, entry_seq, tool || ' ' || state || ' safe=' || replay_safe, coalesce(result,'') FROM pic_effect ORDER BY id",
    };
    for (size_t i = 0; i < sizeof queries / sizeof queries[0]; i++) {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(s->db, queries[i], -1, &q, NULL) != SQLITE_OK) {
            return sql_fail(s);
        }
        while (sqlite3_step(q) == SQLITE_ROW) {
            printf("%s %lld %s %s | %s\n", (const char *)sqlite3_column_text(q, 0),
                   (long long)sqlite3_column_int64(q, 1), (const char *)sqlite3_column_text(q, 2),
                   (const char *)sqlite3_column_text(q, 3), (const char *)sqlite3_column_text(q, 4));
        }
        sqlite3_finalize(q);
    }
    return 0;
}
