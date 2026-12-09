/* The ACP v1 protocol (acp_wire.c): JSON-RPC 2.0 over a pluggable stdio seam (acp_stdio.c on
 * hosts) or remote HTTP+SSE (http.c, working in every build including no-OS). Zero POSIX process
 * calls live here. JSON goes through SQLite's JSON functions; nothing touches a database file or
 * credential store. */
#ifndef PIC_ACP_WIRE_H
#define PIC_ACP_WIRE_H

#include <stddef.h>

#define PIC_ACP_PROTOCOL_VERSION 1
#define PIC_ACP_FS_READ_CAP (2u << 20)
#define PIC_ACP_QUOTA_CAP 2048

/* Pluggable stdio pipe seam (registered by the root on hosted builds; NULL in no-OS builds).
 * recv sets *stopped = 1 (when non-NULL) ONLY when cancelled via stop_fd or pic_interrupted.
 * timeout_ms < 0 disables the idle timeout (waits until a line, EOF, stop_fd, or interrupt);
 * timeout_ms == 0 defaults to 30000 ms. */
typedef struct pic_acp_pipe pic_acp_pipe;
typedef struct {
    pic_acp_pipe *(*start)(const char *const *argv, const char *const *env, const char *cwd, char *err, size_t errcap);
    int (*send)(pic_acp_pipe *p, const char *line, size_t n, char *err, size_t errcap);
    char *(*recv)(pic_acp_pipe *p, int timeout_ms, int stop_fd, int *stopped, char *err, size_t errcap);
    void (*stop)(pic_acp_pipe *p);
} pic_acp_pipe_ops;

void pic_acp_pipe_register(const pic_acp_pipe_ops *ops);
int pic_acp_stdio_available(void);

typedef struct {
    const char *name;        /* harness name, for messages */
    /* Remote HTTP+SSE transport (when url != NULL; works in every build including no-OS) */
    const char *url;         /* https://... or http:// to loopback */
    const char *ca_file;     /* optional pinned CA PEM file */
    const char *auth_header; /* optional full "Authorization: ..." header (copied & wiped on close) */
    /* Local stdio transport (when url == NULL) */
    const char *const *argv; /* NULL-ended program and args */
    const char *const *env;  /* optional NULL-ended "NAME=VALUE" additions */
    const char *cwd;         /* optional working directory */
    int timeout_ms;          /* control RPC timeout in ms (<= 0 defaults to 30000); session/prompt waits without stdio idle timeout */
} pic_acp_target;

typedef struct pic_acp_conn pic_acp_conn;

typedef struct {
    const char *tool_call_id;
    const char *title;
    const char *kind;
    const char *status;
    const char *raw_json;
} pic_acp_tool_event;

typedef struct {
    const char *child_session_id;
    const char *parent_session_id;
    const char *state; /* "running", "requires_action", "idle", ... */
    const char *title;
    double cost_usd;
    int has_cost;
} pic_acp_subagent_event;

typedef enum {
    PIC_ACP_PERM_CANCEL = 0, /* reply {"outcome":{"outcome":"cancelled"}} */
    PIC_ACP_PERM_SELECT = 1  /* reply {"outcome":{"outcome":"selected","optionId":...}} */
} pic_acp_perm_decision;

typedef struct {
    const char *cwd;              /* required workspace directory */
    const char *mcp_servers_json; /* optional JSON array string (NULL: []) */
    const char *system_prompt;      /* optional system prompt (spec systemPrompt or _meta.systemPrompt) */
    const char *system_prompt_mode; /* optional "append" (default) or "override" */
    int disable_builtin_tools;    /* nonzero: _meta.disableBuiltInTools = true */
    /* Optional pic-specific session/new parameters emitted under _meta.pic when set. */
    const char *fork_from;        /* parent conversation ID to fork */
    long long fork_at;            /* optional entry ID (0: head) */
    const char *model;            /* optional "provider/id" */
    const char *thinking;         /* optional thinking level */
    const char *permission_mode;  /* optional "allow", "ask-edits", "ask-all", "read-only" */
    long max_requests;            /* optional per-turn/session request cap (<= 0: unset) */
    const char *db_path;          /* optional shared journal path for forkable pic sessions */
} pic_acp_session_opts;

typedef struct {
    void *ctx;
    int read_only;         /* nonzero: fs/write_text_file and permissions are strictly denied */
    const char *workspace; /* optional workspace root for fs path containment checks */
    void (*on_text)(void *ctx, const char *text, size_t len);
    void (*on_thought)(void *ctx, const char *text, size_t len);
    void (*on_tool)(void *ctx, const pic_acp_tool_event *ev);
    void (*on_subagent)(void *ctx, const pic_acp_subagent_event *ev);
    void (*on_usage)(void *ctx, long long used, long long size, double cost_usd, int has_cost);
    /* Optional normalized JSON array of provider quota/rate-limit windows (pic_cred_windows_decode shape). */
    void (*on_quota)(void *ctx, const char *quota_json);
    /* Server-to-client request callbacks. When read_only != 0 or NULL, writes and permissions fail
     * closed. on_permission receives stop_fd so it may block waiting on a parent LLM or human
     * decision while honoring cancellation; returns PIC_ACP_PERM_SELECT (with option_id_out set)
     * or PIC_ACP_PERM_CANCEL. */
    pic_acp_perm_decision (*on_permission)(void *ctx, const char *params_json, int stop_fd, char *option_id_out,
                                           size_t option_cap);
    int (*on_fs_read)(void *ctx, const char *path, int line, int limit, char **content_out, size_t *len_out, char *err,
                      size_t errcap);
    int (*on_fs_write)(void *ctx, const char *path, const char *content, size_t len, char *err, size_t errcap);
} pic_acp_callbacks;

typedef struct {
    const char *mime;     /* e.g. "image/png" */
    const char *data_b64; /* standard base64 payload */
} pic_acp_image;

typedef struct {
    char *text; /* accumulated agent_message_chunk text (malloc'd, NUL-terminated) */
    size_t text_len;
    char stop_reason[64];
    int cancelled;
    int recoverable;         /* nonzero when prompt failed on a synchronized JSON-RPC error and session stays alive */
    double cost_usd;
    int has_cost;
    long long input_tokens;
    long long output_tokens;
    long long context_used;
    long long context_size;
    char quota_json[PIC_ACP_QUOTA_CAP];
} pic_acp_prompt_result;

void pic_acp_prompt_result_free(pic_acp_prompt_result *r);

/* Connects to TARGET (stdio or HTTP+SSE) and runs ACP v1 initialize. Returns NULL with err. */
pic_acp_conn *pic_acp_open(const pic_acp_target *target, char *err, size_t errcap);

/* Metadata learned from initialize (sanitized, never NULL after open). */
const char *pic_acp_agent_name(const pic_acp_conn *c);
const char *pic_acp_agent_version(const pic_acp_conn *c);
int pic_acp_protocol_version(const pic_acp_conn *c);
const char *pic_acp_capabilities(const pic_acp_conn *c);
const char *pic_acp_http_session(const pic_acp_conn *c);
/* Active model/effort and advertised selectable lists learned from session/new or
 * set_config_option/set_model (sanitized, never NULL). */
const char *pic_acp_active_model(const pic_acp_conn *c);
const char *pic_acp_active_effort(const pic_acp_conn *c);
const char *pic_acp_available_models(const pic_acp_conn *c);
const char *pic_acp_available_efforts(const pic_acp_conn *c);
/* 1 when agentCapabilities advertises spec sessionCapabilities.systemPrompt support, else 0. */
int pic_acp_supports_spec_system_prompt(const pic_acp_conn *c);
/* 1 when agentCapabilities advertises native systemPrompt / _meta.systemPrompt support, else 0. */
int pic_acp_supports_system_prompt(const pic_acp_conn *c);
/* 1 when agentCapabilities advertises session/resume or session/load support, else 0. */
int pic_acp_supports_session_load(const pic_acp_conn *c);
/* Returns a malloc'd prompt text: prepends PRE when non-empty and the agent does not
 * advertise native systemPrompt support, else returns a copy of PROMPT. NULL on OOM. */
char *pic_acp_prepend_preamble(const pic_acp_conn *c, const char *pre, const char *prompt);

/* Runs session/new with OPTS (cwd, optional mcpServers, optional _meta.systemPrompt and
 * _meta.disableBuiltInTools). Automatically applies matching ACP session/set_mode and
 * session/set_config_option / session/set_model when advertised. Writes the new sessionId into
 * session_id_out (cap bytes). 0 or -1. */
int pic_acp_session_new(pic_acp_conn *c, const pic_acp_session_opts *opts, char *session_id_out, size_t cap, char *err,
                        size_t errcap);

/* Reattaches an existing ACP session (prefers session/resume when advertised, falling back to
 * session/load) and applies optional model/thinking/permission_mode when advertised. 0 or -1. */
int pic_acp_session_load(pic_acp_conn *c, const char *session_id, const pic_acp_session_opts *opts, char *err,
                         size_t errcap);

/* Runs session/set_mode for session_id. 0, or -1 with err. */
int pic_acp_set_mode(pic_acp_conn *c, const char *session_id, const char *mode_id, char *err, size_t errcap);

/* Runs session/set_config_option for session_id. 0, or -1 with err. */
int pic_acp_set_config_option(pic_acp_conn *c, const char *session_id, const char *config_id, const char *value,
                              char *err, size_t errcap);

/* Runs session/set_model for session_id. 0, or -1 with err. */
int pic_acp_set_model(pic_acp_conn *c, const char *session_id, const char *model_id, char *err, size_t errcap);

/* Live reconfiguration of model, thinking/effort, and/or permission_mode on an active session
 * (NULL/empty fields are skipped). Fails closed on restrictive mode errors and returns -1 with
 * err if the harness refuses or does not support a requested change. */
int pic_acp_configure(pic_acp_conn *c, const char *session_id, const char *model, const char *thinking,
                      const char *permission_mode, char *err, size_t errcap);

/* Runs session/prompt on session_id, streaming session/update notifications and answering
 * server-to-client requests until the matching response arrives or stop_fd fires. 0, or -1 with err. */
int pic_acp_prompt(pic_acp_conn *c, const char *session_id, const char *prompt_text, const pic_acp_callbacks *cb,
                   int stop_fd, pic_acp_prompt_result *out_result, char *err, size_t errcap);
/* Like pic_acp_prompt, with optional base64 image content blocks appended after the text block. */
int pic_acp_prompt_ex(pic_acp_conn *c, const char *session_id, const char *prompt_text, const pic_acp_image *images,
                      size_t nimages, const pic_acp_callbacks *cb, int stop_fd, pic_acp_prompt_result *out_result,
                      char *err, size_t errcap);

/* Sends a session/cancel notification for session_id. 0, or -1 with err. */
int pic_acp_cancel(pic_acp_conn *c, const char *session_id, char *err, size_t errcap);

/* Closes the connection: DELETE over HTTP (best-effort) or stops the stdio pipe. NULL ignored. */
void pic_acp_close(pic_acp_conn *c);

/* Validates that REQ_PATH resolves inside WORKSPACE (rejecting "..", symlink escapes, and control
 * characters). FOR_WRITE allows a non-existent leaf file whose parent directory resolves inside
 * WORKSPACE. Writes the resolved absolute path into OUT (CAP bytes). 0, or -1 with err. */
int pic_acp_path_in_workspace(const char *workspace, const char *req_path, int for_write, char *out, size_t cap,
                              char *err, size_t errcap);

/* Bounded UTF-8 text file reader inside WORKSPACE (1-based LINE, optional LIMIT lines, capped at
 * PIC_ACP_FS_READ_CAP bytes). Writes malloc'd content to *content_out. 0, or -1 with err. */
int pic_acp_fs_read_file(const char *workspace, const char *req_path, int line, int limit, char **content_out,
                         size_t *len_out, char *err, size_t errcap);

/* Strips ANSI CSI/OSC, C0, DEL, UTF-8 C1, and bidi controls without splitting UTF-8 sequences. */
void pic_acp_sanitize(const char *src, char *out, size_t cap, size_t max_bytes);

/* Like pic_acp_sanitize, preserving newline ('\n') and tab ('\t') for multi-line output. */
void pic_acp_sanitize_multiline(const char *src, char *out, size_t cap, size_t max_bytes);

/* Merges incoming normalized quota windows JSON array into existing_json by label (ordering 5h,
 * 7d, then other windows, capped at 8 windows and cap bytes). Returns count of windows in out. */
int pic_acp_quota_merge_json(const char *existing_json, const char *incoming_json, char *out, size_t cap);

#endif
