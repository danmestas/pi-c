/* Live events while pic runs: Pi's JSON mode shapes, or streamed text. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "events.h"
#include "hooks.h"
#include "net.h"
#include "pic.h"

static pthread_mutex_t ev_mu = PTHREAD_MUTEX_INITIALIZER;
static pic_events *ev_active;

void pic_events_set_active(pic_events *e) {
    pic_main_thread_ensure();
    pthread_mutex_lock(&ev_mu);
    ev_active = e;
    pthread_mutex_unlock(&ev_mu);
}

pic_events *pic_events_get_active(void) {
    pic_events *e;
    pthread_mutex_lock(&ev_mu);
    e = ev_active;
    pthread_mutex_unlock(&ev_mu);
    return e;
}

int pic_events_is_main_thread(void) { return pic_is_main_thread(); }

void pic_events_init(pic_events *e, FILE *out, FILE *notes, int json, int stream) {
    memset(e, 0, sizeof *e);
    e->out = out;
    e->notes = notes;
    e->json = json;
    e->stream = stream;
    e->block = -1;
}

typedef struct {
    FILE *f;
    char *buf;
    size_t len;
    int mem;
} ev_line_buf;

static FILE *ev_begin(pic_events *e, ev_line_buf *l) {
    l->buf = NULL;
    l->len = 0;
    l->mem = 0;
    if (e->emit) {
        l->f = open_memstream(&l->buf, &l->len);
        if (l->f) {
            l->mem = 1;
            return l->f;
        }
    }
    l->f = e->out;
    return l->f;
}

static void ev_end(pic_events *e, ev_line_buf *l) {
    if (l->mem) {
        fclose(l->f);
        if (l->buf) {
            e->emit(e->emit_ctx, l->buf);
            if (e->out) {
                (void)fwrite(l->buf, 1, l->len, e->out);
                fputc('\n', e->out);
                fflush(e->out);
            }
            free(l->buf);
        }
        return;
    }
    if (e->out) {
        fputc('\n', e->out);
        fflush(e->out);
    }
}

/* A JSON string: quotes, backslashes and control characters escaped; other
 * bytes, UTF-8 included, pass through. */
static void jstr(FILE *f, const char *s, size_t n) {
    static const char hex[] = "0123456789abcdef";
    fputc('"', f);
    for (size_t i = 0; s && i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            fputc('\\', f);
            fputc(c, f);
        } else if (c == '\n') {
            fputs("\\n", f);
        } else if (c == '\r') {
            fputs("\\r", f);
        } else if (c == '\t') {
            fputs("\\t", f);
        } else if (c < 0x20) {
            fprintf(f, "\\u00%c%c", hex[c >> 4], hex[c & 15]);
        } else {
            fputc(c, f);
        }
    }
    fputc('"', f);
}

static void js(FILE *f, const char *s) { jstr(f, s ? s : "", s ? strlen(s) : 0); }

/* Text mode: finish a streamed line before anything else is written. */
static void settle(pic_events *e) {
    if (!e->json && e->midline && e->out) {
        fputc('\n', e->out);
        fflush(e->out);
        e->midline = 0;
    }
}

static void turn_end(pic_events *e) {
    if (e->turn_open && e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"turn_end\"}", f);
            ev_end(e, &l);
        }
    }
    e->turn_open = 0;
}

static void auto_retry_end(pic_events *e, int success, const char *error) {
    if (!e->retrying) {
        return;
    }
    if (e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fprintf(f, "{\"type\":\"auto_retry_end\",\"success\":%s,\"attempt\":%d", success ? "true" : "false", e->retrying);
            if (!success && error) {
                fputs(",\"finalError\":", f);
                js(f, error);
            }
            fputc('}', f);
            ev_end(e, &l);
        }
    }
    e->retrying = 0;
}

static void sum_retry_finished(pic_events *e) {
    if (!e->sum_retrying) {
        return;
    }
    if (e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"summarization_retry_finished\"}", f);
            ev_end(e, &l);
        }
    }
    e->sum_retrying = 0;
}

void pic_ev_agent_start(pic_store *s, const char *request_key, const char *text, const char *images,
                        const char *conversation, const char *model, long context_window, const char *thinking) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    e->streamed = 0;
    e->retrying = 0;
    e->compaction_open = 0;
    e->compaction_reason[0] = '\0';
    e->sum_active = 0;
    e->sum_retrying = 0;
    e->sum_source[0] = '\0';
    e->sum_reason[0] = '\0';
    if (!e->json) {
        return;
    }
    {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"agent_start\",\"request\":", f);
            js(f, request_key);
            fputs(",\"conversation\":", f);
            js(f, conversation);
            fputs(",\"model\":", f);
            js(f, model);
            fprintf(f, ",\"contextWindow\":%ld", context_window);
            if (thinking && *thinking) {
                fputs(",\"thinkingLevel\":", f);
                js(f, thinking);
            }
            fputc('}', f);
            ev_end(e, &l);
        }
    }
    pic_ev_user_message(s, text, images);
}

/* ",block..." for a JSON array of blocks, nothing for NULL or []. */
static void more_blocks(FILE *out, const char *images) {
    size_t n = images ? strlen(images) : 0;
    if (n > 2 && images[0] == '[' && images[n - 1] == ']') {
        fputc(',', out);
        fwrite(images + 1, 1, n - 2, out);
    }
}

void pic_ev_user_message(pic_store *s, const char *text, const char *images) { pic_ev_user_message_from(s, text, images, NULL); }

void pic_ev_user_message_from(pic_store *s, const char *text, const char *images, const char *origin) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    if (!e->json) {
        if (e->notes) {
            settle(e);
            fprintf(e->notes, "pic: delivered: %s\n", text);
            fflush(e->notes);
        }
        return;
    }
    for (int i = 0; i < 2; i++) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (!f) {
            continue;
        }
        fputs(i ? "{\"type\":\"message_end\"" : "{\"type\":\"message_start\"", f);
        fputs(",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":", f);
        js(f, text);
        fputc('}', f);
        more_blocks(f, images);
        fputs("]}", f);
        if (origin && *origin) {
            fputs(",\"origin\":", f);
            js(f, origin);
        }
        fputc('}', f);
        ev_end(e, &l);
    }
}

void pic_ev_line(pic_store *s, const char *json) {
    pic_events *e = s ? s->events : NULL;
    if (!e || !e->json || !json) {
        return;
    }
    if (e->emit) {
        e->emit(e->emit_ctx, json);
    }
    if (e->out) {
        fputs(json, e->out);
        fputc('\n', e->out);
        fflush(e->out);
    }
}

void pic_ev_subagent_update(pic_store *s, const char *json_payload) {
    pic_events *e = (s && s->events) ? s->events : ev_active;
    if (!e || !e->json || !json_payload || !*json_payload) {
        return;
    }
    if (strncmp(json_payload, "{\"type\":\"subagent_update\"", 25) == 0) {
        pic_store tmp;
        tmp.events = e;
        pic_ev_line(&tmp, json_payload);
        return;
    }
    {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"subagent_update\",", f);
            fputs(json_payload[0] == '{' ? json_payload + 1 : json_payload, f);
            if (json_payload[0] != '{') {
                fputc('}', f);
            }
            ev_end(e, &l);
        }
    }
}

void pic_ev_agent_end(pic_store *s, const char *request_key, const char *status, const char *error,
                      const char *stop_reason, const char *verdict) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    settle(e);
    pic_ev_compaction_abort(s, !error || strcmp(error, "cancelled") == 0 ? "Compaction cancelled" : error);
    auto_retry_end(e, 0, !error || strcmp(error, "cancelled") == 0 ? "Retry cancelled" : error);
    turn_end(e);
    if (!e->json) {
        return;
    }
    {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (!f) {
            return;
        }
        fputs("{\"type\":\"agent_end\",\"messages\":[],\"request\":", f);
        js(f, request_key);
        fputs(",\"status\":", f);
        js(f, status);
        if (error) {
            fputs(",\"errorMessage\":", f);
            js(f, error);
        }
        if (stop_reason) {
            fputs(",\"stopReason\":", f);
            js(f, stop_reason);
        }
        if (verdict) {
            fputs(",\"verdict\":", f);
            js(f, verdict);
        }
        fputc('}', f);
        ev_end(e, &l);
    }
}

void pic_ev_turn_start(pic_store *s) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    turn_end(e);
    e->turn_open = 1;
    e->msg_open = 0;
    e->block = -1;
    if (e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"turn_start\"}", f);
            ev_end(e, &l);
        }
    }
}

static void message_start(pic_events *e) {
    if (e->msg_open) {
        return;
    }
    e->msg_open = 1;
    e->block = -1;
    if (e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"message_start\",\"message\":{\"role\":\"assistant\",\"content\":[]}}", f);
            ev_end(e, &l);
        }
    }
}

void pic_ev_delta(void *store, int thinking, const char *text, size_t len) {
    pic_events *e = ((pic_store *)store)->events;
    if (!thinking) {
        pic_live_text(store, text, len);
    }
    if (!e || len == 0) {
        return;
    }
    message_start(e);
    if (e->block < 0 || e->thinking != thinking) {
        e->block++;
        e->thinking = thinking;
    }
    if (e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fprintf(f, "{\"type\":\"message_update\",\"assistantMessageEvent\":{\"type\":\"%s\",\"contentIndex\":%d,\"delta\":",
                    thinking ? "thinking_delta" : "text_delta", e->block);
            jstr(f, text, len);
            fputs("}}", f);
            ev_end(e, &l);
        }
    } else if (e->stream && !thinking && e->out) {
        fwrite(text, 1, len, e->out);
        fflush(e->out);
        e->midline = text[len - 1] != '\n';
        e->streamed = 1;
    }
}

void pic_ev_message_end(pic_store *s, const char *neutral, const char *stop_reason, const char *provider,
                        const char *api, const char *model, const char *usage) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    settle(e);
    if (e->json) {
        ev_line_buf l;
        FILE *f;
        message_start(e);
        f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":", f);
            fputs(neutral && *neutral ? neutral : "[]", f);
            fputs(",\"stopReason\":", f);
            js(f, stop_reason);
            fputs(",\"provider\":", f);
            js(f, provider);
            fputs(",\"api\":", f);
            js(f, api);
            fputs(",\"model\":", f);
            js(f, model);
            if (usage && *usage) {
                fputs(",\"usage\":", f);
                fputs(usage, f);
            }
            fputs("}}", f);
            ev_end(e, &l);
        }
    }
    auto_retry_end(e, 1, NULL);
    e->msg_open = 0;
}

static void message_failed(pic_store *s, const char *stop, const char *error, const char *retry_error, int attempt,
                           int max_attempts, int will_retry) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    settle(e);
    if (e->json) {
        ev_line_buf l;
        FILE *f;
        message_start(e);
        f = ev_begin(e, &l);
        if (f) {
            fprintf(f, "{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":[],\"stopReason\":\"%s\","
                       "\"errorMessage\":",
                    stop);
            js(f, error);
            fputs("}}", f);
            ev_end(e, &l);
        }
        if (will_retry) {
            f = ev_begin(e, &l);
            if (f) {
                fprintf(f, "{\"type\":\"auto_retry_start\",\"attempt\":%d,\"maxAttempts\":%d,\"delayMs\":0,\"errorMessage\":",
                        attempt + 1, max_attempts);
                js(f, error);
                fputc('}', f);
                ev_end(e, &l);
            }
            e->retrying = attempt + 1;
        } else {
            auto_retry_end(e, 0, retry_error ? retry_error : error);
        }
    } else if (e->notes) {
        fprintf(e->notes, "pic: %s%s\n", error,
                will_retry ? (e->streamed ? "; trying again (the reply above is discarded)" : "; trying again") : "");
        fflush(e->notes);
        if (!will_retry) {
            e->retrying = 0;
        }
    }
    e->msg_open = 0;
}

void pic_ev_message_error(pic_store *s, const char *error, int attempt, int max_attempts, int will_retry) {
    message_failed(s, "error", error, error, attempt, max_attempts, will_retry);
}

void pic_ev_message_retry_aborted(pic_store *s, const char *error) {
    message_failed(s, "error", error, "Retry cancelled", 0, 0, 0);
}

void pic_ev_key_failure(pic_store *s, const char *request_key, const char *provider, const char *credential,
                        const char *label, const char *state, int status, long long until_ms, const char *error) {
    pic_events *e = s->events;
    ev_line_buf l;
    FILE *f;
    if (!e || !e->json) {
        return;
    }
    settle(e);
    f = ev_begin(e, &l);
    if (!f) {
        return;
    }
    fputs("{\"type\":\"key_failure\",\"request\":", f);
    js(f, request_key);
    fputs(",\"provider\":", f);
    js(f, provider);
    fputs(",\"credential\":", f);
    js(f, credential);
    fputs(",\"label\":", f);
    js(f, label);
    fputs(",\"state\":", f);
    js(f, state);
    fprintf(f, ",\"status\":%d", status);
    if (until_ms > 0) {
        fprintf(f, ",\"until\":%lld", until_ms);
    }
    fputs(",\"errorMessage\":", f);
    js(f, error);
    fputc('}', f);
    ev_end(e, &l);
}

void pic_ev_message_aborted(pic_store *s) { message_failed(s, "aborted", "interrupted", "Retry cancelled", 0, 0, 0); }

/* Pi's parentToolCallId: the call a nested call was made by (NULL: the model's own call). */
static void parent_field(FILE *out, const char *parent) {
    if (parent) {
        fputs(",\"parentToolCallId\":", out);
        js(out, parent);
    }
}

static void ev_tool_start(pic_store *s, const char *call_id, const char *tool, const char *args_json, const char *summary,
                       const char *parent) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    settle(e);
    if (e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"tool_execution_start\",\"toolCallId\":", f);
            js(f, call_id);
            fputs(",\"toolName\":", f);
            js(f, tool);
            fputs(",\"args\":", f);
            fputs(args_json && *args_json ? args_json : "{}", f);
            parent_field(f, parent);
            fputc('}', f);
            ev_end(e, &l);
        }
    } else if (e->notes) {
        const char *what = summary ? summary : "";
        fprintf(e->notes, "-> %s %.*s%s\n", tool, 100, what, strlen(what) > 100 ? "..." : "");
        fflush(e->notes);
    }
}

void pic_ev_tool_start(pic_store *s, const char *call_id, const char *tool, const char *args_json,
                       const char *summary) {
    ev_tool_start(s, call_id, tool, args_json, summary, NULL);
}

void pic_ev_nested_start(pic_store *s, const char *call_id, const char *tool, const char *args_json, const char *parent) {
    ev_tool_start(s, call_id, tool, args_json, NULL, parent);
}

static void ev_tool_update(pic_store *s, const char *call_id, const char *tool, const char *args_json, const char *text,
                        const char *parent) {
    pic_events *e = s->events;
    ev_line_buf l;
    FILE *f;
    if (!e || !e->json) {
        return;
    }
    f = ev_begin(e, &l);
    if (!f) {
        return;
    }
    fputs("{\"type\":\"tool_execution_update\",\"toolCallId\":", f);
    js(f, call_id);
    fputs(",\"toolName\":", f);
    js(f, tool);
    fputs(",\"args\":", f);
    fputs(args_json && *args_json ? args_json : "{}", f);
    fputs(",\"partialResult\":{\"content\":[{\"type\":\"text\",\"text\":", f);
    js(f, text);
    fputs("}],\"details\":{}}", f);
    parent_field(f, parent);
    fputc('}', f);
    ev_end(e, &l);
}

void pic_ev_tool_update(pic_store *s, const char *call_id, const char *tool, const char *args_json,
                        const char *text) {
    ev_tool_update(s, call_id, tool, args_json, text, NULL);
}

void pic_ev_nested_update(pic_store *s, const char *call_id, const char *tool, const char *args_json, const char *text,
                          const char *parent) {
    ev_tool_update(s, call_id, tool, args_json, text, parent);
}

/* A transport retry about to wait delay_ms. */
void pic_ev_retry_wait(pic_store *s, int attempt, int max_attempts, long delay_ms, const char *error) {
    pic_events *e = s->events;
    ev_line_buf l;
    FILE *f;
    if (!e) {
        return;
    }
    if (e->sum_active) {
        pic_ev_summarization_retry_scheduled(s, attempt, max_attempts, delay_ms, error);
        return;
    }
    if (!e->json) {
        return;
    }
    f = ev_begin(e, &l);
    if (f) {
        fprintf(f, "{\"type\":\"auto_retry_start\",\"attempt\":%d,\"maxAttempts\":%d,\"delayMs\":%ld,\"errorMessage\":",
                attempt, max_attempts, delay_ms);
        js(f, error);
        fputc('}', f);
        ev_end(e, &l);
    }
    e->retrying = attempt;
}

void pic_ev_summarization_begin(pic_store *s, const char *source, const char *reason) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    e->sum_active = 1;
    e->sum_retrying = 0;
    (void)snprintf(e->sum_source, sizeof e->sum_source, "%s", source ? source : "");
    (void)snprintf(e->sum_reason, sizeof e->sum_reason, "%s", reason ? reason : "");
}

void pic_ev_summarization_resume(pic_store *s, const char *source, const char *reason) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    e->sum_active = 1;
    (void)snprintf(e->sum_source, sizeof e->sum_source, "%s", source ? source : "");
    (void)snprintf(e->sum_reason, sizeof e->sum_reason, "%s", reason ? reason : "");
    pic_ev_retry_attempt_start(s);
}

void pic_ev_summarization_retry_scheduled(pic_store *s, int attempt, int max_attempts, long delay_ms, const char *error) {
    pic_events *e = s->events;
    ev_line_buf l;
    FILE *f;
    if (!e) {
        return;
    }
    e->sum_retrying = 1;
    if (!e->json) {
        return;
    }
    f = ev_begin(e, &l);
    if (!f) {
        return;
    }
    fprintf(f,
            "{\"type\":\"summarization_retry_scheduled\",\"attempt\":%d,\"maxAttempts\":%d,\"delayMs\":%ld,\"errorMessage\":",
            attempt, max_attempts, delay_ms);
    js(f, error);
    fputc('}', f);
    ev_end(e, &l);
}

void pic_ev_retry_attempt_start(pic_store *s) {
    pic_events *e = s->events;
    ev_line_buf l;
    FILE *f;
    if (!e || !e->json || !e->sum_active || !e->sum_retrying) {
        return;
    }
    f = ev_begin(e, &l);
    if (!f) {
        return;
    }
    fputs("{\"type\":\"summarization_retry_attempt_start\",\"source\":", f);
    js(f, e->sum_source[0] ? e->sum_source : "compaction");
    if (strcmp(e->sum_source, "compaction") == 0 && e->sum_reason[0]) {
        fputs(",\"reason\":", f);
        js(f, e->sum_reason);
    }
    fputc('}', f);
    ev_end(e, &l);
}

void pic_ev_summarization_end(pic_store *s) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    sum_retry_finished(e);
    e->sum_active = 0;
}

void pic_ev_entry_appended(pic_store *s, const char *entry_json) {
    pic_events *e = s->events;
    ev_line_buf l;
    FILE *f;
    if (!e || !e->json || !entry_json || !*entry_json) {
        return;
    }
    f = ev_begin(e, &l);
    if (!f) {
        return;
    }
    fputs("{\"type\":\"entry_appended\",\"entry\":", f);
    fputs(entry_json, f);
    fputc('}', f);
    ev_end(e, &l);
}

static void emit_entries(pic_store *s, const char *session, int64_t submission, int64_t after) {
    pic_events *e = s->events;
    sqlite3_stmt *q = NULL;
    sqlite3_int64 min_seq = 0, cnt = 0;
    char saved[PIC_ERR_CAP], *arr;
    if (!e || !e->json || !session || !*session) {
        return;
    }
    if (sqlite3_prepare_v2(s->db,
                           "SELECT coalesce(min(seq), 0) FROM pic_entry WHERE seq > ?1 AND (?2 = 0 OR submission_id = ?2)",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, after);
        sqlite3_bind_int64(q, 2, submission);
        if (sqlite3_step(q) == SQLITE_ROW) {
            min_seq = sqlite3_column_int64(q, 0);
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (min_seq <= 0) {
        return;
    }
    if (sqlite3_prepare_v2(s->db, "SELECT count(*) FROM pic_entry WHERE seq >= ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, min_seq);
        if (sqlite3_step(q) == SQLITE_ROW) {
            cnt = sqlite3_column_int64(q, 0);
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (cnt <= 0) {
        return;
    }
    (void)snprintf(saved, sizeof saved, "%s", s->err);
    arr = pic_pi_entries(s, session, cnt < 1000000 ? (int)cnt : 0);
    (void)snprintf(s->err, sizeof s->err, "%s", saved);
    if (!arr) {
        return;
    }
    if (sqlite3_prepare_v2(s->db,
                           "SELECT j.value, x.kind, f.tool, f.state,"
                           " EXISTS (SELECT 1 FROM pic_hook_run h WHERE h.event = 'PostToolUse'"
                           "   AND h.ref = f.id AND h.command IS NULL)"
                           " FROM json_each(?1) j"
                           " JOIN pic_entry x ON x.seq = CAST(json_extract(j.value, '$.id') AS INTEGER)"
                           " LEFT JOIN pic_effect f ON f.id = x.effect_id"
                           " WHERE x.seq > ?2 AND (?3 = 0 OR x.submission_id = ?3) ORDER BY x.seq",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, arr, -1, SQLITE_STATIC);
        sqlite3_bind_int64(q, 2, after);
        sqlite3_bind_int64(q, 3, submission);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *kind = (const char *)sqlite3_column_text(q, 1);
            const char *tool = (const char *)sqlite3_column_text(q, 2);
            const char *state = (const char *)sqlite3_column_text(q, 3);
            int post_done = sqlite3_column_int(q, 4);
            /* Never emit a finished tool_result entry whose matching PostToolUse hooks did not
             * finish (e.g. a parallel call flushed by cancel_submission on Ctrl-C). */
            if (kind && strcmp(kind, "tool_result") == 0 && state && strcmp(state, "done") == 0 && !post_done &&
                pic_hooks_matches(s->hooks, "PostToolUse", tool)) {
                continue;
            }
            pic_ev_entry_appended(s, (const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    free(arr);
}

void pic_ev_entries_after(pic_store *s, int64_t submission, int64_t after) {
    pic_events *e = s->events;
    sqlite3_stmt *q = NULL;
    char sid[64] = "";
    if (!e || !e->json || submission <= 0) {
        return;
    }
    if (sqlite3_prepare_v2(s->db, "SELECT session_id FROM pic_submission WHERE id = ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, submission);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            (void)snprintf(sid, sizeof sid, "%s", (const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    if (sid[0]) {
        emit_entries(s, sid, submission, after);
    }
}

void pic_ev_session_entries_after(pic_store *s, const char *session, int64_t after) { emit_entries(s, session, 0, after); }

static void ev_tool_end(pic_store *s, const char *call_id, const char *tool, const char *result, const char *images,
                     int is_error, const char *parent) {
    pic_events *e = s->events;
    ev_line_buf l;
    FILE *f;
    if (!e || !e->json) {
        return;
    }
    f = ev_begin(e, &l);
    if (!f) {
        return;
    }
    fputs("{\"type\":\"tool_execution_end\",\"toolCallId\":", f);
    js(f, call_id);
    fputs(",\"toolName\":", f);
    js(f, tool);
    fputs(",\"result\":{\"content\":[{\"type\":\"text\",\"text\":", f);
    js(f, result);
    fputc('}', f);
    more_blocks(f, images);
    fprintf(f, "]},\"isError\":%s", is_error ? "true" : "false");
    parent_field(f, parent);
    fputc('}', f);
    ev_end(e, &l);
}

void pic_ev_tool_end(pic_store *s, const char *call_id, const char *tool, const char *result, const char *images,
                     int is_error) {
    ev_tool_end(s, call_id, tool, result, images, is_error, NULL);
}

void pic_ev_nested_end(pic_store *s, const char *call_id, const char *tool, const char *result, int is_error,
                       const char *parent) {
    ev_tool_end(s, call_id, tool, result, NULL, is_error, parent);
}

void pic_ev_compaction_start(pic_store *s, const char *reason, long long tokens) {
    pic_events *e = s->events;
    if (!e || e->compaction_open) {
        return;
    }
    e->compaction_open = 1;
    (void)snprintf(e->compaction_reason, sizeof e->compaction_reason, "%s", reason ? reason : "");
    settle(e);
    if (e->json) {
        ev_line_buf l;
        FILE *f = ev_begin(e, &l);
        if (f) {
            fputs("{\"type\":\"compaction_start\",\"reason\":", f);
            js(f, reason);
            fputc('}', f);
            ev_end(e, &l);
        }
    } else if (e->notes) {
        fprintf(e->notes, "pic: compacting the conversation (%lld tokens)\n", tokens);
        fflush(e->notes);
    }
}

void pic_ev_compaction_end(pic_store *s, const char *reason, const char *summary, long long first_kept,
                           long long tokens_before, const char *error) {
    pic_events *e = s->events;
    char saved_reason[24];
    ev_line_buf l;
    FILE *f;
    if (!e) {
        return;
    }
    sum_retry_finished(e);
    e->sum_active = 0;
    (void)snprintf(saved_reason, sizeof saved_reason, "%s", reason ? reason : e->compaction_reason);
    e->compaction_open = 0;
    e->compaction_reason[0] = '\0';
    if (!e->json) {
        return;
    }
    f = ev_begin(e, &l);
    if (!f) {
        return;
    }
    fputs("{\"type\":\"compaction_end\",\"reason\":", f);
    js(f, saved_reason);
    if (summary) {
        fputs(",\"result\":{\"summary\":", f);
        js(f, summary);
        fprintf(f, ",\"firstKeptEntryId\":\"%lld\",\"tokensBefore\":%lld}", first_kept, tokens_before);
    }
    fputs(",\"aborted\":false,\"willRetry\":false", f);
    if (error) {
        fputs(",\"errorMessage\":", f);
        js(f, error);
    }
    fputc('}', f);
    ev_end(e, &l);
}

void pic_ev_compaction_abort(pic_store *s, const char *error) {
    pic_events *e = s->events;
    if (!e) {
        return;
    }
    sum_retry_finished(e);
    e->sum_active = 0;
    if (!e->compaction_open) {
        return;
    }
    pic_ev_compaction_end(s, NULL, NULL, 0, 0, error);
}

void pic_ev_note(pic_store *s, const char *text) {
    pic_events *e = s->events;
    if (!e || e->json || !e->notes) {
        return;
    }
    settle(e);
    fprintf(e->notes, "pic: %s\n", text);
    fflush(e->notes);
}
