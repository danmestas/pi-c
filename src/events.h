/* Live events while pic runs (events.c). JSON mode writes one event per line
 * on out with Pi's names and shapes (agent_start, turn_start, message_start,
 * message_update, message_end, tool_execution_start/end, compaction_start/end,
 * auto_retry_start/end, entry_appended, summarization_retry_scheduled,
 * summarization_retry_attempt_start, summarization_retry_finished, turn_end,
 * agent_end), so a client of Pi's JSON mode can read it. Text mode streams
 * the reply text to out as it arrives and puts tool calls and notices on notes.
 * Events are not journaled: the journal is the record, and a reply cut off
 * mid-stream ends in message_end with stopReason "error" before it is
 * requested again. */
#ifndef PIC_EVENTS_H
#define PIC_EVENTS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct pic_events {
    FILE *out;     /* JSON lines, or the streamed reply text */
    FILE *notes;   /* text mode: tool calls and notices (NULL: none) */
    void (*emit)(void *ctx, const char *json); /* JSON mode: line callback (NULL: write to out) */
    void *emit_ctx;
    int json;      /* 1: JSON lines on out */
    int stream;    /* text mode: stream reply text to out */
    int streamed;  /* text mode: reply text written for this request */
    int midline;   /* text mode: out does not end in a newline */
    int turn_open; /* a turn_start not yet ended */
    int msg_open;  /* an assistant message_start not yet ended */
    int block;     /* contentIndex of the current delta block, -1 none */
    int thinking;  /* the current block is thinking */
    int retrying;             /* attempt number of an open auto_retry_start, 0 none */
    int compaction_open;      /* a compaction_start not yet ended */
    char compaction_reason[24]; /* reason passed to compaction_start */
    int sum_active;           /* 1 while a compaction or branch summary request runs */
    int sum_retrying;         /* 1 after summarization_retry_scheduled until finished */
    char sum_source[24];      /* "compaction" or "branchSummary" */
    char sum_reason[24];      /* compaction reason, "" for branchSummary */
} pic_events;

void pic_events_init(pic_events *e, FILE *out, FILE *notes, int json, int stream);

struct pic_store;
/* conversation, model ("provider/model"), context_window (tokens, 0
 * unknown) and thinking (the level in effect, "" when none) are pic's
 * additions to Pi's event, for clients. */
void pic_ev_agent_start(struct pic_store *s, const char *request_key, const char *text, const char *images,
                        const char *conversation, const char *model, long context_window, const char *thinking);
/* status: answered, failed (error) or stopped (stop_reason: request_cap).
 * verdict: an answered request's verify outcome (pass, fail, unknown), or
 * NULL when none was taken. */
void pic_ev_agent_end(struct pic_store *s, const char *request_key, const char *status, const char *error,
                      const char *stop_reason, const char *verdict);
void pic_ev_turn_start(struct pic_store *s);
/* A reply's text or thinking as it streams (decoders call it). */
void pic_ev_delta(void *store, int thinking, const char *text, size_t len);
/* The reply as journaled: neutral content (JSON), Pi stop reason, origin. usage is
 * Pi's usage object (JSON) or NULL. */
void pic_ev_message_end(struct pic_store *s, const char *neutral, const char *stop_reason, const char *provider,
                        const char *api, const char *model, const char *usage);
/* A provider request failed; attempt is the one that failed (1-based). */
void pic_ev_message_error(struct pic_store *s, const char *error, int attempt, int max_attempts, int will_retry);
/* The same, when an active retry was cancelled (Pi's abort_retry): message_end keeps error,
 * and auto_retry_end reports finalError "Retry cancelled". */
void pic_ev_message_retry_aborted(struct pic_store *s, const char *error);
/* A pic addition: a reply was refused for its key (STATE: invalid, credit or
 * limited, until UNTIL_MS) and the request REQUEST_KEY is left unfinished
 * for the user to choose another key, model or a wait. Never the key's text. */
void pic_ev_key_failure(struct pic_store *s, const char *request_key, const char *provider, const char *credential,
                        const char *label, const char *state, int status, long long until_ms, const char *error);
/* The provider request was aborted (Ctrl-C, Pi's abort): Pi's stopReason
 * "aborted", never retried; the partial reply is not kept. */
void pic_ev_message_aborted(struct pic_store *s);
void pic_ev_tool_start(struct pic_store *s, const char *call_id, const char *tool, const char *args_json,
                       const char *summary);
void pic_ev_tool_update(struct pic_store *s, const char *call_id, const char *tool, const char *args_json,
                        const char *text);
void pic_ev_retry_wait(struct pic_store *s, int attempt, int max_attempts, long delay_ms, const char *error);
/* A retry backoff finished and the next attempt is about to start (summarization only). */
void pic_ev_retry_attempt_start(struct pic_store *s);
/* Marks a compaction or branch-summary request so transport and loop retries emit Pi's
 * summarization_retry_* events instead of auto_retry_*. begin resets any prior retry state;
 * resume continues a scheduled retry and emits summarization_retry_attempt_start. */
void pic_ev_summarization_begin(struct pic_store *s, const char *source, const char *reason);
void pic_ev_summarization_resume(struct pic_store *s, const char *source, const char *reason);
void pic_ev_summarization_retry_scheduled(struct pic_store *s, int attempt, int max_attempts, long delay_ms,
                                          const char *error);
void pic_ev_summarization_end(struct pic_store *s);
/* Closes any open summarization retry and unclosed compaction_start with error. */
void pic_ev_compaction_abort(struct pic_store *s, const char *error);
/* Pi's entry_appended: one committed journal entry in Pi's SessionEntry JSON shape, or every
 * entry committed after AFTER for SUBMISSION (or SESSION). */
void pic_ev_entry_appended(struct pic_store *s, const char *entry_json);
void pic_ev_entries_after(struct pic_store *s, int64_t submission, int64_t after);
void pic_ev_session_entries_after(struct pic_store *s, const char *session, int64_t after);
/* images: a JSON array of Pi image blocks after the text, or NULL. */
void pic_ev_tool_end(struct pic_store *s, const char *call_id, const char *tool, const char *result, const char *images,
                     int is_error);
/* The same for a call another call made (pic_tool_hooks.call), with Pi's parentToolCallId. */
void pic_ev_nested_start(struct pic_store *s, const char *call_id, const char *tool, const char *args_json,
                         const char *parent);
void pic_ev_nested_update(struct pic_store *s, const char *call_id, const char *tool, const char *args_json,
                          const char *text, const char *parent);
void pic_ev_nested_end(struct pic_store *s, const char *call_id, const char *tool, const char *result, int is_error,
                       const char *parent);
void pic_ev_compaction_start(struct pic_store *s, const char *reason, long long tokens);
void pic_ev_compaction_end(struct pic_store *s, const char *reason, const char *summary, long long first_kept,
                           long long tokens_before, const char *error);
void pic_ev_note(struct pic_store *s, const char *text);
/* A user message: a request's text, or steering or a follow-up delivered
 * into one (message_start and message_end, as Pi); images, when not NULL,
 * a JSON array of Pi image blocks that follow the text. */
void pic_ev_user_message(struct pic_store *s, const char *text, const char *images);
/* The same, from ORIGIN when not the person at the terminal (an inbox sender: remote:DEVICE,
 * attach, ...): the events carry it as "origin". NULL or "": none. */
void pic_ev_user_message_from(struct pic_store *s, const char *text, const char *images, const char *origin);
/* One JSON object as a line on out, in JSON mode (queue_update, command
 * responses). */
void pic_ev_line(struct pic_store *s, const char *json);
/* A subagent_update JSON line in JSON mode (main thread only). */
void pic_ev_subagent_update(struct pic_store *s, const char *json_payload);
/* Active main-thread JSON event sink (NULL when not emitting JSON events). */
void pic_events_set_active(pic_events *e);
pic_events *pic_events_get_active(void);
int pic_events_is_main_thread(void);

#endif
