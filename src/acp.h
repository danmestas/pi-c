/* Generic ACP harness registry (acp.c): saved local stdio and remote HTTP+SSE ACP harnesses in
 * ~/.pic/pic.sqlite (table picu_harness), sealed credentials under internal provider "_acp_<name>",
 * live connection opener, test probe, and RPC commands. */
#ifndef PIC_ACP_H
#define PIC_ACP_H

#include <stddef.h>

#include "acp_wire.h"
#include "rpc.h"

#define PIC_ACP_CRED_PREFIX "_acp_"
#define PIC_ACP_NAME_CAP 33

/* A harness name is 1-32 of a-z, 0-9, '-', '_' and '.', starting with a letter or digit. 0 or -1. */
int pic_acp_name_check(const char *name, char *err, size_t errcap);

/* Internal credential row name ("_acp_<name>") into out. 0 or -1. */
int pic_acp_cred_name(const char *name, char *out, size_t cap);

typedef struct {
    const char *name;
    const char *kind;         /* "stdio" or "http" */
    const char *command_json; /* JSON array of argv strings (stdio), or NULL */
    const char *url;          /* remote ACP URL (http), or NULL */
    const char *ca_file;      /* pinned CA PEM path (http), or NULL */
    const char *basic_user;   /* HTTP Basic user name (never password), or NULL */
    long long added_ms;
    const char *agent_name;
    const char *agent_version;
    const char *capabilities; /* JSON object or NULL */
    long long checked_ms;     /* 0: never tested */
    const char *error;        /* last test error, or NULL */
    const char *quota_json;   /* normalized quota windows JSON array, or NULL */
    int has_key;              /* 1 when sealed credential row exists */
} pic_acp_harness;

/* Calls fn for each saved harness, ordered by name, until fn returns nonzero. 0 or -1. */
int pic_acp_harnesses_each(int (*fn)(void *ctx, const pic_acp_harness *h), void *ctx);

/* Saves a local stdio ACP harness (argc >= 1). Replaces any existing row of the same name and
 * drops any old HTTP credential. 0, or -1 with err. */
int pic_acp_harness_add_stdio(const char *name, const char *const *argv, size_t argc, char *err, size_t errcap);

/* Saves a remote HTTP+SSE ACP harness at URL, optional CA_FILE (NULL: preserve on same URL; "" or
 * "none": clear), optional USER (non-NULL: HTTP Basic with KEY as password) and KEY (NULL: preserve
 * existing sealed key on same URL). Changing URL clears old pin and credential unless provided.
 * 0, or -1 with err. */
int pic_acp_harness_add_http(const char *name, const char *url, const char *ca_file, const char *user, const char *key,
                             char *err, size_t errcap);

/* Deletes NAME's row and its sealed credential: 1 removed, 0 none, -1 error. */
int pic_acp_harness_remove(const char *name);

/* Records this pic executable's path so opening built-in harness "pic" can launch
 * [self_exe, "acp", ...] when no custom "pic" row is saved in picu_harness. */
void pic_acp_set_self_exe(const char *path);

/* Returns "remote" if NAME is saved as an HTTP+SSE harness in picu_harness, else "stdio". */
const char *pic_acp_harness_transport(const char *name);

/* Returns 1 if NAME is built-in "pic" or a saved row in picu_harness, else 0. */
int pic_acp_harness_exists(const char *name);

/* Opens a live ACP connection to saved harness NAME (cwd optional, env optional NULL-ended
 * "NAME=VALUE" additions for stdio harnesses, db_path optional journal path forwarded to built-in
 * "pic" via --db, timeout_ms <= 0 defaults to 30000). When NAME is "pic" and no custom row is
 * saved, opens this executable in `pic acp` server mode over stdio when available. Unlocks and
 * attaches any sealed credential transparently and wipes buffers immediately. Returns NULL with
 * err on failure. */
pic_acp_conn *pic_acp_harness_open_env(const char *name, const char *cwd, const char *const *env, const char *db_path,
                                       int timeout_ms, char *err, size_t errcap);
pic_acp_conn *pic_acp_harness_open(const char *name, const char *cwd, int timeout_ms, char *err, size_t errcap);

/* Connects to NAME, runs ACP initialize, persists agent_name/agent_version/capabilities/checked_ms
 * (or error on failure), and writes a concise summary into SUMMARY (may be NULL). 0, or -1 with err. */
int pic_acp_harness_test(const char *name, char *summary, size_t scap, char *err, size_t errcap);

/* Reads the last persisted quota windows JSON array for harness NAME into OUT. Returns 1 if non-empty, 0 otherwise. */
int pic_acp_harness_quota_get(const char *name, char *out, size_t cap);

/* Merges INCOMING_JSON into harness NAME's persisted quota windows (preserving other windows by
 * label), writes the merged JSON array to picu_harness.quota_json when NAME is saved, and copies
 * it into MERGED_OUT (if non-NULL). Returns number of windows in the merged array. */
int pic_acp_harness_quota_merge(const char *name, const char *incoming_json, char *merged_out, size_t cap);

/* The RPC commands: get_harnesses, add_harness, remove_harness, test_harness. */
extern const pic_rpc_command pic_get_harnesses_rpc, pic_add_harness_rpc, pic_remove_harness_rpc, pic_test_harness_rpc;

#endif
