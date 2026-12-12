/* ACP protocol engine and harness registry tests: noos stdio refusal, workspace path containment,
 * full ACP v1 round-trips (streaming text/thought/tool/subagent_update, fs/read_text_file,
 * read-only refusal of fs/write_text_file & session/request_permission, unknown method -32601,
 * stop_fd cancellation) over BOTH local stdio (fake_acp) AND remote HTTP+SSE (pic-acp-sidecar.py
 * with pic_acp_pipe_register(NULL) proving noos operation). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "acp.h"
#include "acp_stdio.h"
#include "acp_wire.h"
#include "pic.h"

static int failures;

static void expect(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

typedef struct {
    const char *ws;
    int text_chunks;
    int thought_chunks;
    int tool_events;
    int subagent_events;
    int subagent_seen_running;
    int subagent_seen_idle;
    double subagent_last_cost;
    int fs_read_calls;
    int fs_write_calls;
    int perm_calls;
    int usage_calls;
    long long last_usage_used;
    long long last_usage_size;
    double last_usage_cost;
    int last_usage_has_cost;
    int quota_calls;
    char last_quota[PIC_ACP_QUOTA_CAP];
    int stop_write_fd; /* if >= 0, written when "STARTING" text chunk arrives */
} test_cb_ctx;

static void cb_text(void *ctx, const char *text, size_t len) {
    test_cb_ctx *t = ctx;
    t->text_chunks++;
    if (t->stop_write_fd >= 0 && len >= 8 && strncmp(text, "STARTING", 8) == 0) {
        char b = 'x';
        (void)!write(t->stop_write_fd, &b, 1);
        t->stop_write_fd = -1;
    }
}

static void cb_thought(void *ctx, const char *text, size_t len) {
    test_cb_ctx *t = ctx;
    (void)text;
    (void)len;
    t->thought_chunks++;
}

static void cb_tool(void *ctx, const pic_acp_tool_event *ev) {
    test_cb_ctx *t = ctx;
    if (ev->tool_call_id && strcmp(ev->tool_call_id, "tc-1") == 0) {
        t->tool_events++;
    }
}

static void cb_subagent(void *ctx, const pic_acp_subagent_event *ev) {
    test_cb_ctx *t = ctx;
    t->subagent_events++;
    if (strcmp(ev->child_session_id, "child-1") == 0 && strcmp(ev->parent_session_id, "sess-acp-1") == 0) {
        if (strcmp(ev->state, "running") == 0) {
            t->subagent_seen_running = 1;
        } else if (strcmp(ev->state, "idle") == 0) {
            t->subagent_seen_idle = 1;
        }
        if (ev->has_cost) {
            t->subagent_last_cost = ev->cost_usd;
        }
    }
}

static void cb_usage(void *ctx, long long used, long long size, double cost_usd, int has_cost) {
    test_cb_ctx *t = ctx;
    t->usage_calls++;
    t->last_usage_used = used;
    t->last_usage_size = size;
    if (has_cost) {
        t->last_usage_cost = cost_usd;
        t->last_usage_has_cost = 1;
    }
}

static void cb_quota(void *ctx, const char *quota_json) {
    test_cb_ctx *t = ctx;
    t->quota_calls++;
    (void)snprintf(t->last_quota, sizeof t->last_quota, "%s", quota_json ? quota_json : "");
}

static pic_acp_perm_decision cb_perm(void *ctx, const char *params_json, int stop_fd, char *option_id_out,
                                     size_t option_cap) {
    test_cb_ctx *t = ctx;
    (void)params_json;
    (void)stop_fd;
    t->perm_calls++;
    (void)snprintf(option_id_out, option_cap, "allow-once");
    return PIC_ACP_PERM_SELECT;
}

static pic_acp_perm_decision cb_perm_allow_pic(void *ctx, const char *params_json, int stop_fd, char *option_id_out,
                                               size_t option_cap) {
    test_cb_ctx *t = ctx;
    (void)params_json;
    (void)stop_fd;
    t->perm_calls++;
    (void)snprintf(option_id_out, option_cap, "allow_once");
    return PIC_ACP_PERM_SELECT;
}

static int cb_fs_read(void *ctx, const char *path, int line, int limit, char **content_out, size_t *len_out, char *err,
                      size_t errcap) {
    test_cb_ctx *t = ctx;
    t->fs_read_calls++;
    return pic_acp_fs_read_file(t->ws, path, line, limit, content_out, len_out, err, errcap);
}

static int cb_fs_write(void *ctx, const char *path, const char *content, size_t len, char *err, size_t errcap) {
    test_cb_ctx *t = ctx;
    (void)path;
    (void)content;
    (void)len;
    (void)err;
    (void)errcap;
    t->fs_write_calls++;
    return 0;
}

static void run_protocol_suite(const char *label, pic_acp_conn *conn, const char *ws) {
    char sid[128], err[PIC_ERR_CAP];
    pic_acp_prompt_result res;
    test_cb_ctx tctx;
    pic_acp_callbacks cb;
    char what[256];

    (void)snprintf(what, sizeof what, "%s: agent_name == fake-acp", label);
    expect(strcmp(pic_acp_agent_name(conn), "fake-acp") == 0, what);
    (void)snprintf(what, sizeof what, "%s: agent_version == 1.2.3", label);
    expect(strcmp(pic_acp_agent_version(conn), "1.2.3") == 0, what);
    (void)snprintf(what, sizeof what, "%s: protocol_version == 1", label);
    expect(pic_acp_protocol_version(conn) == 1, what);
    (void)snprintf(what, sizeof what, "%s: capabilities present", label);
    expect(strstr(pic_acp_capabilities(conn), "embeddedContext") != NULL, what);

    (void)snprintf(what, sizeof what, "%s: session/new succeeds", label);
    {
        pic_acp_session_opts sopts;
        memset(&sopts, 0, sizeof sopts);
        sopts.cwd = ws;
        sopts.system_prompt = "Caller is an automated agent. Respond concisely.";
        sopts.disable_builtin_tools = 1;
        expect(pic_acp_session_new(conn, &sopts, sid, sizeof sid, err, sizeof err) == 0, what);
    }
    expect(strcmp(sid, "sess-acp-1") == 0, "session/new returned sess-acp-1");
    expect(pic_acp_supports_system_prompt(conn) == 0, "fake-acp does not advertise native systemPrompt");
    {
        char *prefixed = pic_acp_prepend_preamble(conn, "TERSE", "hello");
        expect(prefixed && strcmp(prefixed, "TERSE\n\nhello") == 0, "prepend_preamble prepends when unsupported");
        free(prefixed);
    }

    /* 1. Streaming text, thought, tool_call, subagent_update, usage/cost. */
    memset(&tctx, 0, sizeof tctx);
    tctx.ws = ws;
    tctx.stop_write_fd = -1;
    memset(&cb, 0, sizeof cb);
    cb.ctx = &tctx;
    cb.read_only = 1;
    cb.workspace = ws;
    cb.on_text = cb_text;
    cb.on_thought = cb_thought;
    cb.on_tool = cb_tool;
    cb.on_subagent = cb_subagent;
    cb.on_usage = cb_usage;
    cb.on_quota = cb_quota;
    cb.on_permission = cb_perm;
    cb.on_fs_read = cb_fs_read;
    cb.on_fs_write = cb_fs_write;
    (void)snprintf(what, sizeof what, "%s: stream prompt succeeds", label);
    expect(pic_acp_prompt(conn, sid, "stream", &cb, -1, &res, err, sizeof err) == 0, what);
    expect(res.text && strcmp(res.text, "Hello from fake-acp!") == 0, "stream accumulated text");
    expect(tctx.text_chunks == 2, "stream received 2 text chunks");
    expect(tctx.thought_chunks == 1, "stream received 1 thought chunk");
    expect(tctx.tool_events == 2, "stream received 2 tool events");
    expect(tctx.subagent_events == 2 && tctx.subagent_seen_running && tctx.subagent_seen_idle,
           "stream received subagent_update running + idle");
    expect(fabs(tctx.subagent_last_cost - 0.004) < 1e-6, "subagent_update costUsd parsed");
    expect(tctx.usage_calls == 1 && tctx.last_usage_used == 12000 && tctx.last_usage_size == 200000 &&
               tctx.last_usage_has_cost && fabs(tctx.last_usage_cost - 0.0055) < 1e-6,
           "stream usage_update callback invoked");
    expect(res.context_used == 12000 && res.context_size == 200000, "stream context_used/context_size captured");
    expect(res.input_tokens == 42 && res.output_tokens == 17 && res.has_cost && fabs(res.cost_usd - 0.0055) < 1e-6,
           "stream usage and cost parsed");
    expect(strcmp(res.stop_reason, "end_turn") == 0 && !res.cancelled, "stream stopReason end_turn");
    pic_acp_prompt_result_free(&res);

    /* 1b. usage_update alone (with no usage object in session/prompt result) populates cost and context window. */
    tctx.usage_calls = 0;
    tctx.last_usage_used = 0;
    tctx.last_usage_size = 0;
    tctx.last_usage_cost = 0.0;
    tctx.last_usage_has_cost = 0;
    expect(pic_acp_prompt(conn, sid, "usage-only", &cb, -1, &res, err, sizeof err) == 0, "usage-only prompt succeeds");
    expect(res.text && strcmp(res.text, "USAGE_ONLY_OK") == 0, "usage-only text");
    expect(tctx.usage_calls == 1 && tctx.last_usage_used == 48000 && tctx.last_usage_size == 200000 &&
               tctx.last_usage_has_cost && fabs(tctx.last_usage_cost - 0.0235) < 1e-6,
           "usage-only callback received used/size/cost");
    expect(res.context_used == 48000 && res.context_size == 200000 && res.has_cost &&
               fabs(res.cost_usd - 0.0235) < 1e-6,
           "usage-only result populated context_used/context_size/cost_usd");
    pic_acp_prompt_result_free(&res);

    /* 1c. Bogus non-numeric/boolean used/size and negative costs must NEVER overwrite valid telemetry. */
    tctx.usage_calls = 0;
    tctx.last_usage_used = 0;
    tctx.last_usage_size = 0;
    tctx.last_usage_cost = 0.0;
    tctx.last_usage_has_cost = 0;
    expect(pic_acp_prompt(conn, sid, "usage-bogus", &cb, -1, &res, err, sizeof err) == 0, "usage-bogus succeeds");
    expect(res.text && strcmp(res.text, "USAGE_BOGUS_OK") == 0, "usage-bogus text");
    expect(tctx.usage_calls == 1 && tctx.last_usage_used == 50000 && tctx.last_usage_size == 200000 &&
               tctx.last_usage_has_cost && fabs(tctx.last_usage_cost - 0.04) < 1e-6,
           "usage-bogus ignored non-numeric/boolean/negative updates in callback");
    expect(res.context_used == 50000 && res.context_size == 200000 && res.has_cost && fabs(res.cost_usd - 0.04) < 1e-6,
           "usage-bogus ignored non-numeric/boolean/negative updates in prompt result");
    pic_acp_prompt_result_free(&res);

    /* 1d. Claude ACP _meta["_claude/rateLimit"] quota windows + preservation across cost-only follow-up frame. */
    tctx.quota_calls = 0;
    tctx.last_quota[0] = '\0';
    expect(pic_acp_prompt(conn, sid, "quota-update", &cb, -1, &res, err, sizeof err) == 0, "quota-update succeeds");
    expect(res.text && strcmp(res.text, "QUOTA_UPDATE_OK") == 0, "quota-update text");
    expect(tctx.quota_calls == 1, "quota-update invoked on_quota once");
    expect(strstr(tctx.last_quota, "\"label\":\"5h\"") != NULL && strstr(tctx.last_quota, "\"used_pct\":28") != NULL,
           "quota-update parsed 5h unified window");
    expect(strstr(tctx.last_quota, "\"label\":\"7d\"") != NULL && strstr(tctx.last_quota, "\"used_pct\":94") != NULL,
           "quota-update parsed 7d unified window");
    expect(strstr(res.quota_json, "\"label\":\"5h\"") != NULL && strstr(res.quota_json, "\"label\":\"7d\"") != NULL,
           "quota-update preserved quota_json across follow-up cost usage_update");
    expect(res.has_cost && fabs(res.cost_usd - 0.012) < 1e-6, "quota-update also captured follow-up cost");
    pic_acp_prompt_result_free(&res);

    /* 1e. Rate-limit rejection error.data.rateLimit extracts 100%-used window even on error. */
    tctx.quota_calls = 0;
    tctx.last_quota[0] = '\0';
    expect(pic_acp_prompt(conn, sid, "quota-reject", &cb, -1, &res, err, sizeof err) == -1, "quota-reject fails with -1");
    expect(tctx.quota_calls == 1, "quota-reject invoked on_quota");
    expect(strstr(res.quota_json, "\"label\":\"5h\"") != NULL && strstr(res.quota_json, "\"used_pct\":100") != NULL,
           "quota-reject extracted exhausted 5h window from error.data.rateLimit");
    pic_acp_prompt_result_free(&res);

    /* 2. fs/read_text_file inside workspace succeeds. */
    tctx.fs_read_calls = 0;
    expect(pic_acp_prompt(conn, sid, "fs-read:hello.txt", &cb, -1, &res, err, sizeof err) == 0, "fs-read in workspace");
    expect(tctx.fs_read_calls == 1, "fs-read invoked callback");
    expect(res.text && strcmp(res.text, "READ_OK:hello acp world\n") == 0, "fs-read returned content");
    pic_acp_prompt_result_free(&res);

    /* 3. fs/read_text_file with .. escape is refused BEFORE callback. */
    tctx.fs_read_calls = 0;
    expect(pic_acp_prompt(conn, sid, "fs-read:../outside.txt", &cb, -1, &res, err, sizeof err) == 0,
           "fs-read .. escape handled");
    expect(tctx.fs_read_calls == 0, "fs-read .. escape never reached callback");
    expect(res.text && strstr(res.text, "READ_ERR:") != NULL, "fs-read .. escape returned error");
    pic_acp_prompt_result_free(&res);

    /* 4. fs/read_text_file via symlink escaping workspace is refused BEFORE callback. */
    tctx.fs_read_calls = 0;
    expect(pic_acp_prompt(conn, sid, "fs-read:escape_link", &cb, -1, &res, err, sizeof err) == 0,
           "fs-read symlink escape handled");
    expect(tctx.fs_read_calls == 0, "fs-read symlink escape never reached callback");
    expect(res.text && strstr(res.text, "READ_ERR:") != NULL, "fs-read symlink escape returned error");
    pic_acp_prompt_result_free(&res);

    /* 5. fs/write_text_file in read_only mode is strictly refused BEFORE callback. */
    tctx.fs_write_calls = 0;
    expect(pic_acp_prompt(conn, sid, "fs-write:hello.txt", &cb, -1, &res, err, sizeof err) == 0,
           "fs-write read_only handled");
    expect(tctx.fs_write_calls == 0, "fs-write read_only never reached callback");
    expect(res.text && strstr(res.text, "WRITE_ERR:permission denied: read-only") != NULL,
           "fs-write read_only returned permission denied");
    pic_acp_prompt_result_free(&res);

    /* 6. session/request_permission in read_only mode is cancelled BEFORE callback. */
    tctx.perm_calls = 0;
    expect(pic_acp_prompt(conn, sid, "ask-perm", &cb, -1, &res, err, sizeof err) == 0, "ask-perm read_only handled");
    expect(tctx.perm_calls == 0, "ask-perm read_only never reached callback");
    expect(res.text && strcmp(res.text, "PERM:cancelled") == 0, "ask-perm read_only returned cancelled");
    pic_acp_prompt_result_free(&res);

    /* 7. session/request_permission when read_only=0 invokes callback and selects option. */
    cb.read_only = 0;
    tctx.perm_calls = 0;
    expect(pic_acp_prompt(conn, sid, "ask-perm", &cb, -1, &res, err, sizeof err) == 0, "ask-perm writable handled");
    expect(tctx.perm_calls == 1, "ask-perm writable invoked callback");
    expect(res.text && strcmp(res.text, "PERM:selected:allow-once") == 0, "ask-perm writable selected allow-once");
    pic_acp_prompt_result_free(&res);
    cb.read_only = 1;

    /* 8. Unknown server-to-client method returns -32601 without hanging. */
    expect(pic_acp_prompt(conn, sid, "unknown-req", &cb, -1, &res, err, sizeof err) == 0, "unknown-req handled");
    expect(res.text && strcmp(res.text, "UNKNOWN_CODE:-32601") == 0, "unknown-req returned -32601");
    pic_acp_prompt_result_free(&res);

    /* 9. Embedded \u0000 NUL in fs/read_text_file path is rejected with -32602 BEFORE callback. */
    tctx.fs_read_calls = 0;
    expect(pic_acp_prompt(conn, sid, "fs-read-nul", &cb, -1, &res, err, sizeof err) == 0, "fs-read-nul handled");
    expect(tctx.fs_read_calls == 0, "fs-read-nul never reached callback");
    expect(res.text && strstr(res.text, "READ_ERR:path contains NUL byte") != NULL, "fs-read-nul returned NUL error");
    pic_acp_prompt_result_free(&res);

    /* 10. JSON-RPC error object with code: 0 is treated as an error, not success. */
    err[0] = '\0';
    expect(pic_acp_prompt(conn, sid, "err-code-zero", &cb, -1, &res, err, sizeof err) == -1,
           "err-code-zero returns -1");
    expect(strstr(err, "zero error") != NULL, "err-code-zero surfaces error message");
    pic_acp_prompt_result_free(&res);

    /* 11. Cancellation via stop_fd (even with err == NULL, errcap == 0) sends session/cancel,
     *     returns 0 with cancelled=1, and a follow-up steering prompt on the SAME live session succeeds! */
    {
        int sp[2];
        expect(pipe(sp) == 0, "stop_fd pipe created");
        tctx.stop_write_fd = sp[1];
        expect(pic_acp_prompt(conn, sid, "slow-cancel", &cb, sp[0], &res, NULL, 0) == 0,
               "slow-cancel with err=NULL returned cleanly");
        expect(res.cancelled == 1 && strcmp(res.stop_reason, "cancelled") == 0, "slow-cancel marked cancelled");
        pic_acp_prompt_result_free(&res);
        close(sp[0]);
        close(sp[1]);

        expect(pic_acp_prompt(conn, sid, "steered follow-up", &cb, -1, &res, err, sizeof err) == 0,
               "follow-up steering prompt on same live session after cancel succeeds");
        expect(res.text && strcmp(res.text, "Echo: steered follow-up") == 0 && !res.cancelled &&
                   strcmp(res.stop_reason, "end_turn") == 0,
               "follow-up steering prompt returned expected answer");
        pic_acp_prompt_result_free(&res);
    }
}

static void shell_quote(const char *src, char *dst, size_t cap) {
    size_t n = 0;
    if (cap < 3) {
        if (cap > 0) dst[0] = '\0';
        return;
    }
    dst[n++] = '\'';
    for (const char *p = src; *p && n + 5 < cap; p++) {
        if (*p == '\'') {
            memcpy(dst + n, "'\\''", 4);
            n += 4;
        } else {
            dst[n++] = *p;
        }
    }
    dst[n++] = '\'';
    dst[n] = '\0';
}

int main(int argc, char **argv) {
    const char *fake_acp = argc > 1 ? argv[1] : getenv("FAKE_ACP");
    const char *sidecar = argc > 2 ? argv[2] : getenv("ACP_SIDECAR");
    const char *pic_bin = argc > 3 ? argv[3] : getenv("PIC");
    const char *tmp = getenv("TMPDIR");
    char dir[512], home[600], ws[600], ws2[600], fpath[700], outside[700], linkp[700], logp[700];
    char resolved[1024], err[PIC_ERR_CAP], summary[256];
    FILE *f;

    if (!fake_acp || !*fake_acp) {
        fprintf(stderr, "usage: test_acp FAKE_ACP_BIN [SIDECAR_PY]\n");
        return 2;
    }
    (void)signal(SIGPIPE, SIG_IGN);
    (void)snprintf(dir, sizeof dir, "%s/pic-test-acp.XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    (void)snprintf(home, sizeof home, "%s/home", dir);
    (void)snprintf(ws, sizeof ws, "%s/ws", dir);
    (void)snprintf(ws2, sizeof ws2, "%s/ws2", dir);
    (void)mkdir(home, 0700);
    (void)mkdir(ws, 0700);
    (void)mkdir(ws2, 0700);
    (void)setenv("HOME", home, 1);

    (void)snprintf(fpath, sizeof fpath, "%s/hello.txt", ws);
    f = fopen(fpath, "w");
    expect(f != NULL, "create hello.txt");
    if (f) {
        fputs("hello acp world\n", f);
        fclose(f);
    }
    (void)snprintf(outside, sizeof outside, "%s/outside.txt", dir);
    f = fopen(outside, "w");
    expect(f != NULL, "create outside.txt");
    if (f) {
        fputs("secret outside\n", f);
        fclose(f);
    }
    (void)snprintf(fpath, sizeof fpath, "%s/sib.txt", ws2);
    f = fopen(fpath, "w");
    if (f) {
        fputs("sibling\n", f);
        fclose(f);
    }
    (void)snprintf(linkp, sizeof linkp, "%s/escape_link", ws);
    expect(symlink(outside, linkp) == 0, "create escape symlink");

    /* Name checks & sanitize. */
    expect(pic_acp_name_check("agy", err, sizeof err) == 0, "valid harness name");
    expect(pic_acp_name_check("my-acp_1.0", err, sizeof err) == 0, "valid harness name with punctuation");
    expect(pic_acp_name_check("", err, sizeof err) == -1, "empty harness name rejected");
    expect(pic_acp_name_check("BadUpper", err, sizeof err) == -1, "uppercase harness name rejected");
    expect(pic_acp_name_check("a/b", err, sizeof err) == -1, "slash harness name rejected");
    {
        char clean[64];
        pic_acp_sanitize("\x1b[31mhi\x1b[0m\x1b]52;c;YWJj\x07\xc2\x9b" "32m\xe2\x80\xae\xe2\x81\xa6!", clean,
                         sizeof clean, 60);
        expect(strcmp(clean, "hi!") == 0, "sanitize strips CSI/OSC/C1 and bidi controls");
    }

    /* Path containment unit checks. */
    expect(pic_acp_path_in_workspace(ws, "hello.txt", 0, resolved, sizeof resolved, err, sizeof err) == 0,
           "relative path inside workspace allowed");
    expect(pic_acp_path_in_workspace(ws, "../outside.txt", 0, resolved, sizeof resolved, err, sizeof err) == -1,
           "dotdot escape rejected");
    expect(pic_acp_path_in_workspace(ws, "../ws2/sib.txt", 0, resolved, sizeof resolved, err, sizeof err) == -1,
           "sibling prefix escape rejected");
    expect(pic_acp_path_in_workspace(ws, "escape_link", 0, resolved, sizeof resolved, err, sizeof err) == -1,
           "symlink escape rejected");
    expect(pic_acp_path_in_workspace(ws, "newfile.txt", 1, resolved, sizeof resolved, err, sizeof err) == 0,
           "new file inside workspace allowed for write");
    expect(pic_acp_path_in_workspace(ws, "newfile.txt", 0, resolved, sizeof resolved, err, sizeof err) == -1,
           "missing file rejected for read");

    /* Bounded workspace file reader unit checks (regular file, slice, non-regular, symlink escape). */
    {
        char *content = NULL;
        size_t clen = 0;
        char subp[512], fifop[512];
        (void)snprintf(subp, sizeof subp, "%s/subdir", ws);
        (void)snprintf(fifop, sizeof fifop, "%s/testfifo", ws);
        expect(mkdir(subp, 0700) == 0, "create subdir for fs_read_file check");
        expect(mkfifo(fifop, 0600) == 0, "create fifo for fs_read_file check");

        expect(pic_acp_fs_read_file(ws, "hello.txt", 0, 0, &content, &clen, err, sizeof err) == 0,
               "fs_read_file reads regular file");
        expect(content && strcmp(content, "hello acp world\n") == 0 && clen == 16,
               "fs_read_file returns exact regular file content");
        free(content);
        content = NULL;

        expect(pic_acp_fs_read_file(ws, "escape_link", 0, 0, &content, &clen, err, sizeof err) == -1,
               "fs_read_file rejects escape symlink");
        expect(content == NULL, "fs_read_file leaves content NULL on symlink error");

        expect(pic_acp_fs_read_file(ws, "subdir", 0, 0, &content, &clen, err, sizeof err) == -1,
               "fs_read_file rejects directory");
        expect(strstr(err, "not a regular file") != NULL, "fs_read_file directory error mentions regular file");

        expect(pic_acp_fs_read_file(ws, "testfifo", 0, 0, &content, &clen, err, sizeof err) == -1,
               "fs_read_file rejects fifo without blocking");
        expect(strstr(err, "not a regular file") != NULL, "fs_read_file fifo error mentions regular file");

        (void)unlink(fifop);
        (void)rmdir(subp);
    }

    /* noos check: unregistered stdio pipes must fail cleanly. */
    pic_acp_pipe_register(NULL);
    expect(pic_acp_stdio_available() == 0, "stdio unavailable when pipe ops NULL");
    {
        const char *argv_fake[] = {fake_acp, NULL};
        pic_acp_target t;
        memset(&t, 0, sizeof t);
        t.name = "local-test";
        t.argv = argv_fake;
        expect(pic_acp_open(&t, err, sizeof err) == NULL, "noos stdio open fails");
        expect(strstr(err, "cannot start local harness processes") != NULL, "noos stdio error mentions remote ACP URL");
    }

    /* Hosted stdio check: register host pipes and run full protocol suite. */
    pic_acp_pipe_register(&pic_acp_host_pipes);
    expect(pic_acp_stdio_available() == 1, "stdio available after registering host pipes");
    (void)snprintf(logp, sizeof logp, "%s/stdio.log", dir);
    {
        const char *argv_fake[] = {fake_acp, "--log", logp, NULL};
        pic_acp_target t;
        pic_acp_conn *conn;
        memset(&t, 0, sizeof t);
        t.name = "stdio-fake";
        t.argv = argv_fake;
        t.cwd = ws;
        t.timeout_ms = 20000;
        conn = pic_acp_open(&t, err, sizeof err);
        if (!conn) {
            fprintf(stderr, "stdio pic_acp_open err: %s\n", err);
        }
        expect(conn != NULL, "stdio pic_acp_open succeeds");
        if (conn) {
            run_protocol_suite("stdio", conn, ws);
            /* Regression: child closing stderr does not spin or error. */
            {
                pic_acp_prompt_result r2;
                expect(pic_acp_prompt(conn, "sess-acp-1", "close-stderr", NULL, -1, &r2, err, sizeof err) == 0,
                       "stdio close-stderr completes cleanly");
                expect(r2.text && strcmp(r2.text, "CLOSED_STDERR_OK") == 0, "close-stderr returned expected text");
                pic_acp_prompt_result_free(&r2);
            }
            /* Check _meta.pic serialization in session/new. */
            {
                pic_acp_session_opts popts;
                char psid[64];
                memset(&popts, 0, sizeof popts);
                popts.cwd = ws;
                popts.fork_from = "abcd1234";
                popts.fork_at = 7;
                popts.model = "anthropic/claude-sonnet-4-6";
                popts.thinking = "high";
                popts.permission_mode = "ask-all";
                popts.max_requests = 4;
                popts.db_path = "/tmp/shared.sqlite";
                expect(pic_acp_session_new(conn, &popts, psid, sizeof psid, err, sizeof err) == 0,
                       "stdio session/new with _meta.pic succeeds");
            }
            pic_acp_close(conn);
        }
        /* Regression: on a fresh child with open stderr, a crash whose stderr contains "stopped" + ANSI
         * escapes fails with -1 (NOT clean cancel) and sanitizes escapes from err. */
        conn = pic_acp_open(&t, err, sizeof err);
        expect(conn != NULL, "fresh stdio conn for crash-stopped");
        if (conn) {
            pic_acp_session_opts sopts;
            char csid[64];
            pic_acp_prompt_result r3;
            memset(&sopts, 0, sizeof sopts);
            sopts.cwd = ws;
            expect(pic_acp_session_new(conn, &sopts, csid, sizeof csid, err, sizeof err) == 0,
                   "crash-stopped session/new");
            err[0] = '\0';
            expect(pic_acp_prompt(conn, csid, "crash-stopped", NULL, -1, &r3, err, sizeof err) == -1,
                   "crash-stopped returns -1, not clean cancel");
            expect(!r3.cancelled, "crash-stopped did not mark cancelled");
            expect(!r3.recoverable, "crash-stopped is not recoverable");
            expect(strstr(err, "worker stopped unexpectedly") != NULL, "crash-stopped preserved sanitized stderr");
            expect(strchr(err, '\x1b') == NULL, "crash-stopped stripped ANSI escapes from stderr");
            pic_acp_prompt_result_free(&r3);
            pic_acp_close(conn);
        }
        /* Regression: stdio session/prompt must not hit the short control-RPC idle timeout while
         * a harness waits silently on a long tool or background task; synchronized JSON-RPC prompt
         * errors mark recoverable=1 and keep the session usable for follow-up turns. */
        {
            pic_acp_target st;
            pic_acp_conn *sconn;
            memset(&st, 0, sizeof st);
            st.name = "stdio-silent";
            st.argv = argv_fake;
            st.cwd = ws;
            st.timeout_ms = 200;
            sconn = pic_acp_open(&st, err, sizeof err);
            expect(sconn != NULL, "short-timeout stdio open succeeds");
            if (sconn) {
                pic_acp_session_opts sopts;
                char ssid[64];
                pic_acp_prompt_result sr;
                memset(&sopts, 0, sizeof sopts);
                sopts.cwd = ws;
                expect(pic_acp_session_new(sconn, &sopts, ssid, sizeof ssid, err, sizeof err) == 0,
                       "short-timeout session/new succeeds");
                err[0] = '\0';
                expect(pic_acp_prompt(sconn, ssid, "silent-wait", NULL, -1, &sr, err, sizeof err) == 0,
                       "silent-wait past timeout_ms completes without timing out");
                expect(sr.text && strcmp(sr.text, "SILENT_WAIT_OK") == 0, "silent-wait returned expected text");
                pic_acp_prompt_result_free(&sr);

                err[0] = '\0';
                expect(pic_acp_prompt(sconn, ssid, "err-code-zero", NULL, -1, &sr, err, sizeof err) == -1,
                       "json-rpc error returns -1");
                expect(sr.recoverable == 1, "synchronized json-rpc error marks recoverable");
                pic_acp_prompt_result_free(&sr);

                err[0] = '\0';
                expect(pic_acp_prompt(sconn, ssid, "continue", NULL, -1, &sr, err, sizeof err) == 0,
                       "follow-up prompt succeeds after recoverable json-rpc error");
                expect(sr.text && strstr(sr.text, "continue") != NULL, "follow-up prompt echoed message");
                pic_acp_prompt_result_free(&sr);

                {
                    pic_acp_image im = {
                        .mime = "image/png",
                        .data_b64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==",
                    };
                    err[0] = '\0';
                    expect(pic_acp_prompt_ex(sconn, ssid, "describe", &im, 1, NULL, -1, &sr, err, sizeof err) == 0,
                           "pic_acp_prompt_ex with image succeeds");
                    expect(sr.text && strcmp(sr.text, "IMAGE_SEEN:image/png:describe") == 0,
                           "pic_acp_prompt_ex transmitted image block and mimeType");
                    pic_acp_prompt_result_free(&sr);
                }
                pic_acp_close(sconn);
            }
        }
        /* Verify log recorded disableBuiltInTools and session/cancel. */
        f = fopen(logp, "r");
        expect(f != NULL, "stdio fake_acp log created");
        if (f) {
            char buf[8192];
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            buf[n] = '\0';
            fclose(f);
            expect(strstr(buf, "\"disableBuiltInTools\":true") != NULL, "stdio session/new sent disableBuiltInTools");
            expect(strstr(buf, "\"systemPrompt\"") == NULL,
                   "stdio session/new omitted _meta.systemPrompt when harness advertises neither spec nor _meta");
            expect(strstr(buf, "\"forkFrom\":\"abcd1234\"") != NULL, "stdio session/new sent _meta.pic.forkFrom");
            expect(strstr(buf, "\"forkAt\":7") != NULL, "stdio session/new sent _meta.pic.forkAt");
            expect(strstr(buf, "\"permissionMode\":\"ask-all\"") != NULL,
                   "stdio session/new sent _meta.pic.permissionMode");
            expect(strstr(buf, "\"maxRequests\":4") != NULL, "stdio session/new sent _meta.pic.maxRequests");
            expect(strstr(buf, "\"db\":\"/tmp/shared.sqlite\"") != NULL, "stdio session/new sent _meta.pic.db");
            expect(strstr(buf, "\"session/cancel\"") != NULL, "stdio cancellation sent session/cancel");
        }
    }

    /* Native ACP spec sessionCapabilities.systemPrompt: top-level systemPrompt {mode, content}, NO _meta.systemPrompt! */
    {
        char speclog[700];
        const char *argv_spec[] = {fake_acp, "--spec-sysprompt", "--log", speclog, NULL};
        pic_acp_target t;
        pic_acp_conn *conn;
        (void)snprintf(speclog, sizeof speclog, "%s/spec_sys.log", dir);
        memset(&t, 0, sizeof t);
        t.name = "stdio-spec";
        t.argv = argv_spec;
        t.cwd = ws;
        t.timeout_ms = 10000;
        conn = pic_acp_open(&t, err, sizeof err);
        expect(conn != NULL, "spec-sysprompt fake_acp open succeeds");
        if (conn) {
            char sid1[64], sid2[64];
            pic_acp_session_opts sopts;
            expect(pic_acp_supports_spec_system_prompt(conn) == 1, "spec systemPrompt capability detected");
            expect(pic_acp_supports_system_prompt(conn) == 1, "supports_system_prompt true for spec agent");

            memset(&sopts, 0, sizeof sopts);
            sopts.cwd = ws;
            sopts.system_prompt = "Append custom note.";
            expect(pic_acp_session_new(conn, &sopts, sid1, sizeof sid1, err, sizeof err) == 0,
                   "spec session/new default append succeeds");

            memset(&sopts, 0, sizeof sopts);
            sopts.cwd = ws;
            sopts.system_prompt = "Override prompt body.";
            sopts.system_prompt_mode = "override";
            expect(pic_acp_session_new(conn, &sopts, sid2, sizeof sid2, err, sizeof err) == 0,
                   "spec session/new override succeeds");

            pic_acp_close(conn);
        }
        f = fopen(speclog, "r");
        expect(f != NULL, "spec_sys.log created");
        if (f) {
            char buf[8192];
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            buf[n] = '\0';
            fclose(f);
            expect(strstr(buf, "\"systemPrompt\":{\"mode\":\"append\",\"content\":[{\"type\":\"text\",\"text\":\"Append custom note.\"}]}") !=
                       NULL,
                   "spec session/new emitted top-level append systemPrompt");
            expect(strstr(buf, "\"systemPrompt\":{\"mode\":\"override\",\"content\":[{\"type\":\"text\",\"text\":\"Override prompt body.\"}]}") !=
                       NULL,
                   "spec session/new emitted top-level override systemPrompt");
            expect(strstr(buf, "\"_meta\":{\"systemPrompt\"") == NULL,
                   "spec session/new omitted legacy _meta.systemPrompt");
        }
    }

    /* Legacy _meta.systemPrompt capability: emits _meta.systemPrompt and NO top-level systemPrompt. */
    {
        char metalog[700];
        const char *argv_meta[] = {fake_acp, "--meta-sysprompt", "--log", metalog, NULL};
        pic_acp_target t;
        pic_acp_conn *conn;
        (void)snprintf(metalog, sizeof metalog, "%s/meta_sys.log", dir);
        memset(&t, 0, sizeof t);
        t.name = "stdio-meta";
        t.argv = argv_meta;
        t.cwd = ws;
        t.timeout_ms = 10000;
        conn = pic_acp_open(&t, err, sizeof err);
        expect(conn != NULL, "meta-sysprompt fake_acp open succeeds");
        if (conn) {
            char msid[64];
            pic_acp_session_opts sopts;
            expect(pic_acp_supports_spec_system_prompt(conn) == 0, "meta-only agent does not report spec systemPrompt");
            expect(pic_acp_supports_system_prompt(conn) == 1, "meta-only agent reports supports_system_prompt");
            memset(&sopts, 0, sizeof sopts);
            sopts.cwd = ws;
            sopts.system_prompt = "Legacy meta prompt.";
            expect(pic_acp_session_new(conn, &sopts, msid, sizeof msid, err, sizeof err) == 0,
                   "meta session/new succeeds");
            pic_acp_close(conn);
        }
        f = fopen(metalog, "r");
        expect(f != NULL, "meta_sys.log created");
        if (f) {
            char buf[8192];
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            buf[n] = '\0';
            fclose(f);
            expect(strstr(buf, "\"_meta\":{\"systemPrompt\":\"Legacy meta prompt.\"}") != NULL,
                   "meta session/new emitted _meta.systemPrompt");
            expect(strstr(buf, "\"systemPrompt\":{\"mode\"") == NULL,
                   "meta session/new omitted top-level spec systemPrompt");
        }
    }

    /* Built-in "pic" harness resolution: noos refusal, self-exe stdio launch, _meta.pic.systemPrompt,
     * and custom saved "pic" override. */
    if (pic_bin && *pic_bin && access(pic_bin, X_OK) == 0) {
        pic_acp_conn *pconn;
        char *np;
        pic_acp_set_self_exe(pic_bin);
        /* In noos mode (stdio pipes unregistered) without a saved "pic" row, opening "pic" gives actionable error. */
        pic_acp_pipe_register(NULL);
        err[0] = '\0';
        expect(pic_acp_harness_open("pic", ws, 5000, err, sizeof err) == NULL,
               "noos built-in pic harness fails without saved row");
        expect(strstr(err, "pic harnesses add pic") != NULL,
               "noos built-in pic error instructs user to register remote pic harness");

        /* In hosted mode, built-in "pic" launches [self_exe, "acp", "-C", cwd] transparently. */
        pic_acp_pipe_register(&pic_acp_host_pipes);
        expect(pic_acp_harness_test("pic", summary, sizeof summary, err, sizeof err) == 0,
               "built-in pic harness test succeeds");
        expect(strstr(summary, "pic ") != NULL && strstr(summary, "(ACP v1)") != NULL,
               "built-in pic harness test summary has pic and ACP v1");
        pconn = pic_acp_harness_open("pic", ws, 10000, err, sizeof err);
        expect(pconn != NULL, "built-in pic harness open succeeds");
        if (pconn) {
            expect(strcmp(pic_acp_agent_name(pconn), "pic") == 0, "built-in pic agent_name == pic");
            expect(pic_acp_protocol_version(pconn) == 1, "built-in pic protocol_version == 1");
            expect(pic_acp_supports_system_prompt(pconn) == 1,
                   "built-in pic advertises systemPrompt support");
            expect(pic_acp_supports_spec_system_prompt(pconn) == 1,
                   "built-in pic advertises spec sessionCapabilities.systemPrompt support");
            np = pic_acp_prepend_preamble(pconn, "TERSE", "hello");
            expect(np && strcmp(np, "hello") == 0, "prepend_preamble skips prefix when agent supports systemPrompt");
            free(np);
            pic_acp_close(pconn);
        }

        /* End-to-end Slice 1 C client -> Slice 2 `pic acp --provider-script`:
         * session/new (ask-all) + bidirectional session/request_permission + forkFrom. */
        {
            char scriptp[700], dbp[700], outp[700], psid[64], fsid[64];
            const char *argv_pic[] = {pic_bin, "acp", "-C", ws, "--db", dbp, "--provider-script", scriptp, NULL};
            pic_acp_target pt;
            pic_acp_session_opts sopts;
            pic_acp_callbacks pcb;
            test_cb_ctx ptctx;
            pic_acp_prompt_result pres;
            (void)snprintf(scriptp, sizeof scriptp, "%s/pic_acp.script", dir);
            (void)snprintf(dbp, sizeof dbp, "%s/pic_acp.sqlite", dir);
            (void)snprintf(outp, sizeof outp, "%s/from_c_client.txt", ws);
            f = fopen(scriptp, "w");
            expect(f != NULL, "create pic_acp.script");
            if (f) {
                fputs("tool write from_c_client.txt c-client-ok\ntext client-server-done\n", f);
                fclose(f);
            }
            memset(&pt, 0, sizeof pt);
            pt.name = "pic-live";
            pt.argv = argv_pic;
            pt.cwd = ws;
            pt.timeout_ms = 10000;
            pconn = pic_acp_open(&pt, err, sizeof err);
            expect(pconn != NULL, "C client pic_acp_open against pic acp --provider-script");
            if (pconn) {
                memset(&sopts, 0, sizeof sopts);
                sopts.cwd = ws;
                sopts.permission_mode = "ask-all";
                sopts.system_prompt = "Concise agent caller.";
                expect(pic_acp_session_new(pconn, &sopts, psid, sizeof psid, err, sizeof err) == 0,
                       "C client session/new against pic acp");
                memset(&ptctx, 0, sizeof ptctx);
                ptctx.ws = ws;
                ptctx.stop_write_fd = -1;
                memset(&pcb, 0, sizeof pcb);
                pcb.ctx = &ptctx;
                pcb.read_only = 0;
                pcb.workspace = ws;
                pcb.on_text = cb_text;
                pcb.on_permission = cb_perm_allow_pic;
                expect(pic_acp_prompt(pconn, psid, "create file", &pcb, -1, &pres, err, sizeof err) == 0,
                       "C client session/prompt + permission against pic acp");
                expect(ptctx.perm_calls == 1, "C client answered 1 session/request_permission from pic acp");
                expect(pres.text && strcmp(pres.text, "client-server-done") == 0,
                       "C client received final streamed text from pic acp");
                expect(strcmp(pres.stop_reason, "end_turn") == 0, "C client got end_turn from pic acp");
                expect(access(outp, R_OK) == 0, "pic acp wrote file after C client allowed permission");
                pic_acp_prompt_result_free(&pres);

                /* Fork the completed session through _meta.pic.forkFrom. */
                memset(&sopts, 0, sizeof sopts);
                sopts.cwd = ws;
                sopts.fork_from = psid;
                sopts.db_path = dbp;
                expect(pic_acp_session_new(pconn, &sopts, fsid, sizeof fsid, err, sizeof err) == 0,
                       "C client session/new with _meta.pic.forkFrom against pic acp");
                expect(fsid[0] != '\0' && strcmp(fsid, psid) != 0, "forked session has distinct sessionId");
                pic_acp_close(pconn);
            }
        }

        /* A custom saved "pic" row overrides built-in "pic". */
        {
            const char *argv_custom[] = {fake_acp, NULL};
            expect(pic_acp_harness_add_stdio("pic", argv_custom, 1, err, sizeof err) == 0,
                   "save custom pic harness override");
            pconn = pic_acp_harness_open("pic", ws, 5000, err, sizeof err);
            expect(pconn != NULL, "custom pic harness override opens");
            if (pconn) {
                expect(strcmp(pic_acp_agent_name(pconn), "fake-acp") == 0,
                       "custom saved pic row wins over built-in pic");
                pic_acp_close(pconn);
            }
            expect(pic_acp_harness_remove("pic") == 1, "remove custom pic override");
        }
    }

    /* Registry check for stdio harness, existence helper, and transport helper. */
    {
        const char *argv_reg[] = {fake_acp, NULL};
        expect(pic_acp_harness_exists("pic") == 1, "built-in pic harness exists");
        expect(pic_acp_harness_exists("nonexistent-xyz") == 0, "unknown harness does not exist");
        expect(strcmp(pic_acp_harness_transport("pic"), "stdio") == 0, "built-in pic transport is stdio");
        expect(pic_acp_harness_add_stdio("local", argv_reg, 1, err, sizeof err) == 0, "registry add stdio");
        expect(pic_acp_harness_exists("local") == 1, "saved stdio harness exists");
        expect(strcmp(pic_acp_harness_transport("local"), "stdio") == 0, "saved stdio harness transport is stdio");
        expect(pic_acp_harness_test("local", summary, sizeof summary, err, sizeof err) == 0, "registry test stdio");
        expect(strstr(summary, "fake-acp 1.2.3") != NULL, "registry test summary includes agent name/version");
        expect(pic_acp_harness_remove("local") == 1, "registry remove stdio");
        expect(pic_acp_harness_exists("local") == 0, "removed harness no longer exists");
        expect(pic_acp_harness_remove("local") == 0, "registry second remove returns 0");
    }

    /* Standard ACP session/set_mode, session/set_config_option (model/effort), and session/set_model. */
    {
        char mlog[700];
        const char *argv_modes[] = {fake_acp, "--modes", "--log", mlog, NULL};
        const char *argv_smodels[] = {fake_acp, "--session-models", "--log", mlog, NULL};
        pic_acp_target mt;
        pic_acp_conn *mc;
        pic_acp_session_opts msopts;
        char msid[128] = "";
        FILE *lf;
        char lbuf[16384];
        size_t ln;

        /* 1. read-only -> plan, default active_model = "opus", plus set_config_option for model & effort. */
        (void)snprintf(mlog, sizeof mlog, "%s/modes-ro.log", dir);
        memset(&mt, 0, sizeof mt);
        mt.name = "fake-modes";
        mt.argv = argv_modes;
        mt.cwd = ws;
        mt.timeout_ms = 5000;
        mc = pic_acp_open(&mt, err, sizeof err);
        expect(mc != NULL, "open fake_acp --modes (read-only)");
        if (mc) {
            memset(&msopts, 0, sizeof msopts);
            msopts.cwd = ws;
            msopts.permission_mode = "read-only";
            expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                   "session/new read-only maps to plan");
            expect(strcmp(pic_acp_active_model(mc), "opus") == 0, "learned active_model 'opus' from configOptions");
            expect(strcmp(pic_acp_active_effort(mc), "medium") == 0, "learned active_effort 'medium' from configOptions");
            expect(strcmp(pic_acp_available_models(mc), "opus, sonnet") == 0,
                   "learned available_models from configOptions");
            expect(strcmp(pic_acp_available_efforts(mc), "low, medium, high") == 0,
                   "learned available_efforts from configOptions");

            /* Live pic_acp_configure: model, effort, permission_mode + refusal propagation. */
            expect(pic_acp_configure(mc, msid, "sonnet", "high", "ask-user", err, sizeof err) == 0,
                   "live pic_acp_configure switches model, effort, and permission mode");
            expect(strcmp(pic_acp_active_model(mc), "sonnet") == 0, "configure updated active_model to sonnet");
            expect(strcmp(pic_acp_active_effort(mc), "high") == 0, "configure updated active_effort to high");
            expect(strcmp(pic_acp_available_models(mc), "opus, sonnet") == 0,
                   "available_models preserved after set_config_option reply without options array");
            expect(pic_acp_configure(mc, msid, "bad-model", NULL, NULL, err, sizeof err) == -1 &&
                       strstr(err, "bad-model") != NULL,
                   "live configure propagates model refusal error");
            expect(pic_acp_configure(mc, msid, NULL, "bad-effort", NULL, err, sizeof err) == -1 &&
                       strstr(err, "bad-effort") != NULL,
                   "live configure propagates effort refusal error");
            expect(pic_acp_configure(mc, msid, "opus\x07", NULL, NULL, err, sizeof err) == -1,
                   "live configure rejects ASCII control char in model");
            expect(pic_acp_configure(mc, msid, NULL, "high\xc2\x85", NULL, err, sizeof err) == -1,
                   "live configure rejects UTF-8 C1 control in thinking");
            expect(pic_acp_configure(mc, msid, NULL, NULL, "bogus-mode", err, sizeof err) == -1,
                   "live configure rejects unknown permission_mode");

            /* Explicit model & thinking trigger session/set_config_option. */
            msopts.permission_mode = "ask-user";
            msopts.model = "sonnet";
            msopts.thinking = "high";
            expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                   "session/new ask-user + model/thinking");
            expect(strcmp(pic_acp_active_model(mc), "sonnet") == 0, "active_model updated to 'sonnet'");

            /* allow -> bypassPermissions. */
            msopts.permission_mode = "allow";
            msopts.model = NULL;
            msopts.thinking = NULL;
            expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                   "session/new allow maps to bypassPermissions");
            pic_acp_close(mc);

            lf = fopen(mlog, "rb");
            expect(lf != NULL, "modes log exists");
            if (lf) {
                ln = fread(lbuf, 1, sizeof lbuf - 1, lf);
                lbuf[ln] = '\0';
                fclose(lf);
                expect(strstr(lbuf, "\"method\":\"session/set_mode\"") != NULL, "sent session/set_mode");
                expect(strstr(lbuf, "\"modeId\":\"plan\"") != NULL, "read-only mapped to modeId plan");
                expect(strstr(lbuf, "\"modeId\":\"default\"") != NULL, "ask-user mapped to modeId default");
                expect(strstr(lbuf, "\"modeId\":\"bypassPermissions\"") != NULL, "allow mapped to bypassPermissions");
                expect(strstr(lbuf, "\"method\":\"session/set_config_option\"") != NULL,
                       "sent session/set_config_option");
                expect(strstr(lbuf, "\"configId\":\"model\",\"value\":\"sonnet\"") != NULL,
                       "applied model via set_config_option");
                expect(strstr(lbuf, "\"configId\":\"effort\",\"value\":\"high\"") != NULL,
                       "applied effort via set_config_option");
            }
        }

        /* 2. session/set_model fallback when harness advertises models.availableModels. */
        (void)snprintf(mlog, sizeof mlog, "%s/smodels.log", dir);
        memset(&mt, 0, sizeof mt);
        mt.name = "fake-smodels";
        mt.argv = argv_smodels;
        mt.cwd = ws;
        mt.timeout_ms = 5000;
        mc = pic_acp_open(&mt, err, sizeof err);
        expect(mc != NULL, "open fake_acp --session-models");
        if (mc) {
            memset(&msopts, 0, sizeof msopts);
            msopts.cwd = ws;
            expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                   "session/new with models.currentModelId");
            expect(strcmp(pic_acp_active_model(mc), "gemini-4-neon-high") == 0,
                   "learned active_model 'gemini-4-neon-high' from models.currentModelId");
            expect(strcmp(pic_acp_available_models(mc), "gemini-4-neon-high, gemini-4-flash") == 0,
                   "learned available_models from models.availableModels");
            expect(pic_acp_configure(mc, msid, "gemini-4-flash", NULL, NULL, err, sizeof err) == 0,
                   "live configure uses session/set_model when models.availableModels advertised");
            expect(strcmp(pic_acp_active_model(mc), "gemini-4-flash") == 0,
                   "active_model updated via live configure set_model");

            msopts.model = "gemini-4-flash";
            expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                   "session/new triggers session/set_model");
            expect(strcmp(pic_acp_active_model(mc), "gemini-4-flash") == 0,
                   "active_model updated to 'gemini-4-flash' via session/set_model");
            pic_acp_close(mc);

            lf = fopen(mlog, "rb");
            expect(lf != NULL, "smodels log exists");
            if (lf) {
                ln = fread(lbuf, 1, sizeof lbuf - 1, lf);
                lbuf[ln] = '\0';
                fclose(lf);
                expect(strstr(lbuf, "\"method\":\"session/set_model\"") != NULL, "sent session/set_model");
                expect(strstr(lbuf, "\"modelId\":\"gemini-4-flash\"") != NULL, "applied modelId via set_model");
            }
        }

        /* 3. Negative tests: set_mode failure fails closed on read-only/ask-user; allow falls back
         *    from bypassPermissions to acceptEdits; auto-only harness fails closed on restrictive modes;
         *    failed set_config_option("model") falls back to session/set_model. */
        {
            const char *argv_rej[] = {fake_acp, "--modes", "--reject-set-mode", NULL};
            const char *argv_fb[] = {fake_acp, "--modes", "--reject-bypass", "--log", mlog, NULL};
            const char *argv_auto[] = {fake_acp, "--modes-auto-only", NULL};
            const char *argv_mfb[] = {fake_acp, "--modes", "--session-models", "--reject-config-model", "--log", mlog,
                                      NULL};

            memset(&mt, 0, sizeof mt);
            mt.name = "fake-rej";
            mt.argv = argv_rej;
            mt.cwd = ws;
            mt.timeout_ms = 5000;
            mc = pic_acp_open(&mt, err, sizeof err);
            expect(mc != NULL, "open fake_acp --reject-set-mode");
            if (mc) {
                memset(&msopts, 0, sizeof msopts);
                msopts.cwd = ws;
                msopts.permission_mode = "read-only";
                expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == -1,
                       "read-only fails closed when session/set_mode returns error");
                msopts.permission_mode = "ask-user";
                expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == -1,
                       "ask-user fails closed when session/set_mode returns error");
                pic_acp_close(mc);
            }

            (void)snprintf(mlog, sizeof mlog, "%s/modes-fb.log", dir);
            memset(&mt, 0, sizeof mt);
            mt.name = "fake-fb";
            mt.argv = argv_fb;
            mt.cwd = ws;
            mt.timeout_ms = 5000;
            mc = pic_acp_open(&mt, err, sizeof err);
            expect(mc != NULL, "open fake_acp --reject-bypass");
            if (mc) {
                memset(&msopts, 0, sizeof msopts);
                msopts.cwd = ws;
                msopts.permission_mode = "allow";
                expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                       "allow falls back from bypassPermissions to acceptEdits");
                pic_acp_close(mc);
                lf = fopen(mlog, "rb");
                expect(lf != NULL, "fallback log exists");
                if (lf) {
                    ln = fread(lbuf, 1, sizeof lbuf - 1, lf);
                    lbuf[ln] = '\0';
                    fclose(lf);
                    expect(strstr(lbuf, "\"modeId\":\"bypassPermissions\"") != NULL, "tried bypassPermissions first");
                    expect(strstr(lbuf, "\"modeId\":\"acceptEdits\"") != NULL, "fell back to acceptEdits");
                }
            }

            memset(&mt, 0, sizeof mt);
            mt.name = "fake-auto-only";
            mt.argv = argv_auto;
            mt.cwd = ws;
            mt.timeout_ms = 5000;
            mc = pic_acp_open(&mt, err, sizeof err);
            expect(mc != NULL, "open fake_acp --modes-auto-only");
            if (mc) {
                memset(&msopts, 0, sizeof msopts);
                msopts.cwd = ws;
                msopts.permission_mode = "read-only";
                expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == -1,
                       "read-only fails closed on auto-only harness");
                msopts.permission_mode = "ask-user";
                expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == -1,
                       "ask-user fails closed on auto-only harness");
                pic_acp_close(mc);
            }

            (void)snprintf(mlog, sizeof mlog, "%s/modes-mfb.log", dir);
            memset(&mt, 0, sizeof mt);
            mt.name = "fake-mfb";
            mt.argv = argv_mfb;
            mt.cwd = ws;
            mt.timeout_ms = 5000;
            mc = pic_acp_open(&mt, err, sizeof err);
            expect(mc != NULL, "open fake_acp --reject-config-model");
            if (mc) {
                memset(&msopts, 0, sizeof msopts);
                msopts.cwd = ws;
                msopts.permission_mode = "allow";
                msopts.model = "fallback-model";
                expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                       "session/new falls back from set_config_option(model) to set_model");
                expect(strcmp(pic_acp_active_model(mc), "fallback-model") == 0,
                       "active_model updated via set_model fallback");
                expect(pic_acp_configure(mc, msid, "opus", NULL, NULL, err, sizeof err) == 0,
                       "live configure falls back from set_config_option(model) to set_model");
                expect(strcmp(pic_acp_active_model(mc), "opus") == 0,
                       "live configure updated active_model via set_model fallback");
                pic_acp_close(mc);
            }

            /* Grouped configOptions[id="model"].options + live fail-closed mode rejection. */
            {
                const char *argv_grp[] = {fake_acp, "--grouped-models", NULL};
                memset(&mt, 0, sizeof mt);
                mt.name = "fake-grouped";
                mt.argv = argv_grp;
                mt.cwd = ws;
                mt.timeout_ms = 5000;
                mc = pic_acp_open(&mt, err, sizeof err);
                expect(mc != NULL, "open fake_acp --grouped-models");
                if (mc) {
                    memset(&msopts, 0, sizeof msopts);
                    msopts.cwd = ws;
                    expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                           "session/new with grouped configOptions succeeds");
                    expect(strcmp(pic_acp_available_models(mc), "opus, sonnet, haiku") == 0,
                           "parsed grouped and flat model options while ignoring non-object entries");
                    expect(strcmp(pic_acp_available_efforts(mc), "low, high") == 0,
                           "parsed effort options from grouped-models response");
                    pic_acp_close(mc);
                }

                memset(&mt, 0, sizeof mt);
                mt.name = "fake-live-rej";
                mt.argv = argv_rej;
                mt.cwd = ws;
                mt.timeout_ms = 5000;
                mc = pic_acp_open(&mt, err, sizeof err);
                expect(mc != NULL, "open fake_acp --reject-set-mode for live configure");
                if (mc) {
                    memset(&msopts, 0, sizeof msopts);
                    msopts.cwd = ws;
                    expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                           "session/new without mode succeeds on reject-set-mode");
                    expect(pic_acp_configure(mc, msid, NULL, NULL, "read-only", err, sizeof err) == -1,
                           "live configure fails closed when session/set_mode(plan) is refused");
                    pic_acp_close(mc);
                }

                /* Auto-approve currentModeId without availableModes still fails closed on restrictive modes. */
                {
                    const char *argv_anl[] = {fake_acp, "--modes-auto-no-list", NULL};
                    const char *argv_na[] = {fake_acp, "--modes-no-allow", NULL};
                    memset(&mt, 0, sizeof mt);
                    mt.name = "fake-auto-no-list";
                    mt.argv = argv_anl;
                    mt.cwd = ws;
                    mt.timeout_ms = 5000;
                    mc = pic_acp_open(&mt, err, sizeof err);
                    expect(mc != NULL, "open fake_acp --modes-auto-no-list");
                    if (mc) {
                        memset(&msopts, 0, sizeof msopts);
                        msopts.cwd = ws;
                        msopts.permission_mode = "read-only";
                        expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == -1,
                               "read-only fails closed on auto currentModeId without availableModes");
                        msopts.permission_mode = NULL;
                        expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                               "session/new without mode succeeds on auto-no-list");
                        expect(pic_acp_configure(mc, msid, NULL, NULL, "ask-user", err, sizeof err) == -1,
                               "live configure ask-user fails closed on auto currentModeId without availableModes");
                        pic_acp_close(mc);
                    }

                    memset(&mt, 0, sizeof mt);
                    mt.name = "fake-no-allow";
                    mt.argv = argv_na;
                    mt.cwd = ws;
                    mt.timeout_ms = 5000;
                    mc = pic_acp_open(&mt, err, sizeof err);
                    expect(mc != NULL, "open fake_acp --modes-no-allow");
                    if (mc) {
                        memset(&msopts, 0, sizeof msopts);
                        msopts.cwd = ws;
                        msopts.permission_mode = "read-only";
                        expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                               "session/new read-only succeeds on plan/default-only harness");
                        expect(pic_acp_configure(mc, msid, NULL, NULL, "allow", err, sizeof err) == 0,
                               "live configure allow leaves plan for default on plan/default-only harness");
                        pic_acp_close(mc);
                    }

                    {
                        char agy_log[700];
                        const char *argv_agy[] = {fake_acp, "--modes-agy", "--log", agy_log, NULL};
                        (void)snprintf(agy_log, sizeof agy_log, "%s/modes-agy.log", dir);
                        memset(&mt, 0, sizeof mt);
                        mt.name = "fake-agy";
                        mt.argv = argv_agy;
                        mt.cwd = ws;
                        mt.timeout_ms = 5000;
                        mc = pic_acp_open(&mt, err, sizeof err);
                        expect(mc != NULL, "open fake_acp --modes-agy");
                        if (mc) {
                            memset(&msopts, 0, sizeof msopts);
                            msopts.cwd = ws;
                            msopts.permission_mode = "read-only";
                            expect(pic_acp_session_new(mc, &msopts, msid, sizeof msid, err, sizeof err) == 0,
                                   "session/new read-only succeeds on agy-style harness");
                            expect(pic_acp_configure(mc, msid, NULL, NULL, "allow", err, sizeof err) == 0,
                                   "live configure allow from read-only succeeds on agy-style harness");
                            pic_acp_close(mc);
                            f = fopen(agy_log, "r");
                            expect(f != NULL, "agy-style log written");
                            if (f) {
                                char abuf[4096];
                                size_t n = fread(abuf, 1, sizeof abuf - 1, f);
                                abuf[n] = '\0';
                                fclose(f);
                                expect(strstr(abuf, "\"modeId\":\"plan\"") != NULL, "agy read-only set plan");
                                expect(strstr(abuf, "\"modeId\":\"auto\"") != NULL, "agy allow from read-only set auto");
                            }
                        }
                    }
                }
            }
        }
    }

    /* Remote HTTP+SSE check via tools/pic-acp-sidecar.py WITH pic_acp_pipe_register(NULL) (noos proof!). */
    if (sidecar && *sidecar && access(sidecar, R_OK) == 0) {
        char port_file[700], http_log[700], q_acp[1024], q_log[1024], cmd_arg[2200], url[256];
        pid_t spid;
        (void)snprintf(port_file, sizeof port_file, "%s/sidecar.port", dir);
        (void)snprintf(http_log, sizeof http_log, "%s/http.log", dir);
        shell_quote(fake_acp, q_acp, sizeof q_acp);
        shell_quote(http_log, q_log, sizeof q_log);
        (void)snprintf(cmd_arg, sizeof cmd_arg, "%s --log %s", q_acp, q_log);
        spid = fork();
        if (spid == 0) {
            const char *py = getenv("PIC_PYTHON");
            if (!py || !*py) {
                py = access("/opt/homebrew/bin/python3", X_OK) == 0 ? "/opt/homebrew/bin/python3"
                     : access("/usr/bin/python3", X_OK) == 0        ? "/usr/bin/python3"
                                                                    : "python3";
            }
            execlp(py, py, sidecar, "--host", "127.0.0.1", "--port-file", port_file, "--cmd", cmd_arg, (char *)NULL);
            _exit(127);
        }
        expect(spid > 0, "started pic-acp-sidecar.py");
        if (spid > 0) {
            int port = 0;
            for (int tries = 0; tries < 200; tries++) {
                FILE *pf = fopen(port_file, "r");
                if (pf) {
                    if (fscanf(pf, "%d", &port) == 1 && port > 0) {
                        fclose(pf);
                        break;
                    }
                    fclose(pf);
                }
                {
                    struct timespec nap = {0, 25000000};
                    (void)nanosleep(&nap, NULL);
                }
            }
            expect(port > 0, "sidecar wrote port file");
            if (port > 0) {
                pic_acp_conn *conn;
                /* Unregister stdio pipes to prove HTTP+SSE works in noos! */
                pic_acp_pipe_register(NULL);
                (void)snprintf(url, sizeof url, "http://127.0.0.1:%d/v1/acp", port);
                expect(pic_acp_harness_add_http("rem", url, NULL, NULL, NULL, err, sizeof err) == 0,
                       "registry add http harness in noos");
                expect(strcmp(pic_acp_harness_transport("rem"), "remote") == 0,
                       "saved http harness transport is remote");
                expect(pic_acp_harness_test("rem", summary, sizeof summary, err, sizeof err) == 0,
                       "registry test http harness in noos");
                expect(strstr(summary, "fake-acp 1.2.3") != NULL, "http test summary has fake-acp");
                /* Quota window merge + per-harness persistence in userdb. */
                {
                    char merged[PIC_ACP_QUOTA_CAP] = "", stored[PIC_ACP_QUOTA_CAP] = "";
                    const char *q1 =
                        "[{\"label\":\"5h\",\"used_pct\":28,\"remaining\":null,\"limit\":null,\"unit\":\"pct\","
                        "\"reset_ms\":1900000000000,\"observed_ms\":1800000000000,\"source\":\"acp\"}]";
                    const char *q2 =
                        "[{\"label\":\"7d\",\"used_pct\":94,\"remaining\":null,\"limit\":null,\"unit\":\"pct\","
                        "\"reset_ms\":1900005000000,\"observed_ms\":1800000001000,\"source\":\"acp\"}]";
                    expect(pic_acp_quota_merge_json(q1, q2, merged, sizeof merged) == 2,
                           "pic_acp_quota_merge_json merges disjoint labels");
                    expect(strstr(merged, "\"label\":\"5h\"") != NULL && strstr(merged, "\"label\":\"7d\"") != NULL &&
                               strstr(merged, "\"label\":\"5h\"") < strstr(merged, "\"label\":\"7d\""),
                           "merged windows keep canonical 5h-before-7d order");
                    expect(pic_acp_harness_quota_merge("rem", q1, merged, sizeof merged) == 1,
                           "harness_quota_merge stores first window");
                    expect(pic_acp_harness_quota_merge("rem", q2, merged, sizeof merged) == 2,
                           "harness_quota_merge merges second window into userdb");
                    expect(pic_acp_harness_quota_get("rem", stored, sizeof stored) == 1,
                           "harness_quota_get reads merged windows");
                    expect(strstr(stored, "\"label\":\"5h\"") != NULL && strstr(stored, "\"label\":\"7d\"") != NULL,
                           "persisted harness quota retains both 5h and 7d windows");
                    /* Multi-window canonical ordering, upsert update, and tight capacity truncation. */
                    {
                        char small[220] = "";
                        const char *q_multi_a =
                            "[{\"label\":\"overage\",\"used_pct\":12,\"remaining\":-1,\"limit\":-1,\"unit\":\"pct\","
                            "\"reset_ms\":10,\"observed_ms\":1,\"source\":\"acp\"},"
                            "{\"label\":\"7d sonnet\",\"used_pct\":40,\"remaining\":-1,\"limit\":-1,\"unit\":\"pct\","
                            "\"reset_ms\":20,\"observed_ms\":1,\"source\":\"acp\"}]";
                        const char *q_multi_b =
                            "[{\"label\":\"7d\",\"used_pct\":50,\"remaining\":-1,\"limit\":-1,\"unit\":\"pct\","
                            "\"reset_ms\":30,\"observed_ms\":2,\"source\":\"acp\"},"
                            "{\"label\":\"5h\",\"used_pct\":15,\"remaining\":-1,\"limit\":-1,\"unit\":\"pct\","
                            "\"reset_ms\":40,\"observed_ms\":2,\"source\":\"acp\"},"
                            "{\"label\":\"overage\",\"used_pct\":88,\"remaining\":-1,\"limit\":-1,\"unit\":\"pct\","
                            "\"reset_ms\":50,\"observed_ms\":3,\"source\":\"acp\"}]";
                        expect(pic_acp_quota_merge_json(q_multi_a, q_multi_b, merged, sizeof merged) == 4,
                               "quota merge upserts 4 distinct windows");
                        const char *p5h = strstr(merged, "\"label\":\"5h\"");
                        const char *p7d = strstr(merged, "\"label\":\"7d\"");
                        const char *p7s = strstr(merged, "\"label\":\"7d sonnet\"");
                        const char *pov = strstr(merged, "\"label\":\"overage\"");
                        expect(p5h && p7d && p7s && pov && p5h < p7d && p7d < p7s && p7s < pov,
                               "quota merge orders 5h < 7d < 7d sonnet < overage");
                        expect(strstr(pov, "\"used_pct\":88") != NULL,
                               "quota merge incoming window updates existing overage label");
                        int fit = pic_acp_quota_merge_json(q_multi_a, q_multi_b, small, sizeof small);
                        expect(fit == 1 && strstr(small, "\"label\":\"5h\"") != NULL &&
                                   strstr(small, "\"label\":\"7d\"") == NULL,
                               "quota merge truncates cleanly at buffer cap without overflowing");
                    }
                }
                conn = pic_acp_harness_open("rem", ws, 5000, err, sizeof err);
                expect(conn != NULL, "http pic_acp_harness_open succeeds in noos");
                if (conn) {
                    expect(pic_acp_http_session(conn)[0] != '\0', "http captured Acp-Session-Id");
                    run_protocol_suite("http-sse-noos", conn, ws);
                    pic_acp_close(conn);
                }
                expect(pic_acp_harness_remove("rem") == 1, "registry remove http harness");
            }
            (void)kill(spid, SIGTERM);
            (void)waitpid(spid, NULL, 0);
        }
    }

    /* 7. ACP session/resume & session/load capability detection, fallback, and errors. */
    {
        pic_acp_conn *conn;
        pic_acp_target tgt;
        pic_acp_session_opts sopts;
        pic_acp_prompt_result res;
        const char *argv_no[] = {fake_acp, NULL};
        const char *argv_res[] = {fake_acp, "--resume", "--modes", NULL};
        const char *argv_load[] = {fake_acp, "--load-only", NULL};
        const char *argv_fb[] = {fake_acp, "--resume-fallback", NULL};

        pic_acp_pipe_register(&pic_acp_host_pipes);
        memset(&sopts, 0, sizeof sopts);
        sopts.cwd = ws;
        sopts.permission_mode = "allow";

        memset(&tgt, 0, sizeof tgt);
        tgt.name = "resume-no";
        tgt.argv = argv_no;
        tgt.cwd = ws;
        tgt.timeout_ms = 5000;
        conn = pic_acp_open(&tgt, err, sizeof err);
        expect(conn != NULL, "resume-test: open unsupported agent");
        if (conn) {
            expect(pic_acp_supports_session_load(conn) == 0, "unsupported agent reports supports_session_load == 0");
            expect(pic_acp_session_load(conn, "sess-acp-1", &sopts, err, sizeof err) == -1,
                   "session_load fails cleanly when unsupported");
            pic_acp_close(conn);
        }

        tgt.name = "resume-yes";
        tgt.argv = argv_res;
        conn = pic_acp_open(&tgt, err, sizeof err);
        expect(conn != NULL, "resume-test: open --resume --modes agent");
        if (conn) {
            expect(pic_acp_supports_session_load(conn) == 1, "--resume agent reports supports_session_load == 1");
            expect(pic_acp_session_load(conn, "sess-resumed-42", &sopts, err, sizeof err) == 0,
                   "session/resume succeeds");
            expect(strcmp(pic_acp_active_model(conn), "opus") == 0, "session/resume populates active model");
            expect(strstr(pic_acp_available_models(conn), "sonnet") != NULL,
                   "session/resume populates available models");
            memset(&res, 0, sizeof res);
            expect(pic_acp_prompt(conn, "sess-resumed-42", "which-session", NULL, -1, &res, err, sizeof err) == 0,
                   "prompt on resumed session succeeds");
            expect(res.text && strcmp(res.text, "SESSION:sess-resumed-42") == 0,
                   "prompt after session/resume runs on exact resumed sessionId");
            pic_acp_prompt_result_free(&res);
            expect(pic_acp_session_load(conn, "missing", &sopts, err, sizeof err) == -1,
                   "session/resume surfaces missing session error");
            pic_acp_close(conn);
        }

        tgt.name = "resume-load";
        tgt.argv = argv_load;
        conn = pic_acp_open(&tgt, err, sizeof err);
        expect(conn != NULL, "resume-test: open --load-only agent");
        if (conn) {
            expect(pic_acp_supports_session_load(conn) == 1, "--load-only agent reports supports_session_load == 1");
            expect(pic_acp_session_load(conn, "sess-loaded-7", &sopts, err, sizeof err) == 0,
                   "session/load succeeds directly when resume is not advertised");
            memset(&res, 0, sizeof res);
            expect(pic_acp_prompt(conn, "sess-loaded-7", "which-session", NULL, -1, &res, err, sizeof err) == 0,
                   "prompt after session/load succeeds");
            expect(res.text && strcmp(res.text, "SESSION:sess-loaded-7") == 0,
                   "prompt after session/load runs on exact loaded sessionId");
            pic_acp_prompt_result_free(&res);
            pic_acp_close(conn);
        }

        tgt.name = "resume-fb";
        tgt.argv = argv_fb;
        conn = pic_acp_open(&tgt, err, sizeof err);
        expect(conn != NULL, "resume-test: open --resume-fallback agent");
        if (conn) {
            expect(pic_acp_session_load(conn, "sess-fb-9", &sopts, err, sizeof err) == 0,
                   "session/resume -32601 falls back cleanly to session/load");
            memset(&res, 0, sizeof res);
            expect(pic_acp_prompt(conn, "sess-fb-9", "which-session", NULL, -1, &res, err, sizeof err) == 0,
                   "prompt after -32601 fallback succeeds");
            expect(res.text && strcmp(res.text, "SESSION:sess-fb-9") == 0,
                   "prompt after fallback runs on exact loaded sessionId");
            pic_acp_prompt_result_free(&res);
            pic_acp_close(conn);
        }
    }

    if (failures == 0) {
        puts("PASS: ACP wire (stdio + HTTP+SSE noos), path containment, read-only guard, cancellation, and registry");
    }
    return failures != 0;
}
