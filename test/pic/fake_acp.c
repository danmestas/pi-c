/* Test-only ACP v1 stdio agent: speaks JSON-RPC 2.0 NDJSON on stdin/stdout, exercising
 * initialize, session/new, session/prompt (text/thought/tool/subagent_update), server-to-client
 * fs/read_text_file, fs/write_text_file, session/request_permission, unknown method, and
 * session/cancel. Self-terminates via alarm() so a failed test can never leave it behind. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static FILE *logf;
static char cur_session_id[128] = "sess-acp-1";

static void log_line(const char *line) {
    if (logf) {
        fprintf(logf, "%s\n", line);
        fflush(logf);
    }
}

static void emit(const char *json) {
    fputs(json, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

/* Extracts the raw integer id (returns 1 if found) from a simple JSON-RPC object line. */
static int extract_int_field(const char *s, const char *key, long long *out) {
    char pat[64];
    const char *p;
    (void)snprintf(pat, sizeof pat, "\"%s\":", key);
    p = strstr(s, pat);
    if (!p) {
        return 0;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != '-' && (*p < '0' || *p > '9')) {
        return 0;
    }
    *out = strtoll(p, NULL, 10);
    return 1;
}

/* Extracts a simple JSON string value for KEY into OUT (unescapes \", \\, \n). Returns 1 if found. */
static int extract_str_field(const char *s, const char *key, char *out, size_t cap) {
    char pat[64];
    const char *p;
    size_t n = 0;
    (void)snprintf(pat, sizeof pat, "\"%s\":", key);
    p = strstr(s, pat);
    if (!p) {
        return 0;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != '"') {
        return 0;
    }
    p++;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') {
                out[n++] = '\n';
            } else if (*p == 'r') {
                out[n++] = '\r';
            } else if (*p == 't') {
                out[n++] = '\t';
            } else {
                out[n++] = *p;
            }
        } else {
            out[n++] = *p;
        }
        p++;
    }
    out[n] = '\0';
    return 1;
}

static void json_escape(const char *src, char *out, size_t cap) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && n + 6 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            out[n++] = '\\';
            out[n++] = (char)*p;
        } else if (*p == '\n') {
            out[n++] = '\\';
            out[n++] = 'n';
        } else if (*p == '\r') {
            out[n++] = '\\';
            out[n++] = 'r';
        } else if (*p == '\t') {
            out[n++] = '\\';
            out[n++] = 't';
        } else if (*p >= 0x20) {
            out[n++] = (char)*p;
        }
    }
    out[n] = '\0';
}

static void emit_text_chunk(const char *text) {
    char esc[8192], buf[9000];
    json_escape(text, esc, sizeof esc);
    (void)snprintf(buf, sizeof buf,
                   "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
                   "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"%s\"}}}}",
                   esc);
    emit(buf);
}

static int read_reply_line(char *buf, size_t cap, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, timeout_ms) <= 0) {
        return 0;
    }
    if (!fgets(buf, (int)cap, stdin)) {
        return 0;
    }
    buf[strcspn(buf, "\r\n")] = '\0';
    log_line(buf);
    return 1;
}

static void handle_prompt(long long id, const char *line) {
    char prompt[8192] = "", rep[8192], msg[8300], esc[8192], out[9000];
    const char *cmd;
    (void)extract_str_field(line, "text", prompt, sizeof prompt);
    cmd = prompt;
    if (strncmp(prompt, "You are running as a subagent", 29) == 0) {
        const char *sep = strstr(prompt, "\n\n");
        if (sep) {
            const char *tail = sep + 2;
            const char *next;
            while ((next = strstr(tail, "\n\n")) != NULL) {
                tail = next + 2;
            }
            cmd = tail;
        }
    }

    if (strstr(line, "\"type\":\"image\"") != NULL) {
        char mime[64] = "";
        (void)extract_str_field(line, "mimeType", mime, sizeof mime);
        (void)snprintf(msg, sizeof msg, "IMAGE_SEEN:%s:%s", mime[0] ? mime : "unknown", cmd);
        emit_text_chunk(msg);
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "stream") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\",\"text\":\"thinking...\"}}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc-1\",\"title\":\"Inspect code\","
             "\"kind\":\"read\",\"status\":\"in_progress\"}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc-1\",\"status\":\"completed\"}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"subagent_update\",\"childSessionId\":\"child-1\","
             "\"parentSessionId\":\"sess-acp-1\",\"state\":\"running\",\"title\":\"Research module\",\"costUsd\":0.0025}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"subagent_update\",\"childSessionId\":\"child-1\","
             "\"parentSessionId\":\"sess-acp-1\",\"state\":\"idle\",\"title\":\"Research module\",\"costUsd\":0.004}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":12000,\"size\":200000,"
             "\"cost\":{\"amount\":0.0055,\"currency\":\"USD\"}}}}");
        emit_text_chunk("Hello ");
        emit_text_chunk("from fake-acp!");
        (void)snprintf(out, sizeof out,
                       "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\","
                       "\"usage\":{\"inputTokens\":42,\"outputTokens\":17,\"costUsd\":0.0055}}}",
                       id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "progressive-tool") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc-prog\",\"title\":\"Read File\","
             "\"kind\":\"read\",\"status\":\"pending\"}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc-prog\","
             "\"title\":\"Read src/acp_wire.h (1 - 20)\",\"status\":\"in_progress\"}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc-prog\","
             "\"title\":null,\"status\":\"in_progress\"}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc-prog\","
             "\"title\":null,\"status\":\"completed\"}}}");
        emit_text_chunk("PROGRESSIVE_TOOL_OK");
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "usage-only") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":48000,\"size\":200000,"
             "\"cost\":{\"amount\":0.0235,\"currency\":\"USD\"}}}}");
        emit_text_chunk("USAGE_ONLY_OK");
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "quota-update") == 0) {
        long long now_s = (long long)time(NULL);
        long long r5h = now_s + 3600;
        long long r7d = now_s + 3 * 3600 + 1800;
        (void)snprintf(
            out, sizeof out,
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
            "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":45333,\"size\":1000000,"
            "\"_meta\":{\"_claude/rateLimit\":{\"status\":\"allowed_warning\",\"resetsAt\":%lld,"
            "\"rateLimitType\":\"seven_day\",\"utilization\":0.94,\"unifiedWindows\":{"
            "\"five_hour\":{\"utilization\":0.28,\"resetsAt\":%lld,\"status\":\"allowed\"},"
            "\"seven_day\":{\"utilization\":0.94,\"resetsAt\":%lld,\"status\":\"allowed_warning\"}}}}}}}",
            r7d, r5h, r7d);
        emit(out);
        /* Follow-up usage_update without _claude/rateLimit (real Claude ACP sends cost second). */
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":45333,\"size\":1000000,"
             "\"cost\":{\"amount\":0.012,\"currency\":\"USD\"}}}}");
        emit_text_chunk("QUOTA_UPDATE_OK");
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "quota-reject") == 0) {
        long long r5h = (long long)time(NULL) + 1800;
        (void)snprintf(
            out, sizeof out,
            "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32000,\"message\":\"rate limited\","
            "\"data\":{\"rateLimit\":{\"status\":\"rejected\",\"rateLimitType\":\"five_hour\","
            "\"utilization\":1.0,\"resetsAt\":%lld}}}}",
            id, r5h);
        emit(out);
        return;
    }

    if (strcmp(cmd, "usage-bogus") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":50000,\"size\":200000,"
             "\"cost\":{\"amount\":0.04,\"currency\":\"USD\"}}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":\"abc\",\"size\":{},"
             "\"cost\":{\"amount\":-5.0,\"currency\":\"USD\"}}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":true,\"size\":false,"
             "\"cost\":{\"amount\":true,\"currency\":\"USD\"}}}}");
        emit_text_chunk("USAGE_BOGUS_OK");
        (void)snprintf(out, sizeof out,
                       "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\","
                       "\"usage\":{\"costUsd\":-9.99}}}",
                       id);
        emit(out);
        return;
    }

    if (strncmp(prompt, "fs-read:", 8) == 0) {
        json_escape(prompt + 8, esc, sizeof esc);
        (void)snprintf(out, sizeof out,
                       "{\"jsonrpc\":\"2.0\",\"id\":901,\"method\":\"fs/read_text_file\","
                       "\"params\":{\"sessionId\":\"sess-acp-1\",\"path\":\"%s\"}}",
                       esc);
        emit(out);
        if (read_reply_line(rep, sizeof rep, 5000)) {
            char content[4096] = "", emsg[512] = "";
            if (extract_str_field(rep, "content", content, sizeof content)) {
                (void)snprintf(msg, sizeof msg, "READ_OK:%s", content);
            } else if (extract_str_field(rep, "message", emsg, sizeof emsg)) {
                (void)snprintf(msg, sizeof msg, "READ_ERR:%s", emsg);
            } else {
                (void)snprintf(msg, sizeof msg, "READ_OTHER:%s", rep);
            }
            emit_text_chunk(msg);
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strncmp(prompt, "fs-write:", 9) == 0) {
        json_escape(prompt + 9, esc, sizeof esc);
        (void)snprintf(out, sizeof out,
                       "{\"jsonrpc\":\"2.0\",\"id\":902,\"method\":\"fs/write_text_file\","
                       "\"params\":{\"sessionId\":\"sess-acp-1\",\"path\":\"%s\",\"content\":\"written-by-agent\"}}",
                       esc);
        emit(out);
        if (read_reply_line(rep, sizeof rep, 5000)) {
            char emsg[512] = "";
            if (strstr(rep, "\"error\"") && extract_str_field(rep, "message", emsg, sizeof emsg)) {
                (void)snprintf(msg, sizeof msg, "WRITE_ERR:%s", emsg);
            } else {
                (void)snprintf(msg, sizeof msg, "WRITE_OK");
            }
            emit_text_chunk(msg);
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(prompt, "ask-perm") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"id\":903,\"method\":\"session/request_permission\","
             "\"params\":{\"sessionId\":\"sess-acp-1\",\"toolCall\":{\"toolCallId\":\"tc-w\",\"title\":\"Edit file\","
             "\"kind\":\"edit\"},\"options\":[{\"optionId\":\"allow-once\",\"name\":\"Allow once\",\"kind\":\"allow_once\"},"
             "{\"optionId\":\"reject-once\",\"name\":\"Reject\",\"kind\":\"reject_once\"}]}}");
        if (read_reply_line(rep, sizeof rep, 5000)) {
            char opt[128] = "";
            if (extract_str_field(rep, "optionId", opt, sizeof opt)) {
                (void)snprintf(msg, sizeof msg, "PERM:selected:%s", opt);
            } else if (strstr(rep, "\"cancelled\"")) {
                (void)snprintf(msg, sizeof msg, "PERM:cancelled");
            } else {
                (void)snprintf(msg, sizeof msg, "PERM:other:%s", rep);
            }
            emit_text_chunk(msg);
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(prompt, "unknown-req") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"id\":904,\"method\":\"custom/unknown_method\",\"params\":{}}");
        if (read_reply_line(rep, sizeof rep, 5000)) {
            long long code = 0;
            (void)extract_int_field(rep, "code", &code);
            (void)snprintf(msg, sizeof msg, "UNKNOWN_CODE:%lld", code);
            emit_text_chunk(msg);
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(prompt, "slow-cancel") == 0) {
        emit_text_chunk("STARTING");
        for (int i = 0; i < 100; i++) {
            if (read_reply_line(rep, sizeof rep, 100)) {
                if (strstr(rep, "\"session/cancel\"")) {
                    (void)snprintf(out, sizeof out,
                                   "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"cancelled\"}}", id);
                    emit(out);
                    return;
                }
            }
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(prompt, "close-stderr") == 0) {
        close(STDERR_FILENO);
        (void)poll(NULL, 0, 50);
        emit_text_chunk("CLOSED_STDERR_OK");
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(prompt, "crash-stopped") == 0) {
        fputs("\x1b[31mworker stopped unexpectedly\x1b[0m\n", stderr);
        fflush(stderr);
        _exit(1);
    }

    if (strcmp(prompt, "err-code-zero") == 0) {
        (void)snprintf(out, sizeof out,
                       "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":0,\"message\":\"zero error\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(prompt, "silent-wait") == 0) {
        (void)poll(NULL, 0, 450);
        emit_text_chunk("SILENT_WAIT_OK");
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(prompt, "fs-read-nul") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"id\":905,\"method\":\"fs/read_text_file\","
             "\"params\":{\"sessionId\":\"sess-acp-1\",\"path\":\"hello.txt\\u0000ignored\"}}");
        if (read_reply_line(rep, sizeof rep, 5000)) {
            char emsg[512] = "";
            if (extract_str_field(rep, "message", emsg, sizeof emsg)) {
                (void)snprintf(msg, sizeof msg, "READ_ERR:%s", emsg);
            } else {
                (void)snprintf(msg, sizeof msg, "READ_OTHER:%s", rep);
            }
            emit_text_chunk(msg);
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strncmp(cmd, "env-check:", 10) == 0) {
        const char *val = getenv(cmd + 10);
        emit_text_chunk(val ? "ENV_PRESENT" : "ENV_ABSENT");
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "big-output") == 0) {
        char chunk[513];
        memset(chunk, 'A', 511);
        chunk[511] = '\n';
        chunk[512] = '\0';
        for (int i = 0; i < 118; i++) {
            emit_text_chunk(chunk);
        }
        emit_text_chunk("MARKER_END_60KB");
        (void)snprintf(out, sizeof out,
                       "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\","
                       "\"usage\":{\"inputTokens\":100,\"outputTokens\":15000,\"costUsd\":0.01}}}",
                       id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "slow-steer") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc-slow\",\"title\":\"Analyze repo\","
             "\"kind\":\"read\",\"status\":\"in_progress\"}}}");
        emit("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess-acp-1\","
             "\"update\":{\"sessionUpdate\":\"subagent_update\",\"childSessionId\":\"desc-child-1\","
             "\"parentSessionId\":\"sess-acp-1\",\"state\":\"running\",\"title\":\"Nested scanner\",\"costUsd\":0.99}}}");
        emit_text_chunk("WORKING_SLOW");
        for (int i = 0; i < 150; i++) {
            if (read_reply_line(rep, sizeof rep, 100)) {
                if (strstr(rep, "\"session/cancel\"")) {
                    (void)snprintf(out, sizeof out,
                                   "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"cancelled\"}}", id);
                    emit(out);
                    return;
                }
            }
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "ask-perm-slow") == 0) {
        emit("{\"jsonrpc\":\"2.0\",\"id\":910,\"method\":\"session/request_permission\","
             "\"params\":{\"sessionId\":\"sess-acp-1\",\"toolCall\":{\"toolCallId\":\"tc-perm\","
             "\"title\":\"Deploy change\",\"kind\":\"edit\"},\"options\":["
             "{\"optionId\":\"allow-once\",\"name\":\"Allow once\",\"kind\":\"allow_once\"},"
             "{\"optionId\":\"allow-always\",\"name\":\"Allow always\",\"kind\":\"allow_always\"},"
             "{\"optionId\":\"reject-once\",\"name\":\"Reject\",\"kind\":\"reject_once\"}]}}");
        if (read_reply_line(rep, sizeof rep, 15000)) {
            char opt[128] = "";
            if (extract_str_field(rep, "optionId", opt, sizeof opt)) {
                (void)snprintf(msg, sizeof msg, "PERM_RESULT:selected:%s", opt);
            } else if (strstr(rep, "\"cancelled\"")) {
                (void)snprintf(msg, sizeof msg, "PERM_RESULT:cancelled");
            } else {
                (void)snprintf(msg, sizeof msg, "PERM_RESULT:other:%s", rep);
            }
            emit_text_chunk(msg);
        }
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    if (strcmp(cmd, "which-session") == 0) {
        (void)snprintf(msg, sizeof msg, "SESSION:%s", cur_session_id);
        emit_text_chunk(msg);
        (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
        emit(out);
        return;
    }

    (void)snprintf(msg, sizeof msg, "Echo: %s", prompt);
    emit_text_chunk(msg);
    (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"stopReason\":\"end_turn\"}}", id);
    emit(out);
}

int main(int argc, char **argv) {
    const char *log_path = getenv("FAKE_ACP_LOG");
    const char *dirty = getenv("FAKE_ACP_DIRTY_META");
    const char *spec_env = getenv("FAKE_ACP_SPEC_SYSPROMPT");
    const char *modes_env = getenv("FAKE_ACP_MODES");
    const char *smodels_env = getenv("FAKE_ACP_SESSION_MODELS");
    int spec_sysprompt = (spec_env && *spec_env) ? 1 : 0;
    int meta_sysprompt = 0;
    int with_modes = (modes_env && *modes_env) ? 1 : 0;
    int with_smodels = (smodels_env && *smodels_env) ? 1 : 0;
    int modes_auto_only = 0;
    int modes_auto_no_list = 0;
    int modes_no_allow = 0;
    int modes_agy = 0;
    int reject_set_mode = 0;
    int reject_bypass = 0;
    int reject_config_model = 0;
    int grouped_models = 0;
    int with_resume = 0;
    int load_only = 0;
    int resume_fallback = 0;
    char cur_model[128] = "opus", cur_effort[128] = "medium";
    char line[16384], out[2048];
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            log_path = argv[++i];
        } else if (strcmp(argv[i], "--spec-sysprompt") == 0) {
            spec_sysprompt = 1;
        } else if (strcmp(argv[i], "--meta-sysprompt") == 0) {
            meta_sysprompt = 1;
        } else if (strcmp(argv[i], "--modes") == 0) {
            with_modes = 1;
        } else if (strcmp(argv[i], "--session-models") == 0) {
            with_smodels = 1;
        } else if (strcmp(argv[i], "--modes-auto-only") == 0) {
            modes_auto_only = 1;
        } else if (strcmp(argv[i], "--modes-auto-no-list") == 0) {
            modes_auto_no_list = 1;
        } else if (strcmp(argv[i], "--modes-no-allow") == 0) {
            modes_no_allow = 1;
        } else if (strcmp(argv[i], "--modes-agy") == 0) {
            modes_agy = 1;
        } else if (strcmp(argv[i], "--reject-set-mode") == 0) {
            reject_set_mode = 1;
        } else if (strcmp(argv[i], "--reject-bypass") == 0) {
            reject_bypass = 1;
        } else if (strcmp(argv[i], "--reject-config-model") == 0) {
            reject_config_model = 1;
        } else if (strcmp(argv[i], "--grouped-models") == 0) {
            grouped_models = 1;
        } else if (strcmp(argv[i], "--resume") == 0) {
            with_resume = 1;
        } else if (strcmp(argv[i], "--load-only") == 0) {
            load_only = 1;
        } else if (strcmp(argv[i], "--resume-fallback") == 0) {
            with_resume = 1;
            resume_fallback = 1;
        }
    }
    (void)alarm(60);
    if (log_path && *log_path) {
        logf = fopen(log_path, "a");
    }
    while (fgets(line, (int)sizeof line, stdin)) {
        char method[128] = "";
        long long id = 0;
        int has_id;
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0]) {
            continue;
        }
        log_line(line);
        has_id = extract_int_field(line, "id", &id);
        if (!extract_str_field(line, "method", method, sizeof method)) {
            continue;
        }
        if (strcmp(method, "initialize") == 0 && has_id) {
            if (dirty && *dirty) {
                (void)snprintf(out, sizeof out,
                               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":1,"
                               "\"agentInfo\":{\"name\":\"\\u001b[31mfake-acp\\u001b[0m\",\"version\":\"1.2.3\"},"
                               "\"agentCapabilities\":{\"loadSession\":false}}}",
                               id);
            } else if (spec_sysprompt) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":1,"
                    "\"agentInfo\":{\"name\":\"fake-acp\",\"version\":\"1.2.3\"},"
                    "\"agentCapabilities\":{\"loadSession\":false,\"promptCapabilities\":{\"embeddedContext\":true},"
                    "\"sessionCapabilities\":{\"systemPrompt\":{\"mode\":{\"override\":{}}}}}}}",
                    id);
            } else if (meta_sysprompt) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":1,"
                    "\"agentInfo\":{\"name\":\"fake-acp\",\"version\":\"1.2.3\"},"
                    "\"agentCapabilities\":{\"loadSession\":false,\"promptCapabilities\":{\"embeddedContext\":true},"
                    "\"_meta\":{\"systemPrompt\":true}}}}",
                    id);
            } else if (with_resume) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":1,"
                    "\"agentInfo\":{\"name\":\"fake-acp\",\"version\":\"1.2.3\"},"
                    "\"agentCapabilities\":{\"loadSession\":true,\"promptCapabilities\":{\"embeddedContext\":true},"
                    "\"sessionCapabilities\":{\"resume\":{}}}}}",
                    id);
            } else if (load_only) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":1,"
                    "\"agentInfo\":{\"name\":\"fake-acp\",\"version\":\"1.2.3\"},"
                    "\"agentCapabilities\":{\"loadSession\":true,\"promptCapabilities\":{\"embeddedContext\":true}}}}",
                    id);
            } else {
                (void)snprintf(out, sizeof out,
                               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":1,"
                               "\"agentInfo\":{\"name\":\"fake-acp\",\"version\":\"1.2.3\"},"
                               "\"agentCapabilities\":{\"loadSession\":false,\"promptCapabilities\":{\"embeddedContext\":true}}}}",
                               id);
            }
            emit(out);
        } else if (strcmp(method, "session/new") == 0 && has_id) {
            (void)snprintf(cur_session_id, sizeof cur_session_id, "sess-acp-1");
            if (modes_auto_only) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"modes\":{\"currentModeId\":\"auto\",\"availableModes\":[{\"id\":\"auto\",\"name\":\"Auto\"}]}}}",
                    id);
            } else if (modes_auto_no_list) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"modes\":{\"currentModeId\":\"auto\"}}}",
                    id);
            } else if (modes_no_allow) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"modes\":{\"currentModeId\":\"plan\",\"availableModes\":[{\"id\":\"plan\"},{\"id\":\"default\"}]}}}",
                    id);
            } else if (modes_agy) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"modes\":{\"currentModeId\":\"default\",\"availableModes\":["
                    "{\"id\":\"default\"},{\"id\":\"accept-edits\"},{\"id\":\"auto\"},{\"id\":\"plan\"}]}}}",
                    id);
            } else if (with_modes && with_smodels) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"modes\":{\"currentModeId\":\"auto\",\"availableModes\":["
                    "{\"id\":\"default\"},{\"id\":\"plan\"},{\"id\":\"auto\"},{\"id\":\"bypassPermissions\"}]},"
                    "\"configOptions\":[{\"id\":\"model\",\"currentValue\":\"%s\"}],"
                    "\"models\":{\"currentModelId\":\"%s\",\"availableModels\":[{\"modelId\":\"%s\"},{\"modelId\":\"fallback-model\"}]}}}",
                    id, cur_model, cur_model, cur_model);
            } else if (grouped_models) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"configOptions\":["
                    "{\"id\":\"model\",\"name\":\"Model\",\"currentValue\":\"%s\",\"options\":["
                    "{\"group\":\"flagship\",\"options\":[{\"value\":\"opus\"},{\"value\":\"sonnet\"}]},"
                    "{\"value\":\"haiku\"},\"not-an-object\"]},"
                    "{\"id\":\"effort\",\"name\":\"Effort\",\"currentValue\":\"%s\",\"options\":["
                    "{\"value\":\"low\"},{\"value\":\"high\"}]}]}}",
                    id, cur_model, cur_effort);
            } else if (with_modes) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"modes\":{\"currentModeId\":\"auto\",\"availableModes\":["
                    "{\"id\":\"default\",\"name\":\"Default\"},{\"id\":\"acceptEdits\",\"name\":\"Accept Edits\"},"
                    "{\"id\":\"plan\",\"name\":\"Plan\"},{\"id\":\"auto\",\"name\":\"Auto\"},"
                    "{\"id\":\"bypassPermissions\",\"name\":\"Bypass\"}]},"
                    "\"configOptions\":["
                    "{\"id\":\"model\",\"name\":\"Model\",\"currentValue\":\"%s\",\"options\":[{\"value\":\"opus\"},{\"value\":\"sonnet\"}]},"
                    "{\"id\":\"effort\",\"name\":\"Effort\",\"currentValue\":\"%s\",\"options\":[{\"value\":\"low\"},{\"value\":\"medium\"},{\"value\":\"high\"}]}]}}",
                    id, cur_model, cur_effort);
            } else if (with_smodels) {
                (void)snprintf(
                    out, sizeof out,
                    "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\","
                    "\"models\":{\"currentModelId\":\"gemini-4-neon-high\",\"availableModels\":["
                    "{\"modelId\":\"gemini-4-neon-high\",\"name\":\"Gemini 4 Neon High\"},"
                    "{\"modelId\":\"gemini-4-flash\",\"name\":\"Gemini 4 Flash\"}]}}}",
                    id);
            } else {
                (void)snprintf(out, sizeof out,
                               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"sessionId\":\"sess-acp-1\"}}", id);
            }
            emit(out);
        } else if ((strcmp(method, "session/resume") == 0 || strcmp(method, "session/load") == 0) && has_id) {
            char sid[128] = "";
            int is_resume = strcmp(method, "session/resume") == 0;
            (void)extract_str_field(line, "sessionId", sid, sizeof sid);
            if (!with_resume && !load_only) {
                (void)snprintf(out, sizeof out,
                               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}",
                               id);
                emit(out);
            } else if (is_resume && (load_only || resume_fallback)) {
                (void)snprintf(out, sizeof out,
                               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32601,\"message\":\"session/resume not supported\"}}",
                               id);
                emit(out);
            } else if (!sid[0] || strcmp(sid, "missing") == 0) {
                (void)snprintf(out, sizeof out,
                               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32002,\"message\":\"session not found\"}}",
                               id);
                emit(out);
            } else {
                (void)snprintf(cur_session_id, sizeof cur_session_id, "%s", sid);
                if (!is_resume) {
                    /* session/load replays prior history notifications before responding. */
                    emit_text_chunk("REPLAY_IGNORED_DURING_LOAD");
                }
                if (with_modes) {
                    (void)snprintf(
                        out, sizeof out,
                        "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{"
                        "\"modes\":{\"currentModeId\":\"auto\",\"availableModes\":["
                        "{\"id\":\"default\",\"name\":\"Default\"},{\"id\":\"acceptEdits\",\"name\":\"Accept Edits\"},"
                        "{\"id\":\"plan\",\"name\":\"Plan\"},{\"id\":\"auto\",\"name\":\"Auto\"},"
                        "{\"id\":\"bypassPermissions\",\"name\":\"Bypass\"}]},"
                        "\"configOptions\":["
                        "{\"id\":\"model\",\"name\":\"Model\",\"currentValue\":\"%s\",\"options\":[{\"value\":\"opus\"},{\"value\":\"sonnet\"}]},"
                        "{\"id\":\"effort\",\"name\":\"Effort\",\"currentValue\":\"%s\",\"options\":[{\"value\":\"low\"},{\"value\":\"medium\"},{\"value\":\"high\"}]}]}}",
                        id, cur_model, cur_effort);
                } else {
                    (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{}}", id);
                }
                emit(out);
            }
        } else if (strcmp(method, "session/set_mode") == 0 && has_id) {
            char mid[64] = "";
            (void)extract_str_field(line, "modeId", mid, sizeof mid);
            if (reject_set_mode || (reject_bypass && strcmp(mid, "bypassPermissions") == 0)) {
                (void)snprintf(out, sizeof out,
                               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32000,\"message\":\"mode refused\"}}",
                               id);
            } else {
                (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{}}", id);
            }
            emit(out);
        } else if (strcmp(method, "session/set_config_option") == 0 && has_id) {
            char cid[64] = "", val[128] = "";
            if (extract_str_field(line, "configId", cid, sizeof cid) &&
                extract_str_field(line, "value", val, sizeof val)) {
                if (reject_config_model && strcmp(cid, "model") == 0) {
                    (void)snprintf(
                        out, sizeof out,
                        "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32601,\"message\":\"config model unsupported\"}}",
                        id);
                    emit(out);
                    continue;
                }
                if (strcmp(cid, "model") == 0 && strcmp(val, "bad-model") == 0) {
                    (void)snprintf(
                        out, sizeof out,
                        "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32602,\"message\":\"unknown model bad-model\"}}",
                        id);
                    emit(out);
                    continue;
                }
                if (strcmp(cid, "effort") == 0 && strcmp(val, "bad-effort") == 0) {
                    (void)snprintf(
                        out, sizeof out,
                        "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32602,\"message\":\"unsupported effort bad-effort\"}}",
                        id);
                    emit(out);
                    continue;
                }
                if (strcmp(cid, "model") == 0) {
                    (void)snprintf(cur_model, sizeof cur_model, "%s", val);
                } else if (strcmp(cid, "effort") == 0) {
                    (void)snprintf(cur_effort, sizeof cur_effort, "%s", val);
                }
            }
            (void)snprintf(
                out, sizeof out,
                "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"configOptions\":["
                "{\"id\":\"model\",\"currentValue\":\"%s\"},{\"id\":\"effort\",\"currentValue\":\"%s\"}]}}",
                id, cur_model, cur_effort);
            emit(out);
        } else if (strcmp(method, "session/set_model") == 0 && has_id) {
            char mid[128] = "";
            if (extract_str_field(line, "modelId", mid, sizeof mid)) {
                if (strcmp(mid, "bad-model") == 0) {
                    (void)snprintf(
                        out, sizeof out,
                        "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32602,\"message\":\"unknown model bad-model\"}}",
                        id);
                    emit(out);
                    continue;
                }
                (void)snprintf(cur_model, sizeof cur_model, "%s", mid);
            }
            (void)snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{}}", id);
            emit(out);
        } else if (strcmp(method, "session/prompt") == 0 && has_id) {
            handle_prompt(id, line);
        } else if (has_id) {
            (void)snprintf(out, sizeof out,
                           "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}",
                           id);
            emit(out);
        }
    }
    if (logf) {
        fclose(logf);
    }
    return 0;
}
