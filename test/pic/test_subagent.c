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
#include "events.h"
#include "inbox.h"
#include "net.h"
#include "pic.h"
#include "platform.h"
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
    int emit_rich;
    int emit_progressive_tool;
    int ask_perm;
    char active_model[64];
    double turn_cost;
    double desc_cost;
    char seen_sys[1024];
    char seen_sys_mode[32];
    char seen_prompt[2048];
    char seen_env_depth[64];
    int prompt_count;
} mock_conn;

static struct {
    int supports_sys;
    int slow_ms;
    int emit_escapes;
    int emit_rich;
    int emit_progressive_tool;
    int ask_perm;
    char active_model[64];
    double turn_cost;
    double desc_cost;
    char last_sys[1024];
    char last_sys_mode[32];
    char last_prompt[2048];
    char last_env_depth[64];
    char last_perm_opt[64];
    int last_perm_outcome;
    int fail_resume;
    char last_resumed_sid[128];
    int opens;
    int closes;
    int use_gate;
    int gate_fd;          /* if use_gate on turn 1, mock_prompt blocks in poll([gate_fd, stop_fd], -1) */
    int gate_entered_fd;  /* if use_gate, mock_prompt writes 1 byte when entering turn 1 */
    char prompt_log[48][128];
    size_t prompt_log_n;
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
    c->emit_rich = mock_cfg.emit_rich;
    c->emit_progressive_tool = mock_cfg.emit_progressive_tool;
    c->ask_perm = mock_cfg.ask_perm;
    (void)snprintf(c->active_model, sizeof c->active_model, "%s", mock_cfg.active_model);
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
    (void)snprintf(c->seen_sys_mode, sizeof c->seen_sys_mode, "%s",
                   opts && opts->system_prompt_mode ? opts->system_prompt_mode : "");
    (void)snprintf(mock_cfg.last_sys, sizeof mock_cfg.last_sys, "%s", c->seen_sys);
    (void)snprintf(mock_cfg.last_sys_mode, sizeof mock_cfg.last_sys_mode, "%s", c->seen_sys_mode);
    pthread_mutex_unlock(&mock_mu);
    (void)snprintf(sid, cap, "a2a-sess-1");
    return 0;
}

static int mock_session_load(void *conn, const char *session_id, const pic_acp_session_opts *opts, char *err,
                             size_t errcap) {
    (void)conn;
    (void)opts;
    pthread_mutex_lock(&mock_mu);
    if (mock_cfg.fail_resume) {
        pthread_mutex_unlock(&mock_mu);
        (void)snprintf(err, errcap, "mock resume refused");
        return -1;
    }
    (void)snprintf(mock_cfg.last_resumed_sid, sizeof mock_cfg.last_resumed_sid, "%s", session_id ? session_id : "");
    pthread_mutex_unlock(&mock_mu);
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
    if (mock_cfg.prompt_log_n < sizeof mock_cfg.prompt_log / sizeof mock_cfg.prompt_log[0]) {
        (void)snprintf(mock_cfg.prompt_log[mock_cfg.prompt_log_n++], 128, "%s", c->seen_prompt);
    }
    int turn_num = c->prompt_count;
    int gate_fd = (turn_num == 1 && mock_cfg.use_gate) ? mock_cfg.gate_fd : -1;
    int gate_entered_fd = (turn_num == 1 && mock_cfg.use_gate) ? mock_cfg.gate_entered_fd : -1;
    pthread_mutex_unlock(&mock_mu);

    if (prompt_text && strcmp(prompt_text, "fail-recoverable") == 0) {
        if (out) {
            out->recoverable = 1;
        }
        if (err && errcap) {
            (void)snprintf(err, errcap, "transient upstream 529");
        }
        return -1;
    }
    if (prompt_text && strcmp(prompt_text, "fail-fatal") == 0) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "harness process exited");
        }
        return -1;
    }

    if (gate_fd >= 0) {
        if (gate_entered_fd >= 0) {
            char b = 1;
            (void)!write(gate_entered_fd, &b, 1);
        }
        struct pollfd pfds[2] = {{gate_fd, POLLIN, 0}, {stop_fd, POLLIN, 0}};
        (void)poll(pfds, 2, 5000);
        if (stop_fd >= 0 && pfds[1].revents) {
            out->cancelled = 1;
            (void)snprintf(out->stop_reason, sizeof out->stop_reason, "cancelled");
            return 0;
        }
    }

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

    if (c->emit_progressive_tool && cb && cb->on_tool) {
        pic_acp_tool_event tev;
        memset(&tev, 0, sizeof tev);
        tev.tool_call_id = "tc-prog-1";
        tev.title = "Read File";
        tev.kind = "read";
        tev.status = "pending";
        cb->on_tool(cb->ctx, &tev);
        tev.title = "Read src/acp_wire.h (1 - 20)";
        tev.kind = "";
        tev.status = "in_progress";
        cb->on_tool(cb->ctx, &tev);
        tev.title = "";
        tev.status = "in_progress";
        cb->on_tool(cb->ctx, &tev);
        tev.title = NULL;
        tev.status = "completed";
        cb->on_tool(cb->ctx, &tev);
    }

    if (c->emit_rich) {
        if (cb && cb->on_thought) {
            const char *th = "Inspecting exports...";
            cb->on_thought(cb->ctx, th, strlen(th));
        }
        if (cb && cb->on_tool) {
            pic_acp_tool_event tev;
            memset(&tev, 0, sizeof tev);
            tev.tool_call_id = "tc-rich-1";
            tev.title = "read src/acp.h";
            tev.kind = "read";
            tev.status = "in_progress";
            cb->on_tool(cb->ctx, &tev);
            tev.status = "completed";
            cb->on_tool(cb->ctx, &tev);
        }
        if (cb && cb->on_usage) {
            cb->on_usage(cb->ctx, 24000, 200000, 0.015, 1);
        }
        out->context_used = 24000;
        out->context_size = 200000;
        out->cost_usd = 0.015;
        out->has_cost = 1;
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

static const char *mock_active_model(const void *conn) {
    const mock_conn *c = conn;
    return c ? c->active_model : "";
}

static const pic_sub_driver mock_a2a_driver = {
    .name = "a2a-mock",
    .open = mock_open,
    .session_new = mock_session_new,
    .session_load = mock_session_load,
    .prompt = mock_prompt,
    .cancel = mock_cancel,
    .close = mock_close,
    .supports_system_prompt = mock_supports_sys,
    .prepend_preamble = mock_prepend,
    .agent_name = mock_aname,
    .agent_version = mock_aver,
    .active_model = mock_active_model,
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
    if (pic_open(&s, db_path) != 0) {
        fprintf(stderr, "create_session(%s, %s) pic_open failed: %s\n", db_path, sid, s.err);
        assert(0);
    }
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
    char ws[PATH_MAX], db[PATH_MAX], id1[PIC_SUBAGENT_ID_CAP], id2[PIC_SUBAGENT_ID_CAP], id3[PIC_SUBAGENT_ID_CAP],
        err[PIC_ERR_CAP];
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
    char ws[PATH_MAX], db[PATH_MAX], id[PIC_SUBAGENT_ID_CAP], err[PIC_ERR_CAP];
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

/* ---- test 4: pure event-driven wakeups, default follow_up queue, FIFO queue vs interrupt --- */

typedef struct {
    char lines[256][1024];
    size_t n;
} ev_capture;

static void capture_emit(void *ctx, const char *json) {
    ev_capture *cap = ctx;
    if (cap->n < sizeof cap->lines / sizeof cap->lines[0]) {
        (void)snprintf(cap->lines[cap->n++], sizeof cap->lines[0], "%s", json);
    }
}

static int capture_has(const ev_capture *cap, const char *sub1, const char *sub2) {
    for (size_t i = 0; i < cap->n; i++) {
        if (strstr(cap->lines[i], sub1) && (!sub2 || strstr(cap->lines[i], sub2))) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    const char *db_path;
    char ask_id[PIC_ASK_ID_LEN + 1];
    int ready_fd;
    uint64_t answered_ns;
} ask_answer_arg;

static void *delayed_ask_answer(void *arg) {
    ask_answer_arg *a = arg;
    char b = 0;
    struct pollfd p = {a->ready_fd, POLLIN, 0};
    (void)poll(&p, 1, 2000);
    assert(read(a->ready_fd, &b, 1) == 1);
    /* Give waiter 15 ms to enter poll() on asks.bell, then answer. */
    (void)poll(NULL, 0, 15);
    {
        pic_store s;
        assert(pic_open_narrow(&s, a->db_path) == 0);
        a->answered_ns = pic_platform_get()->mono_ns();
        assert(pic_ask_answer(&s, a->ask_id, "\"Allow\"", "terminal", NULL) == PIC_ASK_ANSWERED);
        pic_close(&s);
    }
    return NULL;
}

static void test_event_driven_and_queue_interrupt(const char *tmp) {
    char ws[PATH_MAX], db[PATH_MAX], id[PIC_SUBAGENT_ID_CAP], err[PIC_ERR_CAP];
    pic_sub_spawn_opts o;
    ev_capture cap;
    pic_store evs;
    pic_events ev;
    int ev_fd;

    (void)snprintf(ws, sizeof ws, "%s/ws_ev", tmp);
    mkdirs(ws);
    (void)snprintf(db, sizeof db, "%s/ev.sqlite", tmp);
    create_session(db, "sess-ev");
    assert(pic_settings_write(pic_settings_find("subagents.maxSpend"), "0", err, sizeof err) == 0);
    assert(pic_settings_write(pic_settings_find("subagents.terseMode"), "false", err, sizeof err) == 0);

    memset(&cap, 0, sizeof cap);
    memset(&evs, 0, sizeof evs);
    pic_events_init(&ev, NULL, NULL, 1, 0);
    ev.emit = capture_emit;
    ev.emit_ctx = &cap;
    evs.events = &ev;
    ev_fd = pic_subagent_event_fd();
    assert(ev_fd >= 0);
    pic_subagent_event_drain(NULL); /* clear any leftover events from prior tests */

    /* 1. Default deliver_mode (NULL) MUST be non-blocking "follow_up" and push subagent_update
     *    events through pic_subagent_event_fd() + queue report in pic_inbox as followUp! */
    {
        int gate[2], entered[2];
        char b = 1;
        assert(pipe(gate) == 0 && pipe(entered) == 0);
        memset(&mock_cfg, 0, sizeof mock_cfg);
        mock_cfg.use_gate = 1;
        mock_cfg.gate_fd = gate[0];
        mock_cfg.gate_entered_fd = entered[1];
        mock_cfg.supports_sys = 1;
        memset(&o, 0, sizeof o);
        o.db_path = db;
        o.workspace = ws;
        o.parent_session = "sess-ev";
        o.task = "turn1-default";
        o.harness = "a2a-endpoint";
        o.protocol = "a2a-mock";
        o.deliver_mode = NULL; /* default MUST be follow_up! */
        assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);

        /* Wait for worker to enter Turn 1 (proves spawn returned BEFORE Turn 1 finished!). */
        {
            struct pollfd ep = {entered[0], POLLIN, 0};
            assert(poll(&ep, 1, 2000) == 1);
            assert(read(entered[0], &b, 1) == 1);
        }

        /* Drain push event fd via poll (zero sleep!): must see state="running", running:1! */
        {
            struct pollfd p = {ev_fd, POLLIN, 0};
            assert(poll(&p, 1, 2000) == 1);
            pic_subagent_event_drain(&evs);
            assert(capture_has(&cap, "\"type\":\"subagent_update\"", "\"state\":\"running\""));
            assert(capture_has(&cap, "\"running\":1", "\"pendingPerm\":0"));
        }

        /* 2. FIFO queue delivery: while Turn 1 is blocked on gate, queue TWO messages (interrupt=0)!
         *    Both MUST be preserved in FIFO order, NEVER overwritten, and run sequentially after Turn 1! */
        assert(pic_subagent_steer(db, id, "queued-1", 0, 0, NULL, 0, err, sizeof err) == 0);
        assert(pic_subagent_steer(db, id, "queued-2", 0, 0, NULL, 0, err, sizeof err) == 0);

        /* Release Turn 1 gate -> Turn 1 finishes & reports, then queued-1 runs & reports, then queued-2! */
        assert(write(gate[1], &b, 1) == 1);

        /* Wait event-driven on ev_fd until state="done" arrives! */
        while (!capture_has(&cap, "\"state\":\"done\"", "\"running\":0")) {
            struct pollfd p = {ev_fd, POLLIN, 0};
            assert(poll(&p, 1, 5000) == 1);
            pic_subagent_event_drain(&evs);
        }

        /* Verify exact FIFO order across all 3 turns! */
        pthread_mutex_lock(&mock_mu);
        assert(mock_cfg.prompt_log_n == 3);
        assert(strcmp(mock_cfg.prompt_log[0], "turn1-default") == 0);
        assert(strcmp(mock_cfg.prompt_log[1], "queued-1") == 0);
        assert(strcmp(mock_cfg.prompt_log[2], "queued-2") == 0);
        pthread_mutex_unlock(&mock_mu);

        /* Verify all 3 reports queued in parent pic_inbox as streamingBehavior="followUp"! */
        {
            pic_store s;
            sqlite3_stmt *q = NULL;
            int cnt = 0;
            assert(pic_open_narrow(&s, db) == 0);
            assert(sqlite3_prepare_v2(
                       s.db,
                       "SELECT count(*) FROM pic_inbox WHERE session_id = 'sess-ev'"
                       " AND json_extract(command, '$.streamingBehavior') = 'followUp'",
                       -1, &q, NULL) == SQLITE_OK);
            assert(sqlite3_step(q) == SQLITE_ROW);
            cnt = sqlite3_column_int(q, 0);
            sqlite3_finalize(q);
            pic_close(&s);
            assert(cnt == 3);
        }
        close(gate[0]);
        close(gate[1]);
        close(entered[0]);
        close(entered[1]);
    }

    /* 3. Interrupt delivery: while Turn 1 is blocked on gate, interrupt (interrupt=1) cancels Turn 1
     *    immediately via stop_pipe and runs the interrupting message! */
    pic_subagent_shutdown();
    {
        int gate[2], entered[2];
        char b = 1;
        uint64_t t0, elapsed_ms;
        assert(pipe(gate) == 0 && pipe(entered) == 0);
        memset(&mock_cfg, 0, sizeof mock_cfg);
        mock_cfg.use_gate = 1;
        mock_cfg.gate_fd = gate[0];
        mock_cfg.gate_entered_fd = entered[1];
        mock_cfg.supports_sys = 1;
        o.task = "slow-turn-to-interrupt";
        assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);
        {
            struct pollfd ep = {entered[0], POLLIN, 0};
            assert(poll(&ep, 1, 5000) == 1);
            assert(read(entered[0], &b, 1) == 1);
        }
        /* Queue one message, then interrupt -> interrupt preempts both Turn 1 AND pending queue! */
        assert(pic_subagent_steer(db, id, "stale-queued", 0, 0, NULL, 0, err, sizeof err) == 0);
        t0 = pic_platform_get()->mono_ns();
        assert(pic_subagent_steer(db, id, "urgent-interrupt", 1, 1, NULL, 0, err, sizeof err) == 0);
        elapsed_ms = (pic_platform_get()->mono_ns() - t0) / 1000000u;
        assert(elapsed_ms < 2000); /* mock_prompt gate timeout is 5000ms; <2000ms proves immediate cancel */
        pthread_mutex_lock(&mock_mu);
        assert(mock_cfg.prompt_log_n == 2);
        assert(strcmp(mock_cfg.prompt_log[0], "slow-turn-to-interrupt") == 0);
        assert(strcmp(mock_cfg.prompt_log[1], "urgent-interrupt") == 0);
        pthread_mutex_unlock(&mock_mu);
        close(gate[0]);
        close(gate[1]);
        close(entered[0]);
        close(entered[1]);
    }

    /* 4. Fast OS-bell wakeup on pic_ask_wait (<50 ms, proving zero 100 ms sleep polling)! */
    {
        pic_store s;
        pic_ask_new an;
        ask_answer_arg arg;
        int ready[2];
        pthread_t th;
        char st[24] = "", *val = NULL;
        uint64_t wake_ms;
        char b = 1;
        assert(pipe(ready) == 0);
        assert(pic_open_narrow(&s, db) == 0);
        memset(&an, 0, sizeof an);
        an.key = "ev-ask-bell-test";
        an.session = "sess-ev";
        an.kind = "select";
        an.title = "Bell test";
        an.options = "[\"Allow\",\"Deny\"]";
        memset(&arg, 0, sizeof arg);
        arg.db_path = db;
        arg.ready_fd = ready[0];
        assert(pic_ask_open(&s, &an, arg.ask_id) == 0);
        assert(pthread_create(&th, NULL, delayed_ask_answer, &arg) == 0);
        assert(write(ready[1], &b, 1) == 1);
        assert(pic_ask_wait(&s, arg.ask_id, st, sizeof st, &val) == 0);
        wake_ms = (pic_platform_get()->mono_ns() - arg.answered_ns) / 1000000u;
        assert(strcmp(st, "answered") == 0 && val && strcmp(val, "\"Allow\"") == 0);
        assert(wake_ms < 50);
        free(val);
        pic_close(&s);
        pthread_join(th, NULL);
        close(ready[0]);
        close(ready[1]);
    }

    assert(pic_settings_write(pic_settings_find("subagents.terseMode"), "true", err, sizeof err) == 0);
    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    printf("PASS: event-driven push pipe, default follow_up queued reports, FIFO queue vs interrupt, and <50ms OS bell wakeup\n");
}

typedef struct {
    int worker_saw_main;
    int worker_saw_ev_main;
    int worker_saw_side_any;
} bg_check_arg;

static void *bg_main_thread_check(void *arg) {
    bg_check_arg *a = arg;
    a->worker_saw_main = pic_is_main_thread();
    a->worker_saw_ev_main = pic_events_is_main_thread();
    a->worker_saw_side_any = pic_side_any();
    /* Calling pic_side_poll on a worker thread must be a strict no-op (never drain pic_push_fd). */
    pic_side_poll(0);
    return NULL;
}

static void test_review_regressions(const char *tmp) {
    char ws[PATH_MAX], db[PATH_MAX], id[PIC_SUBAGENT_ID_CAP], err[PIC_ERR_CAP];
    pic_sub_spawn_opts o;
    ev_capture cap;
    pic_store evs;
    pic_events ev;
    int ev_fd;

    (void)snprintf(ws, sizeof ws, "%s/ws_reg", tmp);
    mkdirs(ws);
    (void)snprintf(db, sizeof db, "%s/reg.sqlite", tmp);
    create_session(db, "sess-reg");
    assert(pic_settings_write(pic_settings_find("subagents.maxSpend"), "0", err, sizeof err) == 0);
    assert(pic_settings_write(pic_settings_find("subagents.terseMode"), "false", err, sizeof err) == 0);

    /* 1. Main-thread identity is decoupled from ev_active != NULL and blocks background threads
     *    from polling or draining pic_push_fd. */
    pic_main_thread_mark();
    pic_events_set_active(NULL);
    assert(pic_is_main_thread() == 1);
    assert(pic_events_is_main_thread() == 1);
    {
        int pfd = pic_subagent_event_fd();
        bg_check_arg ba;
        pthread_t th;
        assert(pfd >= 0);
        memset(&ba, 0, sizeof ba);
        ba.worker_saw_main = 1;
        ba.worker_saw_ev_main = 1;
        ba.worker_saw_side_any = 1;
        assert(pthread_create(&th, NULL, bg_main_thread_check, &ba) == 0);
        pthread_join(th, NULL);
        assert(ba.worker_saw_main == 0);
        assert(ba.worker_saw_ev_main == 0);
        assert(ba.worker_saw_side_any == 0);
    }

    /* 2. pic_interrupt_notify() must save and restore errno (signal-handler safety). */
    {
        (void)pic_interrupt_fd();
        errno = EAGAIN;
        pic_interrupt_notify();
        assert(errno == EAGAIN);
        pic_interrupt_reset();
    }

    memset(&cap, 0, sizeof cap);
    memset(&evs, 0, sizeof evs);
    pic_events_init(&ev, NULL, NULL, 1, 0);
    ev.emit = capture_emit;
    ev.emit_ctx = &cap;
    evs.events = &ev;
    ev_fd = pic_subagent_event_fd();
    assert(ev_fd >= 0);
    pic_subagent_event_drain(NULL);

    /* 3. Cross-process pic_subagent_ctrl overflow (> SA_QUEUE_MAX = 16) never drops rows and
     *    prunes acked rows cleanly; cross-process pic_subagent_steer rejects queue overflow. */
    {
        int gate[2], entered[2];
        char b = 1;
        assert(pipe(gate) == 0 && pipe(entered) == 0);
        memset(&mock_cfg, 0, sizeof mock_cfg);
        mock_cfg.use_gate = 1;
        mock_cfg.gate_fd = gate[0];
        mock_cfg.gate_entered_fd = entered[1];
        mock_cfg.supports_sys = 1;
        memset(&o, 0, sizeof o);
        o.db_path = db;
        o.workspace = ws;
        o.parent_session = "sess-reg";
        o.task = "ctrl-init";
        o.harness = "a2a-endpoint";
        o.protocol = "a2a-mock";
        o.max_turns = 40;
        assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);
        {
            struct pollfd ep = {entered[0], POLLIN, 0};
            assert(poll(&ep, 1, 2000) == 1);
            assert(read(entered[0], &b, 1) == 1);
        }

        /* Insert 18 cross-process queued steers (> SA_QUEUE_MAX = 16) into pic_subagent_ctrl,
         * ring the bell, then release Turn 1. ALL 18 must run in exact FIFO order without drop! */
        {
            pic_store s;
            sqlite3_stmt *q = NULL;
            char bell[PATH_MAX];
            int bfd;
            assert(pic_open_narrow(&s, db) == 0);
            assert(pic_begin(&s) == 0);
            for (int k = 1; k <= 18; k++) {
                char msg[64];
                (void)snprintf(msg, sizeof msg, "xproc-%02d", k);
                assert(sqlite3_prepare_v2(
                           s.db,
                           "INSERT INTO pic_subagent_ctrl(subagent_id, action, message, interrupt, created_ms, acked)"
                           " VALUES(?1, 'steer', ?2, 0, 1, 0)",
                           -1, &q, NULL) == SQLITE_OK);
                sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
                sqlite3_bind_text(q, 2, msg, -1, SQLITE_STATIC);
                assert(sqlite3_step(q) == SQLITE_DONE);
                sqlite3_finalize(q);
                q = NULL;
            }
            assert(pic_commit(&s) == 0);
            pic_close(&s);

            (void)snprintf(bell, sizeof bell, "%s.pic-leases/subagents.ctrl.bell", db);
            bfd = open(bell, O_WRONLY | O_CREAT | O_APPEND, 0600);
            if (bfd >= 0) {
                (void)!write(bfd, "1", 1);
                close(bfd);
            }
        }
        assert(write(gate[1], &b, 1) == 1);
        for (;;) {
            size_t seen_turns;
            int last_done;
            pthread_mutex_lock(&mock_mu);
            seen_turns = mock_cfg.prompt_log_n;
            pthread_mutex_unlock(&mock_mu);
            last_done = cap.n > 0 && strstr(cap.lines[cap.n - 1], "\"state\":\"done\"") != NULL &&
                        strstr(cap.lines[cap.n - 1], "\"running\":0") != NULL;
            if (seen_turns >= 19 && last_done) {
                break;
            }
            {
                struct pollfd p = {ev_fd, POLLIN, 0};
                assert(poll(&p, 1, 5000) == 1);
                pic_subagent_event_drain(&evs);
            }
        }
        pthread_mutex_lock(&mock_mu);
        assert(mock_cfg.prompt_log_n == 19);
        assert(strcmp(mock_cfg.prompt_log[0], "ctrl-init") == 0);
        for (int k = 1; k <= 18; k++) {
            char exp[64];
            (void)snprintf(exp, sizeof exp, "xproc-%02d", k);
            assert(strcmp(mock_cfg.prompt_log[k], exp) == 0);
        }
        pthread_mutex_unlock(&mock_mu);

        /* Verify acked rows were pruned cleanly. */
        {
            pic_store s;
            sqlite3_stmt *q = NULL;
            int cnt = -1;
            assert(pic_open_narrow(&s, db) == 0);
            assert(sqlite3_prepare_v2(s.db, "SELECT count(*) FROM pic_subagent_ctrl WHERE subagent_id = ?1", -1, &q,
                                      NULL) == SQLITE_OK);
            sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
            assert(sqlite3_step(q) == SQLITE_ROW);
            cnt = sqlite3_column_int(q, 0);
            sqlite3_finalize(q);
            pic_close(&s);
            assert(cnt == 0);
        }

        /* Cross-process queue rejection: insert a non-live running row, queue 16 via API, 17th must fail. */
        {
            pic_store s;
            assert(pic_open_narrow(&s, db) == 0);
            assert(sqlite3_exec(
                       s.db,
                       "INSERT INTO pic_subagent(id, parent_session, harness, task, context_mode, permission_mode,"
                       " deliver_mode, state, created_ms, updated_ms) VALUES('sa_remote_q', 'sess-reg', 'a2a-mock',"
                       " 'remote', 'fresh', 'read-only', 'follow_up', 'running', 1, 1)",
                       NULL, NULL, NULL) == SQLITE_OK);
            pic_close(&s);
            for (int k = 1; k <= 16; k++) {
                char msg[32];
                (void)snprintf(msg, sizeof msg, "rem-%d", k);
                assert(pic_subagent_steer(db, "sa_remote_q", msg, 0, 0, NULL, 0, err, sizeof err) == 0);
            }
            assert(pic_subagent_steer(db, "sa_remote_q", "rem-17", 0, 0, NULL, 0, err, sizeof err) != 0);
            assert(strstr(err, "queue is full") != NULL);
        }

        close(gate[0]);
        close(gate[1]);
        close(entered[0]);
        close(entered[1]);
    }

    /* 4. Rapid pic_subagent_steer(..., wait=1) must never return early before the steered turn finishes. */
    pic_subagent_shutdown();
    {
        memset(&mock_cfg, 0, sizeof mock_cfg);
        mock_cfg.supports_sys = 1;
        memset(&o, 0, sizeof o);
        o.db_path = db;
        o.workspace = ws;
        o.parent_session = "sess-reg";
        o.task = "rapid-0";
        o.harness = "a2a-endpoint";
        o.protocol = "a2a-mock";
        o.max_turns = 25;
        assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);
        for (int k = 1; k <= 10; k++) {
            char msg[32];
            (void)snprintf(msg, sizeof msg, "rapid-%d", k);
            assert(pic_subagent_steer(db, id, msg, 0, 1, NULL, 0, err, sizeof err) == 0);
            pthread_mutex_lock(&mock_mu);
            assert(mock_cfg.prompt_log_n >= (size_t)(k + 1));
            assert(strcmp(mock_cfg.prompt_log[k], msg) == 0);
            pthread_mutex_unlock(&mock_mu);
        }
        assert(pic_subagent_steer(db, id, "rapid-intr", 1, 1, NULL, 0, err, sizeof err) == 0);
        pthread_mutex_lock(&mock_mu);
        assert(mock_cfg.prompt_log_n >= 12);
        assert(strcmp(mock_cfg.prompt_log[mock_cfg.prompt_log_n - 1], "rapid-intr") == 0);
        pthread_mutex_unlock(&mock_mu);
    }

    /* 5. sa_ctrl_listener falls back cleanly (does not hang) when p->watch == NULL. */
    pic_subagent_shutdown();
    {
        const pic_platform *orig = pic_platform_get();
        pic_platform no_watch = *orig;
        no_watch.watch = NULL;
        no_watch.watch_clear = NULL;
        no_watch.watch_end = NULL;
        pic_platform_set(&no_watch);

        memset(&cap, 0, sizeof cap);
        pic_subagent_event_drain(NULL);
        memset(&mock_cfg, 0, sizeof mock_cfg);
        mock_cfg.supports_sys = 1;
        o.task = "nowatch-init";
        assert(pic_subagent_spawn(&o, id, sizeof id, err, sizeof err) == 0);
        while (!capture_has(&cap, "\"state\":\"done\"", "\"running\":0")) {
            struct pollfd p = {ev_fd, POLLIN, 0};
            assert(poll(&p, 1, 3000) == 1);
            pic_subagent_event_drain(&evs);
        }
        /* Insert a cross-process steer directly without touching any OS watch; listener must pick it up! */
        {
            pic_store s;
            sqlite3_stmt *q = NULL;
            assert(pic_open_narrow(&s, db) == 0);
            assert(pic_begin(&s) == 0);
            assert(sqlite3_prepare_v2(
                       s.db,
                       "INSERT INTO pic_subagent_ctrl(subagent_id, action, message, interrupt, created_ms, acked)"
                       " VALUES(?1, 'steer', 'nowatch-steer', 0, 1, 0)",
                       -1, &q, NULL) == SQLITE_OK);
            sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
            assert(sqlite3_step(q) == SQLITE_DONE);
            sqlite3_finalize(q);
            assert(pic_commit(&s) == 0);
            pic_close(&s);
        }
        memset(&cap, 0, sizeof cap);
        while (!capture_has(&cap, "\"state\":\"done\"", "\"running\":0")) {
            struct pollfd p = {ev_fd, POLLIN, 0};
            assert(poll(&p, 1, 3000) == 1);
            pic_subagent_event_drain(&evs);
        }
        pthread_mutex_lock(&mock_mu);
        assert(mock_cfg.prompt_log_n == 2);
        assert(strcmp(mock_cfg.prompt_log[1], "nowatch-steer") == 0);
        pthread_mutex_unlock(&mock_mu);

        pic_subagent_shutdown();
        pic_platform_set(orig);
    }

    assert(pic_settings_write(pic_settings_find("subagents.terseMode"), "true", err, sizeof err) == 0);
    assert(mock_cfg.opens == mock_cfg.closes);
    printf("PASS: review regressions (main-thread guard, errno, ctrl overflow/prune, wait=1 race, watch=NULL fallback)\n");
}

/* ---- test 6: Slice A (slugs, kind/transport, suffix resolve, inline/global systemPrompt,
 *              usage/transcript/rich deltas, Portal Mode, legacy ALTER TABLE migration) ------- */

typedef struct {
    const char *db_path;
    const char *ws;
    char id[PIC_SUBAGENT_ID_CAP];
    int rc;
} race_spawn_arg;

static void *race_spawn_worker(void *arg) {
    race_spawn_arg *a = arg;
    pic_sub_spawn_opts o;
    char err[PIC_ERR_CAP] = "";
    memset(&o, 0, sizeof o);
    o.db_path = a->db_path;
    o.workspace = a->ws;
    o.parent_session = "sess-race";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.name = "race-slug";
    o.task = "concurrent spawn";
    o.deliver_mode = "wait";
    a->rc = pic_subagent_spawn(&o, a->id, sizeof a->id, err, sizeof err);
    return NULL;
}

static void test_slice_a_ux_wire(const char *tmp) {
    char ws[PATH_MAX], db[PATH_MAX], legacy_db[PATH_MAX], err[PIC_ERR_CAP];
    char id1[PIC_SUBAGENT_ID_CAP], id2[PIC_SUBAGENT_ID_CAP], id3[PIC_SUBAGENT_ID_CAP];
    pic_sub_spawn_opts o;
    ev_capture cap;
    pic_store evs;
    pic_events ev;
    int ev_fd;
    char *s, *insp, *list;

    (void)snprintf(ws, sizeof ws, "%s/ws_ux", tmp);
    mkdirs(ws);
    (void)snprintf(db, sizeof db, "%s/ux.sqlite", tmp);
    create_session(db, "sess-ux");
    assert(pic_settings_write(pic_settings_find("subagents.maxSpend"), "0", err, sizeof err) == 0);
    assert(pic_settings_write(pic_settings_find("subagents.terseMode"), "true", err, sizeof err) == 0);
    assert(pic_settings_write(pic_settings_find("subagents.systemPrompt"), "", err, sizeof err) == 0);

    /* 1. Strict ID validation (new slugs + legacy sa-03600ffc accepted; traversal/extra slashes rejected). */
    assert(pic_sub_id_valid("claude/acp-exports") == 1);
    assert(pic_sub_id_valid("pic-fork/debug-tests") == 1);
    assert(pic_sub_id_valid("sa-03600ffc") == 1);
    assert(pic_sub_id_valid("") == 0);
    assert(pic_sub_id_valid("../escape") == 0);
    assert(pic_sub_id_valid("a/..b") == 0);
    assert(pic_sub_id_valid("/leading") == 0);
    assert(pic_sub_id_valid("trailing/") == 0);
    assert(pic_sub_id_valid("a//b") == 0);
    assert(pic_sub_id_valid("a/b/c") == 0);
    assert(pic_sub_id_valid("Upper/case") == 0);

    /* 2. Prompt composition (terse + global + role + inline, and override). */
    s = pic_sub_compose_prompt_ex(1, "GLOBAL_RULE", "ROLE_RULE", "INLINE_RULE", "append");
    assert(s && strstr(s, "not a human") && strstr(s, "GLOBAL_RULE") && strstr(s, "ROLE_RULE") &&
           strstr(s, "INLINE_RULE"));
    assert(strstr(s, "not a human") < strstr(s, "GLOBAL_RULE"));
    assert(strstr(s, "GLOBAL_RULE") < strstr(s, "ROLE_RULE"));
    assert(strstr(s, "ROLE_RULE") < strstr(s, "INLINE_RULE"));
    free(s);
    s = pic_sub_compose_prompt_ex(1, "GLOBAL_RULE", "ROLE_RULE", "ONLY_INLINE", "override");
    assert(s && strcmp(s, "ONLY_INLINE") == 0);
    free(s);

    /* 3. Descriptive slug generation, dedup (-2), pic-fork prefix, kind/transport, and suffix lookup! */
    memset(&cap, 0, sizeof cap);
    memset(&evs, 0, sizeof evs);
    pic_events_init(&ev, NULL, NULL, 1, 0);
    ev.emit = capture_emit;
    ev.emit_ctx = &cap;
    evs.events = &ev;
    ev_fd = pic_subagent_event_fd();
    assert(ev_fd >= 0);
    pic_subagent_event_drain(NULL);
    pic_events_set_active(&ev);

    assert(pic_settings_write(pic_settings_find("subagents.systemPrompt"), "Always cite line numbers.", err,
                              sizeof err) == 0);
    memset(&mock_cfg, 0, sizeof mock_cfg);
    mock_cfg.supports_sys = 1;
    mock_cfg.emit_rich = 1;
    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-ux";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.name = "ACP Exports!";
    o.task = "summarize acp exports";
    o.system_prompt = "Focus on src/acp.h.";
    o.deliver_mode = "wait";
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    assert(strcmp(id1, "a2a-endpoint/acp-exports") == 0);
    assert(strstr(mock_cfg.last_sys, "not a human") != NULL);
    assert(strstr(mock_cfg.last_sys, "Always cite line numbers.") != NULL);
    assert(strstr(mock_cfg.last_sys, "Focus on src/acp.h.") != NULL);
    assert(strcmp(mock_cfg.last_sys_mode, "append") == 0);

    /* Drain push events and verify rich telemetry + incremental deltas! */
    pic_subagent_event_drain(&evs);
    pic_events_set_active(NULL);
    assert(capture_has(&cap, "\"kind\":\"subharness\"", "\"transport\":\"stdio\""));
    assert(capture_has(&cap, "\"deltaKind\":\"user\"", "\"delta\":\"summarize acp exports\""));
    assert(capture_has(&cap, "\"deltaKind\":\"thought\"", "\"delta\":\"Inspecting exports...\""));
    assert(capture_has(&cap, "\"deltaKind\":\"tool\"", "\"activeTool\":\"read src/acp.h\""));
    assert(capture_has(&cap, "\"deltaKind\":\"text\"", "\"delta\":\"A2A_OK\""));
    assert(capture_has(&cap, "\"contextUsed\":24000", "\"contextSize\":200000"));

    /* Inspect by unique suffix ("acp-exports") -> resolves to "a2a-endpoint/acp-exports" and includes transcript! */
    insp = pic_subagent_inspect_json(db, "acp-exports", 0, 4096, err, sizeof err);
    assert(insp != NULL);
    assert(strstr(insp, "\"id\":\"a2a-endpoint/acp-exports\"") != NULL);
    assert(strstr(insp, "\"kind\":\"subharness\"") != NULL);
    assert(strstr(insp, "\"transport\":\"stdio\"") != NULL);
    assert(strstr(insp, "\"toolCount\":1") != NULL);
    assert(strstr(insp, "\"contextUsed\":24000") != NULL);
    assert(strstr(insp, "\"contextSize\":200000") != NULL);
    assert(strstr(insp, "\"transcript\":[") != NULL);
    assert(strstr(insp, "\"kind\":\"thought\",\"text\":\"Inspecting exports...\"") != NULL);
    assert(strstr(insp, "\"kind\":\"tool\"") != NULL && strstr(insp, "\"title\":\"read src/acp.h\"") != NULL);
    assert(strstr(insp, "\"kind\":\"assistant\",\"text\":\"A2A_OK\"") != NULL);
    free(insp);

    /* Second spawn with same name deduplicates to -2; override mode skips terse & global! */
    o.system_prompt = "STRICT_OVERRIDE_ONLY";
    o.system_prompt_mode = "override";
    assert(pic_subagent_spawn(&o, id2, sizeof id2, err, sizeof err) == 0);
    assert(strcmp(id2, "a2a-endpoint/acp-exports-2") == 0);
    assert(strcmp(mock_cfg.last_sys, "STRICT_OVERRIDE_ONLY") == 0);
    assert(strcmp(mock_cfg.last_sys_mode, "override") == 0);

    /* Built-in "pic" with context="fork" produces "pic-fork/<slug>" and kind="subagent"! */
    o.harness = "pic";
    o.context_mode = "fork";
    o.name = "debug-tests";
    o.system_prompt = NULL;
    o.system_prompt_mode = NULL;
    assert(pic_subagent_spawn(&o, id3, sizeof id3, err, sizeof err) == 0);
    assert(strcmp(id3, "pic-fork/debug-tests") == 0);
    insp = pic_subagent_inspect_json(db, "debug-tests", 0, 4096, err, sizeof err);
    assert(insp != NULL && strstr(insp, "\"kind\":\"subagent\"") != NULL &&
           strstr(insp, "\"contextMode\":\"fork\"") != NULL);
    free(insp);

    /* Ambiguous suffix check: spawn another harness with same suffix "debug-tests" -> inspect("debug-tests") fails! */
    o.harness = "a2a-endpoint";
    o.context_mode = "fresh";
    o.name = "debug-tests";
    {
        char id4[PIC_SUBAGENT_ID_CAP];
        assert(pic_subagent_spawn(&o, id4, sizeof id4, err, sizeof err) == 0);
        assert(strcmp(id4, "a2a-endpoint/debug-tests") == 0);
    }
    assert(pic_subagent_inspect_json(db, "debug-tests", 0, 4096, err, sizeof err) == NULL);
    assert(strstr(err, "ambiguous") != NULL);

    /* 4. Portal Mode: opens idle with no task, default permissionMode="allow", skips terse preamble,
     *    steered turn returns to "idle", and inserts ZERO rows into parent pic_inbox! */
    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    create_session(db, "sess-portal");
    assert(pic_settings_write(pic_settings_find("subagents.systemPrompt"), "", err, sizeof err) == 0);
    memset(&mock_cfg, 0, sizeof mock_cfg);
    mock_cfg.supports_sys = 1;
    mock_cfg.emit_rich = 1;
    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-portal";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.portal = 1;
    o.task = NULL;
    o.name = "live-portal";
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    assert(strcmp(id1, "a2a-endpoint/live-portal") == 0);
    assert(strstr(mock_cfg.last_sys, "not a human") == NULL); /* portal skips terse preamble */
    insp = pic_subagent_inspect_json(db, id1, 0, 4096, err, sizeof err);
    assert(insp != NULL);
    assert(strstr(insp, "\"state\":\"idle\"") != NULL);
    assert(strstr(insp, "\"deliverMode\":\"portal\"") != NULL);
    assert(strstr(insp, "\"permissionMode\":\"allow\"") != NULL);
    free(insp);
    {
        char st[32] = "";
        assert(pic_subagent_steer(db, "live-portal", "hello portal", 0, 1, st, sizeof st, err, sizeof err) == 0);
        assert(strcmp(st, "idle") == 0); /* returns to idle, NOT done! */
    }
    /* Verify ZERO parent inbox rows were queued for sess-portal! */
    {
        pic_store sdb;
        sqlite3_stmt *q = NULL;
        int cnt = -1;
        assert(pic_open_narrow(&sdb, db) == 0);
        assert(sqlite3_prepare_v2(sdb.db, "SELECT count(*) FROM pic_inbox WHERE session_id = 'sess-portal'", -1, &q,
                                  NULL) == SQLITE_OK);
        assert(sqlite3_step(q) == SQLITE_ROW);
        cnt = sqlite3_column_int(q, 0);
        sqlite3_finalize(q);
        pic_close(&sdb);
        assert(cnt == 0);
    }

    /* 5. Graceful migration & read-only legacy fallback (chmod 0444) for older pic_subagent schema. */
    (void)snprintf(legacy_db, sizeof legacy_db, "%s/legacy.sqlite", tmp);
    create_session(legacy_db, "sess-old");
    {
        sqlite3 *ldb = NULL;
        assert(sqlite3_open(legacy_db, &ldb) == SQLITE_OK);
        assert(sqlite3_exec(
                   ldb,
                   "DROP TABLE IF EXISTS pic_subagent;"
                   "CREATE TABLE pic_subagent("
                   " id TEXT PRIMARY KEY, parent_session TEXT NOT NULL, parent_effect INTEGER NOT NULL DEFAULT 0,"
                   " harness TEXT NOT NULL, protocol TEXT NOT NULL DEFAULT 'acp', agent_name TEXT,"
                   " title TEXT, task TEXT NOT NULL, role_name TEXT, model TEXT,"
                   " context_mode TEXT NOT NULL, permission_mode TEXT NOT NULL, deliver_mode TEXT NOT NULL,"
                   " state TEXT NOT NULL CHECK(state IN ('running','requires_action','idle','done','stopped','failed')),"
                   " child_session_id TEXT, output_text TEXT, output_truncated INTEGER NOT NULL DEFAULT 0,"
                   " tool_summary TEXT, descendants_json TEXT, pending_perm_json TEXT, pending_ask_id TEXT,"
                   " error TEXT, turns INTEGER NOT NULL DEFAULT 0, input_tokens INTEGER NOT NULL DEFAULT 0,"
                   " output_tokens INTEGER NOT NULL DEFAULT 0, cost_usd REAL NOT NULL DEFAULT 0.0,"
                   " has_cost INTEGER NOT NULL DEFAULT 0, created_ms INTEGER NOT NULL, updated_ms INTEGER NOT NULL,"
                   " finished_ms INTEGER, ctrl_seq INTEGER NOT NULL DEFAULT 0, ctrl_action TEXT,"
                   " ctrl_message TEXT, ctrl_interrupt INTEGER NOT NULL DEFAULT 1, ctrl_ack_seq INTEGER NOT NULL DEFAULT 0);"
                   "INSERT INTO pic_subagent(id, parent_session, harness, title, task, context_mode, permission_mode,"
                   " deliver_mode, state, output_text, created_ms, updated_ms)"
                   " VALUES('sa-03600ffc', 'sess-old', 'claude', 'Old run', 'old task', 'fresh', 'read-only',"
                   " 'follow_up', 'done', 'LEGACY_OK', 1000, 2000);",
                   NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(ldb);
    }
    /* First test read-only (0444) legacy DB: list & inspect MUST succeed without ALTER TABLE! */
    assert(chmod(legacy_db, 0444) == 0);
    list = pic_subagent_list_json(legacy_db, NULL, 1, err, sizeof err);
    assert(list != NULL);
    assert(strstr(list, "\"id\":\"sa-03600ffc\"") != NULL);
    assert(strstr(list, "\"kind\":\"subharness\"") != NULL);
    assert(strstr(list, "\"transport\":\"stdio\"") != NULL);
    free(list);
    insp = pic_subagent_inspect_json(legacy_db, "sa-03600ffc", 0, 4096, err, sizeof err);
    assert(insp != NULL && strstr(insp, "LEGACY_OK") != NULL && strstr(insp, "\"transcript\":[]") != NULL);
    free(insp);
    /* Now make writable again and verify full open (pic_open) migrates columns cleanly! */
    assert(chmod(legacy_db, 0600) == 0);
    {
        pic_store ms;
        assert(pic_open(&ms, legacy_db) == 0);
        pic_close(&ms);
    }
    list = pic_subagent_list_json(legacy_db, NULL, 1, err, sizeof err);
    assert(list != NULL && strstr(list, "\"id\":\"sa-03600ffc\"") != NULL);
    free(list);

    /* 6. Review regressions: foo..bar prefix sanitization, maxConcurrent on live idle portals,
     *    cross-session exact-id must not block another session's suffix lookup, and concurrent slug dedup. */
    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);

    /* 6a. Harness containing ".." produces valid addressable slug without "..". */
    memset(&mock_cfg, 0, sizeof mock_cfg);
    mock_cfg.supports_sys = 1;
    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-ux";
    o.harness = "foo..bar";
    o.protocol = "a2a-mock";
    o.name = "check-dots";
    o.task = "dot test";
    o.deliver_mode = "wait";
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    assert(pic_sub_id_valid(id1) == 1 && strstr(id1, "..") == NULL);
    assert(strcmp(id1, "foo.bar/check-dots") == 0);

    /* 6b. Live idle Portal Mode sessions count against subagents.maxConcurrent. */
    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    create_session(db, "sess-pconc");
    assert(pic_settings_write(pic_settings_find("subagents.maxConcurrent"), "1", err, sizeof err) == 0);
    memset(&mock_cfg, 0, sizeof mock_cfg);
    mock_cfg.supports_sys = 1;
    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-pconc";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.portal = 1;
    o.name = "p1";
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    o.name = "p2";
    assert(pic_subagent_spawn(&o, id2, sizeof id2, err, sizeof err) == -1);
    assert(strstr(err, "concurrent") != NULL);
    assert(pic_settings_write(pic_settings_find("subagents.maxConcurrent"), "4", err, sizeof err) == 0);

    /* 6c. Cross-session exact ID ("audit" in sess-a) must NOT block sess-b's suffix lookup ("audit" -> "a2a-endpoint/audit"). */
    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    create_session(db, "sess-a");
    {
        pic_store sdb;
        assert(pic_open_narrow(&sdb, db) == 0);
        assert(sqlite3_exec(
                   sdb.db,
                   "INSERT INTO pic_subagent(id, parent_session, harness, task, context_mode, permission_mode,"
                   " deliver_mode, state, created_ms, updated_ms)"
                   " VALUES('audit', 'sess-a', 'a2a-endpoint', 'sess-a exact', 'fresh', 'read-only',"
                   " 'follow_up', 'done', 1000, 1000)",
                   NULL, NULL, NULL) == SQLITE_OK);
        pic_close(&sdb);
    }
    {
        long long eff_b = create_effect_for_session(db, "sess-b");
        pic_tool_hooks hk;
        pic_tool_args targs;
        int is_err = 0;
        char *tout;
        memset(&mock_cfg, 0, sizeof mock_cfg);
        mock_cfg.supports_sys = 1;
        memset(&o, 0, sizeof o);
        o.db_path = db;
        o.workspace = ws;
        o.parent_session = "sess-b";
        o.harness = "a2a-endpoint";
        o.protocol = "a2a-mock";
        o.name = "audit";
        o.task = "sess-b audit";
        o.deliver_mode = "wait";
        assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
        assert(strcmp(id1, "a2a-endpoint/audit") == 0);

        memset(&hk, 0, sizeof hk);
        memset(&targs, 0, sizeof targs);
        hk.started = dummy_started;
        hk.journal = db;
        hk.effect = eff_b;
        hk.input = "{\"id\":\"audit\"}";
        tout = pic_tool_named("agent_inspect")->run(NULL, ws, "agent_inspect", &targs, &hk, &is_err);
        assert(is_err == 0 && tout && strstr(tout, "a2a-endpoint/audit") != NULL);
        free(tout);
    }

    /* 6d. Atomic concurrent slug generation & dedup: 4 parallel spawns with same name -> 4 unique IDs! */
    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    {
        char race_db[PATH_MAX];
        pthread_t th[4];
        race_spawn_arg args[4];
        (void)snprintf(race_db, sizeof race_db, "%s/race.sqlite", tmp);
        create_session(race_db, "sess-race");
        memset(&mock_cfg, 0, sizeof mock_cfg);
        mock_cfg.supports_sys = 1;
        for (int i = 0; i < 4; i++) {
            memset(&args[i], 0, sizeof args[i]);
            args[i].db_path = race_db;
            args[i].ws = ws;
            assert(pthread_create(&th[i], NULL, race_spawn_worker, &args[i]) == 0);
        }
        for (int i = 0; i < 4; i++) {
            pthread_join(th[i], NULL);
            assert(args[i].rc == 0);
            assert(pic_sub_id_valid(args[i].id) == 1);
            assert(strncmp(args[i].id, "a2a-endpoint/race-slug", 22) == 0);
        }
        for (int i = 0; i < 4; i++) {
            for (int j = i + 1; j < 4; j++) {
                assert(strcmp(args[i].id, args[j].id) != 0);
            }
        }
    }

    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    printf("PASS: Slice A (slugs/dedup/suffix/concurrent, kind/transport, inline/global/override systemPrompt, usage/transcript/deltas, portal mode+maxConcurrent, legacy migration+ro fallback)\n");
}

static void test_usability_polish(const char *tmp) {
    char home[PATH_MAX], ws[PATH_MAX], db[PATH_MAX], err[PIC_ERR_CAP];
    char id1[PIC_SUBAGENT_ID_CAP], st[32];
    pic_sub_spawn_opts o;
    char *json;
    ev_capture cap;
    pic_store evs;
    pic_events ev;

    (void)snprintf(home, sizeof home, "%s/home_polish", tmp);
    (void)snprintf(ws, sizeof ws, "%s/ws_polish", tmp);
    (void)snprintf(db, sizeof db, "%s/polish.sqlite", tmp);
    assert(mkdir(home, 0700) == 0);
    assert(mkdir(ws, 0700) == 0);
    assert(setenv("HOME", home, 1) == 0);
    pic_userdb_close();
    create_session(db, "sess-polish");
    assert(pic_sub_driver_register(&mock_a2a_driver) == 0);

    /* 1. Typo / nonexistent ACP harness fails fast BEFORE inserting a ghost DB row! */
    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-polish";
    o.harness = "nonexistent-typo";
    o.portal = 1;
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == -1);
    assert(strstr(err, "no harness is saved as nonexistent-typo") != NULL);
    json = pic_subagent_list_json(db, "sess-polish", 0, err, sizeof err);
    assert(json && strcmp(json, "[]") == 0);
    free(json);

    /* 2. Progressive tool_call_update preserves richer title, deduplicates toolSummary, never emits "tool (completed)",
     *    propagates active_model ("opus") into pic_subagent.model, and auto-titles generic Portal on first prompt! */
    memset(&cap, 0, sizeof cap);
    memset(&evs, 0, sizeof evs);
    pic_events_init(&ev, NULL, NULL, 1, 0);
    ev.emit = capture_emit;
    ev.emit_ctx = &cap;
    evs.events = &ev;
    pic_subagent_event_drain(NULL);
    pic_events_set_active(&ev);

    memset(&mock_cfg, 0, sizeof mock_cfg);
    mock_cfg.supports_sys = 1;
    mock_cfg.emit_progressive_tool = 1;
    (void)snprintf(mock_cfg.active_model, sizeof mock_cfg.active_model, "opus");

    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-polish";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.portal = 1;
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);

    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"model\":\"opus\"") != NULL);
    assert(strstr(json, "\"title\":\"Portal (a2a-endpoint)\"") != NULL);
    free(json);

    /* First prompt auto-titles the generic Portal session cleanly on 1 line. */
    assert(pic_subagent_steer(db, id1, "  Check src/acp_wire.h\nand summarize  ", 0, 1, st, sizeof st, err,
                              sizeof err) == 0);
    pic_subagent_event_drain(&evs);
    pic_events_set_active(NULL);
    assert(capture_has(&cap, "\"deltaKind\":\"tool\"", "Read src/acp_wire.h (1 - 20) (completed)"));
    assert(!capture_has(&cap, "\"deltaKind\":\"tool\"", "\"delta\":\"tool (completed)\""));
    assert(capture_has(&cap, "\"model\":\"opus\"", NULL));

    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"title\":\"Check src/acp_wire.h and summarize\"") != NULL);
    assert(strstr(json, "\"model\":\"opus\"") != NULL);
    assert(strstr(json, "\"toolSummary\":\"Read src/acp_wire.h (1 - 20) (completed)\"") != NULL);
    assert(strstr(json, "Read File") == NULL);
    assert(strstr(json, "tool (completed)") == NULL);
    assert(strstr(json, "\"toolCount\":1") != NULL);
    free(json);

    /* Second prompt must NOT overwrite the auto-generated title. */
    assert(pic_subagent_steer(db, id1, "Follow up question", 0, 1, st, sizeof st, err, sizeof err) == 0);
    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"title\":\"Check src/acp_wire.h and summarize\"") != NULL);
    free(json);

    /* 3. Recoverable turn error in Portal Mode keeps the live session idle and steerable;
     *    a fatal transport error terminates it, and non-portal subagents still fail on errors. */
    memset(&cap, 0, sizeof cap);
    pic_subagent_event_drain(NULL);
    pic_events_set_active(&ev);
    assert(pic_subagent_steer(db, id1, "fail-recoverable", 0, 1, st, sizeof st, err, sizeof err) == 0);
    pic_subagent_event_drain(&evs);
    pic_events_set_active(NULL);
    assert(strcmp(st, "idle") == 0);
    assert(capture_has(&cap, "\"deltaKind\":\"error\"", "transient upstream 529"));
    assert(pic_subagent_steer(db, id1, "continue", 0, 1, st, sizeof st, err, sizeof err) == 0);
    assert(strcmp(st, "idle") == 0);
    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "transient upstream 529") != NULL);
    assert(strstr(json, "continue") != NULL);
    free(json);

    assert(pic_subagent_steer(db, id1, "fail-fatal", 0, 1, st, sizeof st, err, sizeof err) == 0);
    assert(strcmp(st, "failed") == 0);
    assert(pic_subagent_steer(db, id1, "continue", 0, 1, st, sizeof st, err, sizeof err) == -1);
    assert(strstr(err, "has terminated") != NULL);

    {
        char id_np[PIC_SUBAGENT_ID_CAP];
        memset(&o, 0, sizeof o);
        o.db_path = db;
        o.workspace = ws;
        o.parent_session = "sess-polish";
        o.harness = "a2a-endpoint";
        o.protocol = "a2a-mock";
        o.task = "fail-recoverable";
        o.deliver_mode = "wait";
        assert(pic_subagent_spawn(&o, id_np, sizeof id_np, err, sizeof err) == 0);
        json = pic_subagent_inspect_json(db, id_np, 0, 0, err, sizeof err);
        assert(json != NULL);
        assert(strstr(json, "\"state\":\"failed\"") != NULL);
        free(json);
        assert(pic_subagent_steer(db, id_np, "continue", 0, 1, st, sizeof st, err, sizeof err) == -1);
    }

    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    printf("PASS: usability polish (no ghost DB row, progressive tool title & dedup, active_model, portal auto-title)\n");
}

static void test_portal_resume(const char *tmp) {
    char home[PATH_MAX], ws[PATH_MAX], db[PATH_MAX];
    char id1[PIC_SUBAGENT_ID_CAP], canon[PIC_SUBAGENT_ID_CAP], st[32], err[PIC_ERR_CAP];
    pic_sub_spawn_opts o;
    char *json;

    (void)snprintf(home, sizeof home, "%s/home-resume", tmp);
    (void)snprintf(ws, sizeof ws, "%s/ws-resume", tmp);
    (void)snprintf(db, sizeof db, "%s/journal-resume.db", tmp);
    mkdir(home, 0700);
    mkdir(ws, 0700);
    setenv("HOME", home, 1);
    pic_userdb_close();
    assert(pic_sub_driver_register(&mock_a2a_driver) == 0);

    memset(&mock_cfg, 0, sizeof mock_cfg);
    (void)snprintf(mock_cfg.active_model, sizeof mock_cfg.active_model, "opus");

    memset(&o, 0, sizeof o);
    o.db_path = db;
    o.workspace = ws;
    o.parent_session = "sess-resume";
    o.harness = "a2a-endpoint";
    o.protocol = "a2a-mock";
    o.portal = 1;
    assert(pic_subagent_spawn(&o, id1, sizeof id1, err, sizeof err) == 0);
    assert(pic_subagent_steer(db, id1, "turn one before restart", 0, 1, st, sizeof st, err, sizeof err) == 0);
    assert(strcmp(st, "idle") == 0);

    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"live\":true") != NULL);
    assert(strstr(json, "\"resumable\":false") != NULL);
    assert(strstr(json, "turn one before restart") != NULL);
    free(json);

    /* Simulate pic exit: worker shuts down cleanly and row becomes stopped + resumable. */
    pic_subagent_shutdown();
    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"state\":\"stopped\"") != NULL);
    assert(strstr(json, "\"live\":false") != NULL);
    assert(strstr(json, "\"resumable\":true") != NULL);
    free(json);

    /* Failed resume must NOT overwrite the persisted row or wipe transcript. */
    mock_cfg.fail_resume = 1;
    assert(pic_subagent_resume(db, ws, id1, canon, sizeof canon, err, sizeof err) == -1);
    assert(strstr(err, "mock resume refused") != NULL);
    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"state\":\"stopped\"") != NULL);
    assert(strstr(json, "\"resumable\":true") != NULL);
    assert(strstr(json, "turn one before restart") != NULL);
    free(json);

    /* Successful resume reconnects the exact ACP sessionId and preserves prior transcript across turn 2. */
    mock_cfg.fail_resume = 0;
    assert(pic_subagent_resume(db, ws, id1, canon, sizeof canon, err, sizeof err) == 0);
    assert(strcmp(canon, id1) == 0);
    assert(strcmp(mock_cfg.last_resumed_sid, "a2a-sess-1") == 0);
    /* Idempotent when already live. */
    assert(pic_subagent_resume(db, ws, id1, canon, sizeof canon, err, sizeof err) == 0);

    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"state\":\"idle\"") != NULL);
    assert(strstr(json, "\"live\":true") != NULL);
    assert(strstr(json, "\"resumable\":false") != NULL);
    assert(strstr(json, "turn one before restart") != NULL);
    free(json);

    assert(pic_subagent_steer(db, id1, "turn two after resume", 0, 1, st, sizeof st, err, sizeof err) == 0);
    assert(strcmp(st, "idle") == 0);
    json = pic_subagent_inspect_json(db, id1, 0, 0, err, sizeof err);
    assert(json != NULL);
    assert(strstr(json, "\"turns\":2") != NULL);
    assert(strstr(json, "turn one before restart") != NULL);
    assert(strstr(json, "turn two after resume") != NULL);
    free(json);

    pic_subagent_shutdown();
    assert(mock_cfg.opens == mock_cfg.closes);
    printf("PASS: portal resume (shutdown -> resume -> hydrated transcript -> turn 2, failed-resume preserves DB)\n");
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
    test_event_driven_and_queue_interrupt(tmp);
    test_review_regressions(tmp);
    test_slice_a_ux_wire(tmp);
    test_usability_polish(tmp);
    test_portal_resume(tmp);
    pic_subagent_shutdown();
    pic_userdb_close();
    return 0;
}
