/* Unit tests for subagent.c under ASan/UBSan:
 * 1. Protocol driver registry seam (custom "a2a-mock" driver plugs in with zero manager changes).
 * 2. Agent .md frontmatter parser + workspace trust boundary + traversal name rejection.
 * 3. Non-human terse system prompt composition + native systemPrompt vs preamble fallback.
 * 4. Depth limit (maxDepth), concurrency limit (maxConcurrent), and spend cap (maxSpend)
 *    verifying mirrored subagent_update descendants do NOT double-count spend. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "acp.h"
#include "acp_stdio.h"
#include "ask.h"
#include "inbox.h"
#include "pic.h"
#include "settings.h"
#include "sqlite3.h"
#include "subagent.h"
#include "toolreg.h"
#include "userdb.h"

/* ---- Mock A2A-like driver to verify zero-change protocol pluggability ---------------------- */

typedef struct {
    int supports_sys;
    int slow_ms;
    int emit_escapes;
    int ask_perm;
    double turn_cost;
    double desc_cost;
    char seen_sys[1024];
    char seen_prompt[2048];
    char seen_env_depth[64];
    int prompt_count;
} mock_conn;

static struct {
    int supports_sys;
    int slow_ms;
    int emit_escapes;
    int ask_perm;
    double turn_cost;
    double desc_cost;
    char last_sys[1024];
    char last_prompt[2048];
    char last_env_depth[64];
    char last_perm_opt[64];
    int last_perm_outcome;
    int opens;
    int closes;
} mock_cfg;

static pthread_mutex_t mock_mu = PTHREAD_MUTEX_INITIALIZER;

static void *mock_open(const char *harness, const char *cwd, const char *const *env, const char *db_path,
                       int timeout_ms, char *err, size_t errcap) {
    mock_conn *c = calloc(1, sizeof *c);
    (void)harness;
    (void)cwd;
    (void)db_path;
    (void)timeout_ms;
    (void)err;
    (void)errcap;
    assert(c != NULL);
    pthread_mutex_lock(&mock_mu);
    c->supports_sys = mock_cfg.supports_sys;
    c->slow_ms = mock_cfg.slow_ms;
    c->emit_escapes = mock_cfg.emit_escapes;
    c->ask_perm = mock_cfg.ask_perm;
    c->turn_cost = mock_cfg.turn_cost;
    c->desc_cost = mock_cfg.desc_cost;
    mock_cfg.opens++;
    if (env) {
        for (size_t i = 0; env[i]; i++) {
            if (strncmp(env[i], "PIC_SUBAGENT_DEPTH=", 19) == 0) {
                (void)snprintf(c->seen_env_depth, sizeof c->seen_env_depth, "%s", env[i]);
                (void)snprintf(mock_cfg.last_env_depth, sizeof mock_cfg.last_env_depth, "%s", env[i]);
            }
        }
    }
    pthread_mutex_unlock(&mock_mu);
    return c;
}

static int mock_session_new(void *conn, const pic_acp_session_opts *opts, char *sid, size_t cap, char *err,
                            size_t errcap) {
    mock_conn *c = conn;
    (void)err;
    (void)errcap;
    pthread_mutex_lock(&mock_mu);
    (void)snprintf(c->seen_sys, sizeof c->seen_sys, "%s", opts && opts->system_prompt ? opts->system_prompt : "");
    (void)snprintf(mock_cfg.last_sys, sizeof mock_cfg.last_sys, "%s", c->seen_sys);
    pthread_mutex_unlock(&mock_mu);
    (void)snprintf(sid, cap, "a2a-sess-1");
    return 0;
}

static int mock_supports_sys(const void *conn) { return ((const mock_conn *)conn)->supports_sys; }

static char *mock_prepend(const void *conn, const char *pre, const char *prompt) {
    const mock_conn *c = conn;
    if (!pre || !*pre || c->supports_sys) {
        return strdup(prompt ? prompt : "");
    }
    {
        size_t n = strlen(pre) + 2 + strlen(prompt ? prompt : "") + 1;
        char *out = malloc(n);
        if (out) {
            (void)snprintf(out, n, "%s\n\n%s", pre, prompt ? prompt : "");
        }
        return out;
    }
}

static int mock_prompt(void *conn, const char *session_id, const char *prompt_text, const pic_acp_callbacks *cb,
                       int stop_fd, pic_acp_prompt_result *out, char *err, size_t errcap) {
    mock_conn *c = conn;
    (void)session_id;
    (void)err;
    (void)errcap;
    pthread_mutex_lock(&mock_mu);
    c->prompt_count++;
    (void)snprintf(c->seen_prompt, sizeof c->seen_prompt, "%s", prompt_text ? prompt_text : "");
    (void)snprintf(mock_cfg.last_prompt, sizeof mock_cfg.last_prompt, "%s", c->seen_prompt);
    pthread_mutex_unlock(&mock_mu);

    if (cb && cb->on_subagent && (c->desc_cost > 0.0 || c->emit_escapes)) {
        pic_acp_subagent_event ev;
        memset(&ev, 0, sizeof ev);
        ev.child_session_id = "mirror-desc-1";
        ev.parent_session_id = "a2a-sess-1";
        ev.state = "idle";
        ev.title = c->emit_escapes ? "\x1b[31mEvil\x1b[0m\xe2\x80\xaeWorker" : "Mirrored worker";
        ev.cost_usd = c->desc_cost;
        ev.has_cost = c->desc_cost > 0.0 ? 1 : 0;
        cb->on_subagent(cb->ctx, &ev);
    }

    if (cb && cb->on_tool && c->emit_escapes) {
        pic_acp_tool_event tev;
        memset(&tev, 0, sizeof tev);
        tev.title = "\x1b]0;pwn\x07" "bash\xe2\x80\xae";
        tev.kind = "execute";
        tev.status = "completed";
        cb->on_tool(cb->ctx, &tev);
    }

    if (cb && cb->on_permission && c->ask_perm) {
        char opt[64] = "";
        const char *pjson =
            "{\"toolCall\":{\"title\":\"run rm\",\"kind\":\"execute\",\"rawInput\":{\"cmd\":\"rm -rf\"}},"
            "\"options\":[{\"optionId\":\"allow-once\",\"kind\":\"allow_once\"},"
            "{\"optionId\":\"reject-once\",\"kind\":\"reject_once\"}]}";
        pic_acp_perm_decision dec = cb->on_permission(cb->ctx, pjson, stop_fd, opt, sizeof opt);
        pthread_mutex_lock(&mock_mu);
        mock_cfg.last_perm_outcome = (int)dec;
        (void)snprintf(mock_cfg.last_perm_opt, sizeof mock_cfg.last_perm_opt, "%s", opt);
        pthread_mutex_unlock(&mock_mu);
    }

    if (c->slow_ms > 0) {
        struct pollfd pfd;
        pfd.fd = stop_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (stop_fd >= 0 && poll(&pfd, 1, c->slow_ms) > 0) {
            out->cancelled = 1;
            (void)snprintf(out->stop_reason, sizeof out->stop_reason, "cancelled");
            return 0;
        }
    }

    if (cb && cb->on_text) {
        const char *msg =
            c->emit_escapes ? "\x1b[31mRED\x1b[0m\x1b]0;title\x07\xe2\x80\xae" "BIDI\nLINE2" : "A2A_OK";
        cb->on_text(cb->ctx, msg, strlen(msg));
    }
    out->text = strdup("A2A_OK");
    out->text_len = 6;
    out->input_tokens = 10;
    out->output_tokens = 5;
    if (c->turn_cost > 0.0) {
        out->cost_usd = c->turn_cost;
        out->has_cost = 1;
    }
    (void)snprintf(out->stop_reason, sizeof out->stop_reason, "end_turn");
    return 0;
}

static int mock_cancel(void *conn, const char *session_id, char *err, size_t errcap) {
    (void)conn;
    (void)session_id;
    (void)err;
    (void)errcap;
    return 0;
}

static void mock_close(void *conn) {
    pthread_mutex_lock(&mock_mu);
    mock_cfg.closes++;
    pthread_mutex_unlock(&mock_mu);
    free(conn);
}

static const char *mock_aname(const void *conn) {
    (void)conn;
    return "mock-a2a-agent";
}

static const char *mock_aver(const void *conn) {
    (void)conn;
    return "0.1.0";
}

static const pic_sub_driver mock_a2a_driver = {
    .name = "a2a-mock",
    .open = mock_open,
    .session_new = mock_session_new,
    .prompt = mock_prompt,
    .cancel = mock_cancel,
    .close = mock_close,
    .supports_system_prompt = mock_supports_sys,
    .prepend_preamble = mock_prepend,
    .agent_name = mock_aname,
    .agent_version = mock_aver,
};

/* ---- helpers ------------------------------------------------------------------------------- */

static void write_text(const char *path, const char *body) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    fputs(body, f);
    fclose(f);
}

static void mkdirs(const char *dir) { (void)mkdir(dir, 0755); }

static void create_session(const char *db_path, const char *sid) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    assert(pic_open(&s, db_path) == 0);
    assert(pic_begin(&s) == 0);
    assert(sqlite3_prepare_v2(s.db,
                              "INSERT OR IGNORE INTO pic_session(id, created_ms, updated_ms) VALUES(?1, 1000, 1000)",
                              -1, &q, NULL) == SQLITE_OK);
    sqlite3_bind_text(q, 1, sid, -1, SQLITE_STATIC);
    assert(sqlite3_step(q) == SQLITE_DONE);
    sqlite3_finalize(q);
    assert(pic_commit(&s) == 0);
    pic_close(&s);
}

/* ---- test 1: agent .md parser & trust boundary --------------------------------------------- */

static void test_roles_and_trust(const char *tmp) {
    char ws[PATH_MAX], d1[PATH_MAX], d2[PATH_MAX], home_agents[PATH_MAX], fpath[PATH_MAX], err[256];
    pic_sub_role r;
    const char *home = getenv("HOME");
    assert(home && *home);

    /* Name validation: traversal, uppercase, slash, empty rejected. */
    assert(pic_sub_role_name_valid("reviewer"));
    assert(pic_sub_role_name_valid("code_auditor-2"));
    assert(!pic_sub_role_name_valid(""));
    assert(!pic_sub_role_name_valid("../escape"));
    assert(!pic_sub_role_name_valid("a/b"));
    assert(!pic_sub_role_name_valid("Upper"));
    assert(!pic_sub_role_name_valid("foo.md"));

    (void)snprintf(ws, sizeof ws, "%s/ws_trust", tmp);
    mkdirs(ws);
    (void)snprintf(d1, sizeof d1, "%s/.pic", ws);
    mkdirs(d1);
    (void)snprintf(d1, sizeof d1, "%s/.pic/agents", ws);
    mkdirs(d1);
    (void)snprintf(d2, sizeof d2, "%s/.claude", ws);
    mkdirs(d2);
    (void)snprintf(d2, sizeof d2, "%s/.claude/agents", ws);
    mkdirs(d2);
    (void)snprintf(home_agents, sizeof home_agents, "%s/.pic", home);
    mkdirs(home_agents);
    (void)snprintf(home_agents, sizeof home_agents, "%s/.pic/agents", home);
    mkdirs(home_agents);

    (void)snprintf(fpath, sizeof fpath, "%s/reviewer.md", d1);
    write_text(fpath,
               "---\n"
               "name: reviewer\n"
               "description: Project reviewer\n"
               "harness: ext\n"
               "model: openai/gpt-test\n"
               "thinking: high\n"
               "permissionMode: ask-parent\n"
               "maxTurns: 5\n"
               "maxSpend: 1.25\n"
               "---\n"
               "Check for memory leaks.\n");

    (void)snprintf(fpath, sizeof fpath, "%s/claudeonly.md", d2);
    write_text(fpath, "---\ndescription: From claude dir\n---\nReview security.\n");

    (void)snprintf(fpath, sizeof fpath, "%s/homeagent.md", home_agents);
    write_text(fpath, "---\nharness: pic\n---\nHome fallback prompt.\n");

    /* Untrusted workspace: project .pic/agents and .claude/agents MUST be ignored; home loaded. */
    {
        char rws[PATH_MAX];
        assert(realpath(ws, rws) != NULL);
        assert(pic_trust_set(rws, 0) == 0);
        assert(pic_sub_role_load(ws, "reviewer", &r, err, sizeof err) == 1);
        pic_sub_role_free(&r);
        assert(pic_sub_role_load(ws, "claudeonly", &r, err, sizeof err) == 1);
        pic_sub_role_free(&r);
        assert(pic_sub_role_load(ws, "homeagent", &r, err, sizeof err) == 0);
        assert(r.harness && strcmp(r.harness, "pic") == 0);
        assert(r.system_prompt && strcmp(r.system_prompt, "Home fallback prompt.") == 0);
        pic_sub_role_free(&r);

        /* Trusted workspace: project .pic/agents and .claude/agents loaded cleanly. */
        assert(pic_trust_set(rws, 1) == 0);
    }
    assert(pic_sub_role_load(ws, "reviewer", &r, err, sizeof err) == 0);
    assert(r.name && strcmp(r.name, "reviewer") == 0);
    assert(r.harness && strcmp(r.harness, "ext") == 0);
    assert(r.model && strcmp(r.model, "openai/gpt-test") == 0);
    assert(r.thinking && strcmp(r.thinking, "high") == 0);
    assert(r.permission_mode && strcmp(r.permission_mode, "ask-parent") == 0);
    assert(r.max_turns == 5);
    assert(r.max_spend > 1.24 && r.max_spend < 1.26);
    assert(r.system_prompt && strcmp(r.system_prompt, "Check for memory leaks.") == 0);
    pic_sub_role_free(&r);

    assert(pic_sub_role_load(ws, "claudeonly", &r, err, sizeof err) == 0);
    assert(r.system_prompt && strcmp(r.system_prompt, "Review security.") == 0);
    pic_sub_role_free(&r);

    /* Traversal rejected with -1. */
    assert(pic_sub_role_load(ws, "../etc/passwd", &r, err, sizeof err) == -1);
    pic_sub_role_free(&r);

    printf("PASS: agent .md frontmatter parser, trust boundary, and traversal rejection\n");
}

/* ---- test 2: driver seam, terse prompt native vs preamble, depth, concurrency, spend ------- */

static void test_driver_and_guardrails(const char *tmp) {
    char ws[PATH_MAX], db[PATH_MAX], id1[32], id2[32], id3[32], err[PIC_ERR_CAP];
    pic_sub_spawn_opts o;
    char *composed, *insp;

    (void)snprintf(ws, sizeof ws, "%s/ws_drv", tmp);
    mkdirs(ws);
    (void)snprintf(db, sizeof db, "%s/journal.sqlite", tmp);
    create_session(db, "sess-parent-1");

    /* Terse prompt composition helper */
    composed = pic_sub_compose_prompt(1, "Extra role note.");
    assert(composed && strstr(composed, "not a human") && strstr(composed, "Extra role note."));
    free(composed);
    composed = pic_sub_compose_prompt(0, "Only role.");
    assert(composed && strcmp(composed, "Only role.") == 0);
    free(composed);
    assert(pic_sub_compose_prompt(0, NULL) == NULL);

    /* Register custom A2A mock driver — proves zero manager changes needed for new protocols! */
    assert(pic_sub_driver_register(&mock_a2a_driver) == 0);
    assert(pic_sub_driver_find("a2a-mock") == &mock_a2a_driver);
    assert(pic_sub_driver_find("acp") != NULL);

    /* Native systemPrompt supported -> prompt text NOT prefixed with preamble. */
    memset(&mock_cfg, 0, sizeof mock_cfg);
    mock_cfg.supports_sys = 1;
    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-parent-1";
    o.task = "check native";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.deliver_mode = "wait";
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    assert(strstr(mock_cfg.last_sys, "not a human") != NULL);
    assert(strcmp(mock_cfg.last_prompt, "check native") == 0);
    assert(strcmp(mock_cfg.last_env_depth, "PIC_SUBAGENT_DEPTH=1") == 0);

    /* Native systemPrompt NOT supported -> terse prompt prepended via preamble fallback! */
    mock_cfg.supports_sys = 0;
    o.task = "check fallback";
    assert(pic_subagent_spawn(&o, id2, sizeof id2, err, sizeof err) == 0);
    assert(strstr(mock_cfg.last_prompt, "not a human") != NULL);
    assert(strstr(mock_cfg.last_prompt, "check fallback") != NULL);

    /* Depth limit (subagents.maxDepth default = 1): PIC_SUBAGENT_DEPTH=1 must be refused! */
    assert(setenv("PIC_SUBAGENT_DEPTH", "1", 1) == 0);
    assert(pic_subagent_spawn(&o, id3, sizeof id3, err, sizeof err) == -1);
    assert(strstr(err, "depth limit") != NULL);
    /* Raising subagents.maxDepth to 2 allows depth=1 and passes PIC_SUBAGENT_DEPTH=2! */
    assert(pic_settings_write(pic_settings_find("subagents.maxDepth"), "2", err, sizeof err) == 0);
    assert(pic_subagent_spawn(&o, id3, sizeof id3, err, sizeof err) == 0);
    assert(strcmp(mock_cfg.last_env_depth, "PIC_SUBAGENT_DEPTH=2") == 0);
    (void)unsetenv("PIC_SUBAGENT_DEPTH");

    /* Concurrency limit: set maxConcurrent=1, launch one slow async agent -> second refused! */
    assert(pic_settings_write(pic_settings_find("subagents.maxConcurrent"), "1", err, sizeof err) == 0);
    mock_cfg.slow_ms = 5000;
    o.deliver_mode = "steer";
    o.task = "hold slot";
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    assert(pic_subagent_spawn(&o, id2, sizeof id2, err, sizeof err) == -1);
    assert(strstr(err, "concurrent") != NULL);
    /* Terminating id1 frees the slot cleanly. */
    assert(pic_subagent_stop(db, id1, "terminate", NULL, 0, err, sizeof err) == 0);
    assert(pic_settings_write(pic_settings_find("subagents.maxConcurrent"), "4", err, sizeof err) == 0);

    /* Spend cap: subagent reports top-level cost $0.05 AND mirrored descendant cost $5.00.
     * With maxSpend=$0.10, mirrored descendant MUST NOT trigger cap!
     * Next turn adds another $0.06 (total top-level $0.11 > $0.10) -> MUST trigger cap! */
    create_session(db, "sess-spend");
    assert(pic_settings_write(pic_settings_find("subagents.maxSpend"), "0.10", err, sizeof err) == 0);
    mock_cfg.slow_ms = 0;
    mock_cfg.turn_cost = 0.05;
    mock_cfg.desc_cost = 5.00;
    o.parent_session = "sess-spend";
    o.deliver_mode = "wait";
    o.task = "first spend turn";
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    insp = pic_subagent_inspect_json(db, id1, 0, 4096, err, sizeof err);
    assert(insp != NULL);
    assert(strstr(insp, "\"state\":\"done\"") != NULL);
    assert(strstr(insp, "mirror-desc-1") != NULL);
    free(insp);

    /* Second subagent pushes top-level spend to $0.11 > $0.10 -> stopped with spend cap notice,
     * and third spawn is refused upfront! */
    mock_cfg.turn_cost = 0.06;
    o.task = "second spend turn";
    assert(pic_subagent_spawn(&o, id2, sizeof id2, err, sizeof err) == 0);
    insp = pic_subagent_inspect_json(db, id2, 0, 4096, err, sizeof err);
    assert(insp != NULL);
    assert(strstr(insp, "\"state\":\"stopped\"") != NULL);
    assert(strstr(insp, "spend cap") != NULL);
    free(insp);
    assert(pic_subagent_spawn(&o, id3, sizeof id3, err, sizeof err) == -1);
    assert(strstr(err, "spend cap") != NULL);

    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    printf("PASS: driver seam (A2A pluggable), terse prompt/fallback, depth, concurrency, and spend cap\n");
}

static int dummy_started(void *ctx, const char *detail, size_t n) {
    (void)ctx;
    (void)detail;
    (void)n;
    return 0;
}

static long long create_effect_for_session(const char *db_path, const char *sid) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    long long eff_id = 0;
    char rkey[96];
    create_session(db_path, sid);
    assert(pic_open(&s, db_path) == 0);
    assert(pic_begin(&s) == 0);
    (void)snprintf(rkey, sizeof rkey, "rk-%s", sid);
    assert(sqlite3_prepare_v2(
               s.db,
               "INSERT INTO pic_submission(request_key, content, status, session_id)"
               " VALUES(?1, 'hi', 'admitted', ?2)",
               -1, &q, NULL) == SQLITE_OK);
    sqlite3_bind_text(q, 1, rkey, -1, SQLITE_STATIC);
    sqlite3_bind_text(q, 2, sid, -1, SQLITE_STATIC);
    assert(sqlite3_step(q) == SQLITE_DONE);
    sqlite3_finalize(q);
    long long sub_id = sqlite3_last_insert_rowid(s.db);

    assert(sqlite3_prepare_v2(
               s.db,
               "INSERT INTO pic_entry(submission_id, kind, body, created_ms)"
               " VALUES(?1, 'assistant', '[]', 1000)",
               -1, &q, NULL) == SQLITE_OK);
    sqlite3_bind_int64(q, 1, sub_id);
    assert(sqlite3_step(q) == SQLITE_DONE);
    sqlite3_finalize(q);
    long long eseq = sqlite3_last_insert_rowid(s.db);

    assert(sqlite3_prepare_v2(
               s.db,
               "INSERT INTO pic_effect(entry_seq, ordinal, call_id, tool, input, replay_safe, state)"
               " VALUES(?1, 0, 'tc-1', 'agent_inspect', '{}', 1, 'started')",
               -1, &q, NULL) == SQLITE_OK);
    sqlite3_bind_int64(q, 1, eseq);
    assert(sqlite3_step(q) == SQLITE_DONE);
    sqlite3_finalize(q);
    eff_id = sqlite3_last_insert_rowid(s.db);
    assert(pic_commit(&s) == 0);
    pic_close(&s);
    return eff_id;
}

/* ---- test 3: review regressions (depth fail-closed, ask-parent+wait, escape strip, shutdown
 *              preserves done, atomic first-writer-wins permission, cross-session tool boundary,
 *              and maxTurns on steer) --------------------------------------------------------- */

static void test_security_and_lifecycle(const char *tmp) {
    char ws[PATH_MAX], db[PATH_MAX], id[32], err[PIC_ERR_CAP];
    pic_sub_spawn_opts o;
    char *insp;

    (void)snprintf(ws, sizeof ws, "%s/ws_sec", tmp);
    mkdirs(ws);
    (void)snprintf(db, sizeof db, "%s/sec.sqlite", tmp);
    create_session(db, "sess-owner");
    assert(pic_settings_write(pic_settings_find("subagents.maxSpend"), "0", err, sizeof err) == 0);

    memset(&mock_cfg, 0, sizeof mock_cfg);
    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-owner";
    o.task = "sec check";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.deliver_mode = "wait";

    /* 1. Malformed / negative / out-of-range PIC_SUBAGENT_DEPTH MUST fail closed! */
    const char *bad_depths[] = {"bogus", "-1", "999", " 0", "1abc"};
    for (size_t i = 0; i < sizeof bad_depths / sizeof bad_depths[0]; i++) {
        assert(setenv("PIC_SUBAGENT_DEPTH", bad_depths[i], 1) == 0);
        assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == -1);
        assert(strstr(err, "PIC_SUBAGENT_DEPTH") != NULL || strstr(err, "depth") != NULL);
    }
    (void)unsetenv("PIC_SUBAGENT_DEPTH");

    /* 2. permissionMode="ask-parent" + mode="wait" MUST be rejected at spawn time! */
    o.permission_mode = "ask-parent";
    o.deliver_mode = "wait";
    assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == -1);
    assert(strstr(err, "ask-parent") != NULL && strstr(err, "wait") != NULL);

    /* 3. Escape stripping (CSI/OSC/bidi) across output, toolSummary, descendants, and parent inbox! */
    mock_cfg.emit_escapes = 1;
    o.permission_mode = "read-only";
    o.deliver_mode = "steer";
    assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);
    /* Wait briefly for async turn to finish. */
    for (int i = 0; i < 60; i++) {
        insp = pic_subagent_inspect_json(db, id, 0, 4096, err, sizeof err);
        assert(insp != NULL);
        if (strstr(insp, "\"state\":\"done\"") != NULL) {
            break;
        }
        free(insp);
        insp = NULL;
        struct timespec ts = {0, 50000000L};
        (void)nanosleep(&ts, NULL);
    }
    assert(insp != NULL);
    assert(strstr(insp, "RED") != NULL && strstr(insp, "BIDI") != NULL && strstr(insp, "LINE2") != NULL);
    assert(strstr(insp, "\\u001b") == NULL && strchr(insp, '\x1b') == NULL);
    assert(strstr(insp, "\xe2\x80\xae") == NULL);
    assert(strstr(insp, "EvilWorker") != NULL);
    assert(strstr(insp, "bash") != NULL && strstr(insp, "pwn") == NULL);
    free(insp);
    /* Verify parent inbox message is sanitized too. */
    {
        pic_store s;
        sqlite3_stmt *q = NULL;
        assert(pic_open_narrow(&s, db) == 0);
        assert(sqlite3_prepare_v2(s.db, "SELECT command FROM pic_inbox WHERE session_id = 'sess-owner'", -1, &q,
                                  NULL) == SQLITE_OK);
        assert(sqlite3_step(q) == SQLITE_ROW);
        const char *line = (const char *)sqlite3_column_text(q, 0);
        assert(line && strstr(line, "RED") && strstr(line, "BIDI") && strstr(line, "LINE2"));
        assert(strstr(line, "\\u001b") == NULL && strchr(line, '\x1b') == NULL);
        assert(strstr(line, "\xe2\x80\xae") == NULL);
        sqlite3_finalize(q);
        pic_close(&s);
    }

    /* 4. Completed "done" subagent MUST remain "done" in SQLite after pic_subagent_shutdown()! */
    pic_subagent_shutdown();
    insp = pic_subagent_inspect_json(db, id, 0, 4096, err, sizeof err);
    assert(insp != NULL);
    assert(strstr(insp, "\"state\":\"done\"") != NULL);
    free(insp);

    /* 5. Cross-session LLM tool boundary: another session on the SAME journal MUST be rejected! */
    pic_subagent_register_tools();
    {
        long long other_eff = create_effect_for_session(db, "sess-other");
        pic_tool_hooks hk;
        pic_tool_args targs;
        char inp[256];
        int is_err = 0;
        char *out;

        memset(&hk, 0, sizeof hk);
        memset(&targs, 0, sizeof targs);
        hk.started = dummy_started;
        hk.journal = db;
        hk.effect = other_eff;

        (void)snprintf(inp, sizeof inp, "{\"id\":\"%s\"}", id);
        hk.input = inp;
        out = pic_tool_named("agent_inspect")->run(NULL, ws, "agent_inspect", &targs, &hk, &is_err);
        assert(is_err == 1 && out && strstr(out, "does not belong") != NULL);
        free(out);

        (void)snprintf(inp, sizeof inp, "{\"id\":\"%s\",\"message\":\"hijack\"}", id);
        hk.input = inp;
        out = pic_tool_named("agent_steer")->run(NULL, ws, "agent_steer", &targs, &hk, &is_err);
        assert(is_err == 1 && out && strstr(out, "does not belong") != NULL);
        free(out);

        (void)snprintf(inp, sizeof inp, "{\"id\":\"%s\",\"action\":\"terminate\"}", id);
        hk.input = inp;
        out = pic_tool_named("agent_stop")->run(NULL, ws, "agent_stop", &targs, &hk, &is_err);
        assert(is_err == 1 && out && strstr(out, "does not belong") != NULL);
        free(out);

        (void)snprintf(inp, sizeof inp, "{\"id\":\"%s\",\"decision\":\"allow\"}", id);
        hk.input = inp;
        out = pic_tool_named("agent_permission")->run(NULL, ws, "agent_permission", &targs, &hk, &is_err);
        assert(is_err == 1 && out && strstr(out, "does not belong") != NULL);
        free(out);
    }

    /* 6. Atomic first-writer-wins: human pic_ask_answer("Deny") beats subsequent pic_subagent_permission("allow")! */
    memset(&mock_cfg, 0, sizeof mock_cfg);
    mock_cfg.ask_perm = 1;
    o.permission_mode = "ask-parent";
    o.deliver_mode = "steer";
    o.max_turns = 0;
    assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);
    {
        char ask_id[PIC_ASK_ID_LEN + 1] = "";
        for (int i = 0; i < 60 && !ask_id[0]; i++) {
            pic_store s;
            sqlite3_stmt *q = NULL;
            assert(pic_open_narrow(&s, db) == 0);
            if (sqlite3_prepare_v2(s.db, "SELECT coalesce(pending_ask_id,'') FROM pic_subagent WHERE id = ?1", -1, &q,
                                   NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
                    (void)snprintf(ask_id, sizeof ask_id, "%s", (const char *)sqlite3_column_text(q, 0));
                }
            }
            sqlite3_finalize(q);
            pic_close(&s);
            if (!ask_id[0]) {
                struct timespec ts = {0, 25000000L};
                (void)nanosleep(&ts, NULL);
            }
        }
        assert(ask_id[0] != '\0');
        /* Human answers Deny in SQLite FIRST. */
        {
            pic_store s;
            assert(pic_open_narrow(&s, db) == 0);
            assert(pic_ask_answer(&s, ask_id, "\"Deny\"", "terminal", NULL) == PIC_ASK_ANSWERED);
            pic_close(&s);
        }
        /* Immediately call in-process pic_subagent_permission("allow") BEFORE the 100ms poll fires!
         * It MUST see PIC_ASK_ALREADY, return -1, and NOT override the human's Deny! */
        assert(pic_subagent_permission(db, id, "allow", NULL, "agent", err, sizeof err) == -1);
        assert(strstr(err, "already decided") != NULL || strstr(err, "no pending permission") != NULL);
        /* Wait for worker to finish turn and verify it received human's reject-once! */
        for (int i = 0; i < 60; i++) {
            insp = pic_subagent_inspect_json(db, id, 0, 4096, err, sizeof err);
            assert(insp != NULL);
            if (strstr(insp, "\"state\":\"done\"") != NULL) {
                free(insp);
                break;
            }
            free(insp);
            struct timespec ts = {0, 50000000L};
            (void)nanosleep(&ts, NULL);
        }
        pthread_mutex_lock(&mock_mu);
        assert(mock_cfg.last_perm_outcome == PIC_ACP_PERM_SELECT);
        assert(strcmp(mock_cfg.last_perm_opt, "reject-once") == 0);
        pthread_mutex_unlock(&mock_mu);
    }

    /* 7. maxTurns enforcement on steer. */
    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    memset(&mock_cfg, 0, sizeof mock_cfg);
    o.permission_mode = "read-only";
    o.deliver_mode = "wait";
    o.max_turns = 1;
    assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);
    assert(pic_subagent_steer(db, id, "turn 2 should fail", 1, 1, NULL, 0, err, sizeof err) == -1);
    assert(strstr(err, "maxTurns") != NULL || strstr(err, "terminated") != NULL);

    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    printf("PASS: fail-closed depth, ask-parent+wait rejection, escape sanitization, shutdown preserves done, "
           "cross-session boundary, atomic first-writer-wins permission, and maxTurns steer guard\n");
}

int main(int argc, char **argv) {
    char tmpl[PATH_MAX];
    char *tmp;
    (void)argc;
    (void)argv;
    pic_acp_pipe_register(&pic_acp_host_pipes);
    (void)snprintf(tmpl, sizeof tmpl, "%s/pic-test-subagent.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    tmp = mkdtemp(tmpl);
    assert(tmp != NULL);
    test_roles_and_trust(tmp);
    test_driver_and_guardrails(tmp);
    test_security_and_lifecycle(tmp);
    pic_subagent_shutdown();
    pic_userdb_close();
    return 0;
}
