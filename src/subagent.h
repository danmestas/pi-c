/* Universal subagent orchestration (subagent.c): pluggable protocol driver seam (ACP default,
 * A2A-ready), durable pic_subagent state, non-human operator terse prompt, live permission
 * mediation (parent LLM and human first-writer-wins), subharness->parent inbox steering, 5
 * parent-operator tools, and 5 RPC commands. Zero POSIX fork/exec calls live here. */
#ifndef PIC_SUBAGENT_H
#define PIC_SUBAGENT_H

#include <stddef.h>

#include "acp_wire.h"
#include "pic.h"
#include "rpc.h"
#include "toolreg.h"

#define PIC_SUBAGENT_INLINE_CAP 51200u /* 50 KB inline cap; full text stays in pic_subagent */
#define PIC_SUBAGENT_ID_CAP 65
#define PIC_SUBAGENT_MAX_DEPTH_DEF 1
#define PIC_SUBAGENT_MAX_CONCURRENT_DEF 4

/* Concise non-human operator prompt prepended when subagents.terseMode is true. */
extern const char pic_subagent_terse_prompt[];

/* Protocol driver seam: default "acp" delegates to acp.c / acp_wire.c; additional drivers (such as
 * "a2a") register via pic_sub_driver_register with zero manager/tool/TUI changes. */
typedef struct {
    const char *name;
    void *(*open)(const char *harness, const char *cwd, const char *const *env, const char *db_path, int timeout_ms,
                  char *err, size_t errcap);
    int (*session_new)(void *conn, const pic_acp_session_opts *opts, char *session_id_out, size_t cap, char *err,
                       size_t errcap);
    int (*session_load)(void *conn, const char *session_id, const pic_acp_session_opts *opts, char *err, size_t errcap);
    int (*prompt)(void *conn, const char *session_id, const char *prompt_text, const pic_acp_callbacks *cb, int stop_fd,
                  pic_acp_prompt_result *out_result, char *err, size_t errcap);
    int (*prompt_ex)(void *conn, const char *session_id, const char *prompt_text, const pic_acp_image *images,
                     size_t nimages, const pic_acp_callbacks *cb, int stop_fd, pic_acp_prompt_result *out_result,
                     char *err, size_t errcap);
    int (*cancel)(void *conn, const char *session_id, char *err, size_t errcap);
    void (*close)(void *conn);
    int (*supports_system_prompt)(const void *conn);
    char *(*prepend_preamble)(const void *conn, const char *pre, const char *prompt);
    const char *(*agent_name)(const void *conn);
    const char *(*agent_version)(const void *conn);
    const char *(*active_model)(const void *conn);
    int (*configure)(void *conn, const char *session_id, const char *model, const char *thinking,
                     const char *permission_mode, char *err, size_t errcap);
    const char *(*active_effort)(const void *conn);
    const char *(*available_models)(const void *conn);
    const char *(*available_efforts)(const void *conn);
    const char *(*transport)(const char *harness);
} pic_sub_driver;

/* Registers DRV by name (replacing an existing driver of the same name). 0, or -1 if invalid/full. */
int pic_sub_driver_register(const pic_sub_driver *drv);
/* Returns the registered driver named NAME (NULL -> "acp"), or NULL if unknown. */
const pic_sub_driver *pic_sub_driver_find(const char *name);

/* Parsed agent definition loaded from .pic/agents/<name>.md, .claude/agents/<name>.md (only when
 * the workspace is trusted), or ~/.pic/agents/<name>.md. */
typedef struct {
    char *name;
    char *description;
    char *harness;
    char *model;
    char *thinking;
    char *permission_mode;
    long max_turns;
    double max_spend;
    char *system_prompt;
    char *source_path;
} pic_sub_role;

/* 1 when NAME matches [a-z0-9_-]{1,64} (no slash or path traversal), else 0. */
int pic_sub_role_name_valid(const char *name);
/* Loads role NAME into OUT. Returns 0 found, 1 not found, -1 invalid name or error (err). */
int pic_sub_role_load(const char *workspace, const char *name, pic_sub_role *out, char *err, size_t errcap);
void pic_sub_role_free(pic_sub_role *r);

/* 1 when ID matches [a-z0-9][a-z0-9._/-]{0,63} with no "..", leading/trailing "/", "//", or >1 "/". */
int pic_sub_id_valid(const char *id);

/* Composes the subagent system prompt from TERSE (nonzero: include pic_subagent_terse_prompt) and
 * optional ROLE_BODY. Returns malloc'd string or NULL when both are empty. */
char *pic_sub_compose_prompt(int terse, const char *role_body);
/* Composes the subagent system prompt in order: (terse if append) + global_prompt + role_body +
 * inline_prompt. When MODE is "override", skips terse preamble and returns only inline_prompt (or
 * role_body if inline_prompt is empty). Returns malloc'd string or NULL when empty. */
char *pic_sub_compose_prompt_ex(int terse, const char *global_prompt, const char *role_body, const char *inline_prompt,
                                const char *mode);

/* Options for spawning a subagent programmatically (used by the agent tool, RPC, and unit tests). */
typedef struct {
    const char *db_path;
    const char *workspace;
    const char *parent_session;
    long long parent_effect;
    const char *task;               /* optional when portal != 0 or deliver_mode == "portal" */
    const char *name;               /* optional short slug hint */
    const char *as_role;            /* optional agent .md name */
    const char *harness;            /* NULL: role's or subagents.defaultHarness ("pic") */
    const char *protocol;           /* NULL: "acp" */
    const char *model;              /* optional */
    const char *thinking;           /* optional */
    const char *context_mode;       /* "fresh" (default) or "fork" */
    const char *permission_mode;    /* "read-only" (default; "allow" or permissionMode setting for portal), "ask-parent", "ask-user", "allow" */
    const char *deliver_mode;       /* "follow_up" (default), "steer", "wait", or "portal" */
    const char *title;              /* optional display title */
    const char *system_prompt;      /* optional inline custom instructions */
    const char *system_prompt_mode; /* "append" (default) or "override" */
    int portal;                     /* nonzero: interactive human Portal Mode */
    long max_turns;                 /* <= 0: unlimited */
    double max_spend;               /* <= 0: use setting or unlimited */
    int timeout_ms;                 /* <= 0: default */
} pic_sub_spawn_opts;

/* Spawns a subagent. Writes its ID into ID_OUT (ID_CAP bytes). For mode "wait", blocks until the
 * first turn finishes. Returns 0 on success, -1 with ERR on refusal/error. */
int pic_subagent_spawn(const pic_sub_spawn_opts *opts, char *id_out, size_t id_cap, char *err, size_t errcap);

/* Reattaches a persisted non-live subagent/portal ID by reopening its harness and calling ACP
 * session/resume (falling back to session/load) on its saved child_session_id. Idempotent when
 * already live in this process. Writes canonical ID into CANON_OUT when non-NULL. 0 or -1. */
int pic_subagent_resume(const char *db_path, const char *workspace, const char *id, char *canon_out, size_t canon_cap,
                        char *err, size_t errcap);

/* Lists subagents in DB_PATH as a JSON array string (malloc'd): for SESSION when non-NULL and
 * ALL == 0, else every session. Returns NULL on error (err). */
char *pic_subagent_list_json(const char *db_path, const char *session, int all, char *err, size_t errcap);

/* Inspects one subagent ID in DB_PATH with output slice [OFFSET, OFFSET+LIMIT) (limit <= 0 uses
 * PIC_SUBAGENT_INLINE_CAP). Returns malloc'd JSON object or NULL with ERR. */
char *pic_subagent_inspect_json(const char *db_path, const char *id, size_t offset, size_t limit, char *err,
                                size_t errcap);

/* Steers live subagent ID with MESSAGE (interrupt != 0 cancels current turn first). When WAIT != 0
 * and ID is live in this process, blocks until the steered turn completes. Writes new state into
 * STATE_OUT (if non-NULL). Returns 0, or -1 with ERR. */
int pic_subagent_steer(const char *db_path, const char *id, const char *message, int interrupt, int wait,
                       char *state_out, size_t state_cap, char *err, size_t errcap);
/* Like pic_subagent_steer, with optional base64 image blocks for live in-process subagents. */
int pic_subagent_steer_images(const char *db_path, const char *id, const char *message, const pic_acp_image *images,
                              size_t nimages, int interrupt, int wait, char *state_out, size_t state_cap, char *err,
                              size_t errcap);

/* Stops subagent ID: ACTION is "cancel" (keeps session idle/steerable) or "terminate" (closes
 * session permanently). Writes resulting state into STATE_OUT (if non-NULL). 0, or -1 with ERR. */
int pic_subagent_stop(const char *db_path, const char *id, const char *action, char *state_out, size_t state_cap,
                      char *err, size_t errcap);

/* Decides a pending permission request for subagent ID: DECISION is "allow", "allow_always", or
 * "deny"; OPTION_ID is optional explicit ACP optionId; BY is "agent", "rpc", or "terminal".
 * Returns 0, or -1 with ERR. */
int pic_subagent_permission(const char *db_path, const char *id, const char *decision, const char *option_id,
                            const char *by, char *err, size_t errcap);

typedef struct {
    char id[PIC_SUBAGENT_ID_CAP];
    char model[160];
    char thinking[64];
    char permission_mode[24];
    char available_models[1024];
    char available_efforts[256];
} pic_sub_config_out;

/* Reconfigures a live idle subagent's model, thinking/effort, and/or permission_mode over its
 * protocol driver (NULL/empty fields are left unchanged). Writes updated values into OUT when
 * non-NULL. Rejects if the subagent is not live or is currently busy. Returns 0, or -1 with ERR. */
int pic_subagent_configure(const char *db_path, const char *id, const char *model, const char *thinking,
                           const char *permission_mode, pic_sub_config_out *out, char *err, size_t errcap);

/* Registers the 5 parent-operator tools (agent, agent_inspect, agent_steer, agent_stop,
 * agent_permission) in pic's tool registry. */
void pic_subagent_register_tools(void);

/* Readable fd signaled whenever a subagent_update event is queued (or -1 on error). */
int pic_subagent_event_fd(void);
/* Drains queued subagent_update events on the main thread, emitting each via pic_ev_subagent_update. */
void pic_subagent_event_drain(pic_store *s);
/* Drains queued subagent_update JSON lines into CB (for TUI or in-process consumers). */
void pic_subagent_event_drain_cb(void (*cb)(void *ctx, const char *json), void *ctx);

/* Cleanly cancels, closes, and joins all live subagent worker threads and control listener. Safe to
 * call multiple times and registered via atexit on first spawn. */
void pic_subagent_shutdown(void);

/* The 8 RPC commands (all PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE). */
extern const pic_rpc_command pic_spawn_subagent_rpc, pic_resume_subagent_rpc, pic_get_subagents_rpc,
    pic_inspect_subagent_rpc, pic_steer_subagent_rpc, pic_stop_subagent_rpc, pic_decide_subagent_permission_rpc,
    pic_configure_subagent_rpc;

#endif
