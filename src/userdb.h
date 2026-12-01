/* pic's user database, ~/.pic/pic.sqlite (userdb.c): every piece of
 * user-level state pic keeps, in picu_ tables, shared by every pic process
 * (WAL, a busy timeout). The legacy ~/.pic/settings.json and
 * ~/.pic/models-store.json are imported on first open, then deleted. */
#ifndef PIC_USERDB_H
#define PIC_USERDB_H

#include <stddef.h>

#include "sqlite3.h"

/* The calling thread's connection (opened on first use, schema and migration
 * done; sqlar functions registered), or NULL with err when there is no
 * home directory or the database cannot be opened. */
sqlite3 *pic_userdb(char *err, size_t errcap);
/* The path pic_userdb opens (~/.pic/pic.sqlite): 0, or -1 without a home. */
int pic_userdb_path(char *out, size_t cap);
void pic_userdb_close(void);

/* How long a writer waits for another's write lock before giving up. */
#define PIC_USERDB_BUSY_MS 5000

/* The settings every opener of ~/.pic/pic.sqlite applies (pic_userdb does):
 * synchronous=FULL, fullfsync on macOS, foreign_keys off (libfossil's host
 * tables need it), and a fair busy handler, which waits in short jittered
 * sleeps up to PIC_USERDB_BUSY_MS (it replaces sqlite3_busy_timeout, so
 * PRAGMA busy_timeout reads 0). 0 or -1. */
int pic_userdb_settings(sqlite3 *db);
/* The fair busy handler alone, with a deadline of MS from the first
 * refusal: for the workspace journal (store.c), which several pic processes
 * write. 0 or -1. */
int pic_busy_wait(sqlite3 *db, long ms);

/* A project held in the store (picu_project). cred is NULL when none. */
typedef struct {
    const char *name, *prefix, *remote, *cred, *kind, *state;
    long long created_ms;
} pic_project;
/* Calls fn for each project, by name, until it returns nonzero. 0 or -1. */
int pic_projects_each(int (*fn)(void *ctx, const pic_project *p), void *ctx);

/* A setting's value (malloc'd), or NULL when unset. */
char *pic_setting(const char *key);
/* Sets KEY (VALUE NULL removes it). 0 or -1. */
int pic_setting_set(const char *key, const char *value);
/* Whether offline mode is on (for this process via --offline or PI_OFFLINE, or
 * the setting offline = true): no request goes out but a provider's replies (no
 * model catalog fetch, no free check of a key, no web_fetch/web_search/update). */
int pic_offline(void);
/* Per-process offline override (--offline), never written to ~/.pic/pic.sqlite. */
void pic_offline_override(int on);
/* Whether offline mode is forced for this process (--offline or PI_OFFLINE). */
int pic_offline_forced(void);
/* A profile (the setting profile:NAME, a JSON object): a name for a model ("provider/id"), and
 * optionally one of its provider's keys and a thinking level, accepted wherever a model is. Its
 * parts into the buffers ("" for one it does not set): 1, or 0 when there is no such profile. */
int pic_profile_get(const char *name, char *model, size_t mcap, char *key, size_t kcap, char *thinking, size_t tcap);
/* Saves (MODEL non-NULL) or removes profile NAME. 1 changed, 0 already so, -1. */
int pic_profile_set(const char *name, const char *model, const char *key, const char *thinking);
/* Calls fn for each profile, by name, with its parts, until it returns nonzero. 0 or -1. */
int pic_profiles_each(int (*fn)(void *ctx, const char *name, const char *model, const char *key, const char *thinking), void *ctx);

/* Saves MODEL as the model new conversations start on, and remembers that it was a choice
 * (setting lastModel) so the first screen can say so. 0 or -1. */
int pic_model_remember(const char *model);
/* Sets PATH ("$.enabled") inside KEY's JSON object to the JSON value JSON,
 * as Pi writes one field of a nested setting (compaction.enabled); a value
 * that is not an object becomes one. JSON NULL removes the field. 0 or -1. */
int pic_setting_set_json(const char *key, const char *path, const char *json);
/* How many setting writes this process has made (PRAGMA data_version counts
 * only other connections' commits). */
long long pic_setting_writes(void);
/* Calls fn for each setting, by key. */
int pic_settings_each(int (*fn)(void *ctx, const char *key, const char *value), void *ctx);

/* This installation's id: a random UUID (lowercase, 36 characters) made
 * the first time it is asked for and kept in picu_meta. Sign-in flows that
 * name the installation use it. 0, or -1. */
int pic_install_id(char out[37]);

/* 1 when PATH names the user database itself (the same file, or its path when it does not exist
 * yet), else 0. It is never a journal. */
int pic_userdb_is(const char *path);

/* Records that WORKSPACE uses the journal at JOURNAL (now); a JOURNAL that is the user database
 * is refused (-1). */
int pic_workspace_touch(const char *workspace, const char *journal);
/* Forgets WORKSPACE (a directory gone, or a row that names no journal). 0 or -1. */
int pic_workspace_forget(const char *workspace);

/* How many phones are paired for remote control (picu_remote_device rows, counted unopened). */
int pic_remote_phones(void);

/* Ctrl+P's scope (picu_scoped_model): model patterns ("provider/model", or
 * with * and ?), in cycling order. Replaces the whole list; N 0 clears it. */
int pic_scoped_set(const char *const *patterns, size_t n);
int pic_scoped_each(int (*fn)(void *ctx, const char *pattern), void *ctx);
/* Per-process scope override (--models), never written to ~/.pic/pic.sqlite;
 * PATTERNS must outlive calls to pic_scoped_each. */
void pic_scoped_override(const char *const *patterns, size_t n);

/* Whether PATH (a real path) is trusted (picu_trust): 1, 0, or -1 undecided. */
int pic_trust_get(const char *path);
int pic_trust_set(const char *path, int trusted);
/* Per-process trust override for WORKSPACE (--approve / --no-approve), never
 * written to ~/.pic/pic.sqlite. TRUSTED: 1 trusted, 0 untrusted, -1 clear. */
void pic_trust_override(const char *workspace, int trusted);

/* A bug report kept in picu_bug; nothing is sent anywhere. Returns its id, or -1. */
long long pic_bug_add(const char *workspace, const char *conversation, const char *model, const char *description);
int pic_bugs_each(int (*fn)(void *ctx, long long id, long long ms, const char *workspace, const char *description),
                  void *ctx);

/* A process pic started (picu_proc). ended_ms 0: still running as far as the
 * row says; exit_code -1: not known; signal 0: none. Text may be NULL. */
typedef struct {
    long long id;
    const char *kind, *command, *workspace, *conversation;
    long long pid, pgid, owner_pid, start_token, started_ms, ended_ms;
    int exit_code, signal;
} pic_proc;
/* Adds a row (id, owner_pid and started_ms as given; started_ms 0: now); its
 * id, or -1. Short, and without a full sync. */
long long pic_proc_add(const pic_proc *p);
/* Marks a row ended now (once: a row already ended is left as it was). 0 or -1. */
int pic_proc_finish(long long id, int exit_code, int sig);
/* Calls fn for each row by id (ALL: finished ones too) until it returns nonzero. 0 or -1. */
int pic_procs_each(int all, int (*fn)(void *ctx, const pic_proc *p), void *ctx);
/* Deletes rows that ended (or, never ended, started) before BEFORE_MS. */
int pic_procs_prune(long long before_ms);

#endif
