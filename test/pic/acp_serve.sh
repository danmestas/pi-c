#!/bin/sh
# End-to-end tests for `pic acp` (ACP v1 JSON-RPC 2.0 server mode):
#   1. Built-in "pic" harness resolution (CLI + RPC, hosted + noos pic-inproc).
#   2. Stdio streaming with fake_server (thinking_delta, text_delta, tool_call, tool_call_update,
#      usage, _meta.systemPrompt, multi-turn history, _meta.pic.forkFrom isolation, session
#      load/list/close, JSON-RPC error codes).
#   3. Mid-task session/cancel during slow bash tool followed by immediate steering on same session.
#   4. Bidirectional session/request_permission (ask-all: reject_once denies write, allow_once writes).
#   5. Remote HTTP+SSE through tools/pic-acp-sidecar.py with TLS IP-SAN + --ca pin + permission
#      round-trip (and pic-inproc noos verification).
set -eu
PIC=${PIC:?set PIC to the pic binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SIDECAR="$ROOT/tools/pic-acp-sidecar.py"
PY=${PIC_PYTHON:-}
[ -n "$PY" ] && [ -x "$PY" ] || PY=$(python3 -c 'import sys; print(sys.executable)' 2>/dev/null </dev/null || :)
[ -n "$PY" ] || [ ! -x /opt/homebrew/bin/python3 ] || PY=/opt/homebrew/bin/python3
[ -n "$PY" ] || [ ! -x /usr/bin/python3 ] || PY=/usr/bin/python3
[ -n "$PY" ] || { printf 'SKIP: acp_serve.sh needs python3\n'; exit 0; }

T=$(mktemp -d "${TMPDIR:-/tmp}/pic-acp-serve.XXXXXX")
T=$(cd "$T" && pwd -P)
fpid=
spid=
stop_bg() {
    [ -n "$fpid" ] && kill "$fpid" 2>/dev/null && wait "$fpid" 2>/dev/null || :; fpid=
    [ -n "$spid" ] && kill "$spid" 2>/dev/null && wait "$spid" 2>/dev/null || :; spid=
}
cleanup() { stop_bg; [ -d "$T/ro_dir" ] && chmod 700 "$T/ro_dir" 2>/dev/null || :; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
sq() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }
unset PIC_TEST_PASSPHRASE SSL_CERT_FILE
mkdir -p "$T/home" "$T/ws" "$T/ws_cancel" "$T/ws_perm" "$T/ws_http" "$T/ws_guard" "$T/ro_dir" "$T/reqlog"
export HOME="$T/home" PIC_MODEL_CATALOG=offline PIC_PI_EXPORT=0 PIC_NO_KEY_CHECKS=1

# 1. Built-in "pic" harness works out of the box via CLI and RPC without saving a row,
#    and works in a read-only directory without creating .pic/.
chmod 555 "$T/ro_dir"
(cd "$T/ro_dir" && "$PIC" harnesses test pic) > "$T/tpic.out" 2> "$T/tpic.err" ||
    fail "built-in pic harnesses test in read-only dir failed: $(cat "$T/tpic.err")"
grep -q '^pic: pic .* (ACP v1)$' "$T/tpic.out" || fail "unexpected pic test summary: $(cat "$T/tpic.out")"
[ ! -e "$T/ro_dir/.pic" ] || fail "pic harnesses test pic created .pic/ in read-only dir"
chmod 700 "$T/ro_dir"
"$PIC" acp --help > "$T/acp_help.out" 2> "$T/acp_help.err" || fail "pic acp --help failed"
grep -q 'usage: pic' "$T/acp_help.out" || fail "pic acp --help missing usage"
"$PIC" acp --bogus > /dev/null 2> "$T/acp_bogus.err" && fail "pic acp --bogus succeeded"
grep -q 'unknown option --bogus' "$T/acp_bogus.err" || fail "pic acp --bogus wrong error: $(cat "$T/acp_bogus.err")"
printf '{"id":"r1","type":"test_harness","name":"pic"}\n' | \
    "$PIC" --db "$T/cli.sqlite" --workspace "$T/ws" --mode rpc > "$T/rpc.out" 2> "$T/rpc.err" ||
    fail "rpc test_harness pic failed: $(cat "$T/rpc.err")"
grep -q '"id":"r1".*"success":true.*"ok":true,"agentName":"pic"' "$T/rpc.out" ||
    fail "rpc test_harness pic unexpected: $(cat "$T/rpc.out")"
printf 'PASS: built-in pic harness resolves cleanly (including read-only dir without creating .pic/) and CLI flags validate\n'

# 2. Full stdio streaming, _meta.systemPrompt, multi-turn context, _meta.pic.forkFrom,
#    session/list + close + load, and JSON-RPC error codes against real Anthropic SSE fake_server.
cat > "$T/sse_tool.txt" <<'SSE'
event: message_start
data: {"type":"message_start","message":{"id":"msg_1","type":"message","role":"assistant","content":[],"model":"claude-sonnet-4-6","stop_reason":null,"usage":{"input_tokens":120,"output_tokens":5}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Planning the write..."}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: content_block_start
data: {"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"toolu_acp_1","name":"write","input":{}}}

event: content_block_delta
data: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"path\":\"note.txt\",\"content\":\"hello from pic acp\"}"}}

event: content_block_stop
data: {"type":"content_block_stop","index":1}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":35}}

event: message_stop
data: {"type":"message_stop"}

SSE

cat > "$T/sse_text1.txt" <<'SSE'
event: message_start
data: {"type":"message_start","message":{"id":"msg_2","type":"message","role":"assistant","content":[],"model":"claude-sonnet-4-6","stop_reason":null,"usage":{"input_tokens":150,"output_tokens":4}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Wrote "}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"note.txt!"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":18}}

event: message_stop
data: {"type":"message_stop"}

SSE

cat > "$T/sse_reply.txt" <<'SSE'
event: message_start
data: {"type":"message_start","message":{"id":"msg_3","type":"message","role":"assistant","content":[],"model":"claude-sonnet-4-6","stop_reason":null,"usage":{"input_tokens":200,"output_tokens":6}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Turn acknowledged."}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":12}}

event: message_stop
data: {"type":"message_stop"}

SSE

"$SERVER" "$T/fs.port" "$T/reqlog" 60 \
    "sse:$T/sse_tool.txt" "sse:$T/sse_text1.txt" "sse:$T/sse_reply.txt" &
fpid=$!
i=0
while [ ! -s "$T/fs.port" ]; do
    i=$((i + 1)); [ "$i" -lt 400 ] || fail "fake_server did not start"; sleep 0.05
done
fport=$(cat "$T/fs.port")

ANTHROPIC_API_KEY=test-acp-key "$PY" - "$PIC" "$T/ws" "$T/stream.sqlite" "http://127.0.0.1:$fport/v1/messages" "$T/reqlog" <<'PY' || fail "stdio streaming/fork/systemPrompt suite failed"
import json, os, subprocess, sys

pic_bin, ws, db_path, prov_url, reqlog = sys.argv[1:6]
proc = subprocess.Popen(
    [pic_bin, "acp", "-C", ws, "--db", db_path, "--model", "anthropic/claude-sonnet-4-6", "--provider-url", prov_url],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
assert proc.stdin and proc.stdout

def send(obj):
    if isinstance(obj, str):
        proc.stdin.write(obj + "\n")
    else:
        proc.stdin.write(json.dumps(obj, separators=(",", ":")) + "\n")
    proc.stdin.flush()

def recv():
    line = proc.stdout.readline()
    assert line, f"unexpected EOF; stderr={proc.stderr.read() if proc.stderr else ''}"
    return json.loads(line)

def call(req_id, method, params=None):
    msg = {"jsonrpc": "2.0", "id": req_id, "method": method}
    if params is not None:
        msg["params"] = params
    send(msg)
    updates = []
    while True:
        m = recv()
        if "id" in m and "method" not in m and m["id"] == req_id:
            return m, updates
        updates.append(m)

# JSON-RPC error checks: parse error, invalid request, raw NUL byte, session before initialize, unknown method.
send("{not-json")
r = recv()
assert r["error"]["code"] == -32700, f"expected -32700: {r}"
send('{"jsonrpc":"2.0","id":99,"method":"ping"}\x00extra')
r = recv()
assert r["error"]["code"] == -32700, f"expected -32700 for raw NUL: {r}"
send("[1,2,3]")
r = recv()
assert r["error"]["code"] == -32600, f"expected -32600: {r}"
r, _ = call(98, "session/new", {"cwd": ws, "mcpServers": []})
assert r["error"]["code"] == -32002, f"expected -32002 before initialize: {r}"
r, _ = call(100, "no/suchMethod", {})
assert r["error"]["code"] == -32601, f"expected -32601: {r}"

# Initialize capabilities check.
r, _ = call(1, "initialize", {"protocolVersion": 1, "clientInfo": {"name": "test", "version": "1"}})
res = r["result"]
assert res["protocolVersion"] == 1, res
assert res["agentInfo"]["name"] == "pic", res
caps = res["agentCapabilities"]
assert caps["loadSession"] is True, caps
assert isinstance(caps.get("sessionCapabilities", {}).get("systemPrompt"), dict), caps
assert caps["_meta"]["pic"]["systemPrompt"] is True, caps
assert caps["_meta"]["pic"]["forkFrom"] is True, caps

# Spec systemPrompt validation: bad mode, empty content, non-text block, empty text, embedded NULs -> -32602.
for idx, bad_sp in enumerate([
    {"mode": "bogus", "content": [{"type": "text", "text": "hi"}]},
    {"mode": "append\x00", "content": [{"type": "text", "text": "hi"}]},
    {"mode": "append", "content": []},
    {"mode": "append", "content": [{"type": "image", "data": "abc"}]},
    {"mode": "append", "content": [{"type": "text\x00", "text": "hi"}]},
    {"mode": "append", "content": [{"type": "text", "text": ""}]},
    {"mode": "append", "content": [{"type": "text", "text": "hello\x00world"}]},
    "plain-string-not-object",
], start=110):
    r, _ = call(idx, "session/new", {"cwd": ws, "mcpServers": [], "systemPrompt": bad_sp})
    assert r["error"]["code"] == -32602, f"invalid spec systemPrompt {bad_sp!r} accepted: {r}"

# String params "{}" must NOT be unquoted into an object; negative forkAt and explicit --db override rejected.
r, _ = call(101, "session/new", "{}")
assert r["error"]["code"] == -32602, f"string params accepted on session/new: {r}"
r, _ = call(102, "session/list", "{}")
assert r["error"]["code"] == -32602, f"string params accepted on session/list: {r}"
r, _ = call(103, "session/new", {"cwd": ws, "mcpServers": [], "_meta": {"pic": {"forkAt": -5}}})
assert r["error"]["code"] == -32602, f"negative forkAt accepted: {r}"
r, _ = call(104, "session/new", {"cwd": ws, "mcpServers": [], "_meta": {"pic": {"db": os.path.join(ws, "other.sqlite")}}})
assert r["error"]["code"] == -32602, f"_meta.pic.db overrode explicit --db: {r}"

# Fresh session with _meta.systemPrompt containing a real local file path: must be literal text, NEVER read file!
secret_file = os.path.join(os.path.dirname(ws), "secret_sysprompt.txt")
with open(secret_file, "w") as sf:
    sf.write("TOP_SECRET_FILE_LEAK_TOKEN_999")
r, _ = call(2, "session/new", {
    "cwd": ws,
    "mcpServers": [],
    "_meta": {"systemPrompt": {"append": secret_file}},
})
parent_sid = r["result"]["sessionId"]
assert parent_sid, r
modes = r["result"].get("modes", {})
assert modes.get("currentModeId") == "bypassPermissions", modes
avail_ids = {m["id"] for m in modes.get("availableModes", [])}
assert {"default", "ask-edits", "plan", "bypassPermissions"}.issubset(avail_ids), avail_ids
assert "acceptEdits" not in avail_ids, avail_ids
cfg_opts = {c["id"]: c for c in r["result"].get("configOptions", [])}
assert "model" in cfg_opts and "effort" in cfg_opts, cfg_opts
assert cfg_opts["model"]["currentValue"] == "anthropic/claude-sonnet-4-6", cfg_opts["model"]
assert cfg_opts["effort"]["currentValue"] == "off", cfg_opts["effort"]
effort_vals = [o["value"] for o in cfg_opts["effort"].get("options", [])]
assert effort_vals == ["off", "minimal", "low", "medium", "high", "xhigh", "max"], effort_vals
assert r["result"].get("models", {}).get("currentModelId") == "anthropic/claude-sonnet-4-6", r["result"]

# Standard ACP session/set_config_option (model, effort) and session/set_model + strict validation.
for bad_call in [
    ("session/set_config_option", {"sessionId": "no-such-sid", "configId": "effort", "value": "high"}),
    ("session/set_config_option", {"sessionId": parent_sid, "configId": "bogus", "value": "high"}),
    ("session/set_config_option", {"sessionId": parent_sid, "configId": "effort", "value": "turbo"}),
    ("session/set_config_option", {"sessionId": parent_sid, "configId": "effort", "value": "high\x00x"}),
    ("session/set_config_option", {"sessionId": parent_sid, "configId": "model", "value": "anthropic/claude\x00x"}),
    ("session/set_config_option", {"sessionId": parent_sid, "configId": "model", "value": "anthropic/claude\u0085x"}),
    ("session/set_model", {"sessionId": "no-such-sid", "modelId": "anthropic/claude-sonnet-4-6"}),
    ("session/set_model", {"sessionId": parent_sid, "modelId": "anthropic/claude\x00x"}),
    ("session/set_model", {"sessionId": parent_sid, "modelId": "anthropic/claude\u0085x"}),
]:
    rb, _ = call(200, bad_call[0], bad_call[1])
    assert rb["error"]["code"] == -32602, (bad_call, rb)

rcfg_max, _ = call(202, "session/set_config_option", {"sessionId": parent_sid, "configId": "effort", "value": "max"})
assert "error" not in rcfg_max, rcfg_max
assert {c["id"]: c["currentValue"] for c in rcfg_max["result"]["configOptions"]}["effort"] == "max", rcfg_max

rcfg, _ = call(203, "session/set_config_option", {"sessionId": parent_sid, "configId": "effort", "value": "high"})
assert "error" not in rcfg, rcfg
rcfg_map = {c["id"]: c for c in rcfg["result"]["configOptions"]}
assert rcfg_map["effort"]["currentValue"] == "high", rcfg_map

rcfg2, _ = call(204, "session/set_config_option", {"sessionId": parent_sid, "configId": "model", "value": "anthropic/claude-opus-4-6"})
assert "error" not in rcfg2, rcfg2
rcfg2_map = {c["id"]: c for c in rcfg2["result"]["configOptions"]}
assert rcfg2_map["model"]["currentValue"] == "anthropic/claude-opus-4-6", rcfg2_map
assert rcfg2_map["effort"]["currentValue"] == "high", rcfg2_map

rmdl, _ = call(205, "session/set_model", {"sessionId": parent_sid, "modelId": "anthropic/claude-sonnet-4-6"})
assert "result" in rmdl and "error" not in rmdl, rmdl
rcfg3, _ = call(206, "session/set_config_option", {"sessionId": parent_sid, "configId": "effort", "value": "off"})
assert {c["id"]: c["currentValue"] for c in rcfg3["result"]["configOptions"]} == {
    "model": "anthropic/claude-sonnet-4-6",
    "effort": "off",
}, rcfg3

# Standard ACP session/set_mode updates pic_permission and rejects unsupported or NUL-tainted modes.
for bad_mid in ("bogus", "acceptEdits", "plan\x00x"):
    r_bad_mode, _ = call(201, "session/set_mode", {"sessionId": parent_sid, "modeId": bad_mid})
    assert r_bad_mode["error"]["code"] == -32602, (bad_mid, r_bad_mode)
for mid in ("plan", "default", "ask-edits", "bypassPermissions"):
    rm, _ = call(202, "session/set_mode", {"sessionId": parent_sid, "modeId": mid})
    assert "result" in rm and "error" not in rm, rm

# Turn 1: thinking_delta + tool_call (write) + tool_call_update + text_delta + usage.
r, ups = call(3, "session/prompt", {
    "sessionId": parent_sid,
    "prompt": [{"type": "text", "text": "PARENT_TURN_1_TOKEN"}],
})
res = r["result"]
assert res["stopReason"] == "end_turn", r
assert res["usage"]["inputTokens"] >= 270, res["usage"]
assert res["usage"]["outputTokens"] >= 50, res["usage"]
kinds = [u["params"]["update"]["sessionUpdate"] for u in ups if u.get("method") == "session/update"]
assert "agent_thought_chunk" in kinds, kinds
assert "agent_message_chunk" in kinds, kinds
assert "tool_call" in kinds, kinds
assert "tool_call_update" in kinds, kinds
text = "".join(
    u["params"]["update"]["content"]["text"]
    for u in ups
    if u.get("method") == "session/update" and u["params"]["update"]["sessionUpdate"] == "agent_message_chunk"
)
assert text == "Wrote note.txt!", f"unexpected streamed text: {text!r}"
with open(os.path.join(ws, "note.txt"), "r") as f:
    assert f.read() == "hello from pic acp"
with open(os.path.join(reqlog, "1.req"), "r") as f:
    req1 = f.read()
assert secret_file in req1, "literal systemPrompt path did not reach model"
assert "TOP_SECRET_FILE_LEAK_TOKEN_999" not in req1, "SECURITY: _meta.systemPrompt read local file contents!"

# Turn 2 on same session: verify turn 2 sees turn 1's context.
r, _ = call(4, "session/prompt", {
    "sessionId": parent_sid,
    "prompt": [{"type": "text", "text": "PARENT_TURN_2_TOKEN"}],
})
assert r["result"]["stopReason"] == "end_turn", r
with open(os.path.join(reqlog, "3.req"), "r") as f:
    req3 = f.read()
assert "PARENT_TURN_1_TOKEN" in req3 and "Wrote note.txt!" in req3 and "PARENT_TURN_2_TOKEN" in req3, \
    "multi-turn context missing from turn 2"

# Forked session via _meta.pic.forkFrom: sees parent history without mutating parent branch.
r, _ = call(5, "session/new", {
    "cwd": ws,
    "mcpServers": [],
    "_meta": {"pic": {"forkFrom": parent_sid, "db": db_path}},
})
child_sid = r["result"]["sessionId"]
assert child_sid and child_sid != parent_sid, r

r, _ = call(6, "session/prompt", {
    "sessionId": child_sid,
    "prompt": [{"type": "text", "text": "CHILD_BRANCH_ONLY_TOKEN"}],
})
assert r["result"]["stopReason"] == "end_turn", r
with open(os.path.join(reqlog, "4.req"), "r") as f:
    req4 = f.read()
assert "PARENT_TURN_1_TOKEN" in req4 and "PARENT_TURN_2_TOKEN" in req4 and "CHILD_BRANCH_ONLY_TOKEN" in req4, \
    "forked child did not inherit parent history"

# Parent turn 3 must NOT contain child's prompt.
r, _ = call(7, "session/prompt", {
    "sessionId": parent_sid,
    "prompt": [{"type": "text", "text": "PARENT_TURN_3_TOKEN"}],
})
assert r["result"]["stopReason"] == "end_turn", r
with open(os.path.join(reqlog, "5.req"), "r") as f:
    req5 = f.read()
assert "PARENT_TURN_2_TOKEN" in req5 and "PARENT_TURN_3_TOKEN" in req5, "parent lost own history"
assert "CHILD_BRANCH_ONLY_TOKEN" not in req5, "forked child mutated parent branch!"

# session/list, session/close, session/load.
r, _ = call(8, "session/list", {"cwd": ws})
listed = {s["sessionId"] for s in r["result"]["sessions"]}
assert parent_sid in listed and child_sid in listed, listed
r, _ = call(9, "session/close", {"sessionId": child_sid})
assert "result" in r, r
r, _ = call(10, "session/prompt", {"sessionId": child_sid, "prompt": [{"type": "text", "text": "after close"}]})
assert r["error"]["code"] == -32602, f"closed session accepted prompt: {r}"
r, _ = call(11, "session/load", {"sessionId": child_sid, "cwd": ws})
assert r["result"]["sessionId"] == child_sid, r

# Spec top-level systemPrompt (append and override): strictly literal text, NEVER reads local files!
r, _ = call(12, "session/new", {
    "cwd": ws,
    "mcpServers": [],
    "systemPrompt": {
        "mode": "append",
        "content": [{"type": "text", "text": f"SPEC_APPEND_TOKEN {secret_file}"}],
    },
})
sp_append_sid = r["result"]["sessionId"]
assert sp_append_sid, r
r, _ = call(13, "session/prompt", {
    "sessionId": sp_append_sid,
    "prompt": [{"type": "text", "text": "spec append check"}],
})
assert r["result"]["stopReason"] == "end_turn", r
with open(os.path.join(reqlog, "6.req"), "r") as f:
    req6 = f.read()
assert "SPEC_APPEND_TOKEN" in req6 and secret_file in req6, "spec append systemPrompt did not reach model"
assert "TOP_SECRET_FILE_LEAK_TOKEN_999" not in req6, "SECURITY: spec systemPrompt read local file contents!"

r, _ = call(14, "session/new", {
    "cwd": ws,
    "mcpServers": [],
    "systemPrompt": {
        "mode": "override",
        "content": [{"type": "text", "text": f"SPEC_OVERRIDE_ONLY {secret_file}"}],
    },
})
sp_override_sid = r["result"]["sessionId"]
assert sp_override_sid, r
r, _ = call(15, "session/prompt", {
    "sessionId": sp_override_sid,
    "prompt": [{"type": "text", "text": "spec override check"}],
})
assert r["result"]["stopReason"] == "end_turn", r
with open(os.path.join(reqlog, "7.req"), "r") as f:
    req7 = f.read()
assert "SPEC_OVERRIDE_ONLY" in req7 and secret_file in req7, "spec override systemPrompt did not reach model"
assert "TOP_SECRET_FILE_LEAK_TOKEN_999" not in req7, "SECURITY: spec override systemPrompt read local file!"

proc.stdin.close()
assert proc.wait(timeout=10) == 0, f"pic acp exited non-zero: {proc.returncode}"
PY
stop_bg
printf 'PASS: stdio streaming (thought/text/tool/usage), literal _meta.systemPrompt, multi-turn, forkFrom, and session lifecycle work\n'

# 2b. Security & polish regressions without explicit --db:
#     _meta.pic.db traversal/userdb rejection, read-only session/list & load never create .pic/,
#     _meta.pic.maxRequests -> stopReason "max_turn_requests", and omitted costUsd when unreported.
cat > "$T/cap.script" <<'EOF'
tool write cap_file.txt one
text second-turn-blocked
EOF

"$PY" - "$PIC" "$T/ws_guard" "$T/home" "$T/cap.script" <<'PY' || fail "security/maxRequests regression failed"
import json, os, subprocess, sys

pic_bin, ws, home_dir, cap_script = sys.argv[1:5]
proc = subprocess.Popen(
    [pic_bin, "acp", "-C", ws, "--provider-script", cap_script],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
assert proc.stdin and proc.stdout

def call(req_id, method, params=None):
    msg = {"jsonrpc": "2.0", "id": req_id, "method": method}
    if params is not None:
        msg["params"] = params
    proc.stdin.write(json.dumps(msg, separators=(",", ":")) + "\n")
    proc.stdin.flush()
    while True:
        line = proc.stdout.readline()
        assert line, f"unexpected EOF; stderr={proc.stderr.read() if proc.stderr else ''}"
        m = json.loads(line)
        if "id" in m and "method" not in m and m["id"] == req_id:
            return m

assert "result" in call(1, "initialize", {"protocolVersion": 1})

# session/list and session/load on fresh workspace must NOT create .pic/.
r = call(2, "session/list", {"cwd": ws})
assert r["result"]["sessions"] == [], r
r = call(3, "session/load", {"sessionId": "deadbeef", "cwd": ws})
assert r["error"]["code"] == -32602, r
assert not os.path.exists(os.path.join(ws, ".pic")), "read-only session/list or load created .pic/!"

# _meta.pic.db path traversal, :memory:, and ~/.pic/./pic.sqlite must all be rejected!
for idx, bad_db in enumerate([
    "../escape.sqlite",
    ":memory:",
    "file:foo.db",
    os.path.join(home_dir, ".pic", ".", "pic.sqlite"),
], start=10):
    r = call(idx, "session/new", {"cwd": ws, "mcpServers": [], "_meta": {"pic": {"db": bad_db}}})
    assert r["error"]["code"] == -32602, f"bad _meta.pic.db {bad_db!r} accepted: {r}"

# Also check ~/.pic/./pic.sqlite when cwd == HOME.
r = call(20, "session/new", {"cwd": home_dir, "mcpServers": [], "_meta": {"pic": {"db": os.path.join(home_dir, ".pic", ".", "pic.sqlite")}}})
assert r["error"]["code"] == -32602, f"userdb accepted when cwd==HOME: {r}"

# _meta.pic.maxRequests = 1 stops after 1 provider turn with stopReason "max_turn_requests"
# and omits costUsd when provider reported no cost.
r = call(30, "session/new", {"cwd": ws, "mcpServers": [], "_meta": {"pic": {"maxRequests": 1}}})
sid = r["result"]["sessionId"]
r = call(31, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "hit cap"}]})
assert r["result"]["stopReason"] == "max_turn_requests", r
assert "costUsd" not in r["result"]["usage"], f"unexpected costUsd when no cost reported: {r['result']['usage']}"

proc.stdin.close()
assert proc.wait(timeout=10) == 0
PY
printf 'PASS: _meta.pic.db confinement/userdb guard, read-only session/list+load, max_turn_requests, and costUsd omission work\n'

# 3. Mid-task session/cancel -> immediate follow-up steer on the SAME live session.
cat > "$T/cancel.script" <<EOF
tool bash sh -c 'if [ ! -f "$T/cancel_fast" ]; then sleep 15; else echo fast_done; fi'
text steered_reply_ok
EOF

"$PY" - "$PIC" "$T/ws_cancel" "$T/cancel.sqlite" "$T/cancel.script" "$T/cancel_fast" <<'PY' || fail "mid-task cancel -> steer failed"
import json, subprocess, sys, time

pic_bin, ws, db_path, script, marker = sys.argv[1:6]
proc = subprocess.Popen(
    [pic_bin, "acp", "-C", ws, "--db", db_path, "--provider-script", script],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
assert proc.stdin and proc.stdout

def send(obj):
    proc.stdin.write(json.dumps(obj, separators=(",", ":")) + "\n")
    proc.stdin.flush()

def recv():
    line = proc.stdout.readline()
    assert line, f"unexpected EOF; stderr={proc.stderr.read() if proc.stderr else ''}"
    return json.loads(line)

send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": 1}})
assert recv()["id"] == 1
send({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": ws, "mcpServers": []}})
sid = recv()["result"]["sessionId"]

# Start slow bash tool turn and cancel once tool_call arrives.
t0 = time.monotonic()
send({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": sid, "prompt": [{"type": "text", "text": "run slow"}]}})
sent_cancel = False
resp = None
while True:
    m = recv()
    if m.get("method") == "session/update" and m["params"]["update"]["sessionUpdate"] == "tool_call" and not sent_cancel:
        send({"jsonrpc": "2.0", "method": "session/cancel", "params": {"sessionId": sid}})
        sent_cancel = True
    elif m.get("id") == 3 and "method" not in m:
        resp = m
        break
elapsed = time.monotonic() - t0
assert sent_cancel, "never saw tool_call before response"
assert resp["result"]["stopReason"] == "cancelled", f"expected cancelled: {resp}"
assert elapsed < 8.0, f"cancel took too long ({elapsed:.2f}s)"

# Immediately steer with a follow-up prompt on the SAME live session.
open(marker, "w").close()
send({"jsonrpc": "2.0", "id": 4, "method": "session/prompt", "params": {"sessionId": sid, "prompt": [{"type": "text", "text": "now run fast"}]}})
chunks = []
while True:
    m = recv()
    if m.get("method") == "session/update" and m["params"]["update"]["sessionUpdate"] == "agent_message_chunk":
        chunks.append(m["params"]["update"]["content"]["text"])
    elif m.get("id") == 4 and "method" not in m:
        assert m["result"]["stopReason"] == "end_turn", m
        break
assert "".join(chunks) == "steered_reply_ok", f"unexpected follow-up text: {chunks}"

proc.stdin.close()
assert proc.wait(timeout=10) == 0
PY
printf 'PASS: mid-task session/cancel stops running tool promptly and follow-up steer succeeds on same session\n'

# 4. Bidirectional session/request_permission (ask-all: reject_once denies write, allow_once writes).
cat > "$T/perm.script" <<'EOF'
tool write guarded.txt allowed-payload
text after-perm-turn
EOF

"$PY" - "$PIC" "$T/ws_perm" "$T/perm.sqlite" "$T/perm.script" <<'PY' || fail "bidirectional permission test failed"
import json, os, subprocess, sys

pic_bin, ws, db_path, script = sys.argv[1:5]
proc = subprocess.Popen(
    [pic_bin, "acp", "-C", ws, "--db", db_path, "--provider-script", script],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
assert proc.stdin and proc.stdout

def send(obj):
    proc.stdin.write(json.dumps(obj, separators=(",", ":")) + "\n")
    proc.stdin.flush()

def recv():
    line = proc.stdout.readline()
    assert line, f"unexpected EOF; stderr={proc.stderr.read() if proc.stderr else ''}"
    return json.loads(line)

send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": 1}})
assert recv()["id"] == 1
send({
    "jsonrpc": "2.0",
    "id": 2,
    "method": "session/new",
    "params": {"cwd": ws, "mcpServers": [], "_meta": {"pic": {"permissionMode": "ask-all"}}},
})
sid = recv()["result"]["sessionId"]

def run_with_perm(req_id, option_id):
    send({"jsonrpc": "2.0", "id": req_id, "method": "session/prompt", "params": {"sessionId": sid, "prompt": [{"type": "text", "text": "write it"}]}})
    saw_perm = False
    while True:
        m = recv()
        if m.get("method") == "session/request_permission":
            saw_perm = True
            opts = [o["optionId"] for o in m["params"]["options"]]
            assert "allow_once" in opts and "allow_always" in opts and "reject_once" in opts, opts
            assert "write" in m["params"]["toolCall"]["title"], m["params"]["toolCall"]
            send({"jsonrpc": "2.0", "id": m["id"], "result": {"outcome": {"outcome": "selected", "optionId": option_id}}})
        elif m.get("id") == req_id and "method" not in m:
            assert m["result"]["stopReason"] == "end_turn", m
            break
    assert saw_perm, "did not receive session/request_permission"

target = os.path.join(ws, "guarded.txt")
run_with_perm(3, "reject_once")
assert not os.path.exists(target), "reject_once still wrote guarded.txt!"

run_with_perm(4, "allow_once")
assert os.path.exists(target), "allow_once did not write guarded.txt!"
with open(target, "r") as f:
    assert f.read() == "allowed-payload"

proc.stdin.close()
assert proc.wait(timeout=10) == 0
PY
printf 'PASS: bidirectional session/request_permission (reject_once and allow_once) works over stdio\n'

# 5. End-to-end HTTP+SSE (and noos pic-inproc) via tools/pic-acp-sidecar.py with TLS IP-SAN + --ca pin.
if command -v openssl > /dev/null 2>&1 && [ -f "$SIDECAR" ]; then
    printf '[req]\ndistinguished_name=dn\nx509_extensions=v3\n[dn]\n[v3]\nbasicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid:always\n' > "$T/ca.cnf"
    openssl ecparam -name prime256v1 -genkey -noout -out "$T/ca.key" 2>/dev/null || fail "gen ca key"
    openssl req -new -x509 -sha256 -key "$T/ca.key" -days 2 -subj "/CN=pic-acp-serve-ca" \
        -config "$T/ca.cnf" -extensions v3 -out "$T/ca.pem" 2>/dev/null || fail "gen ca cert"
    openssl ecparam -name prime256v1 -genkey -noout -out "$T/srv.key" 2>/dev/null || fail "gen srv key"
    openssl req -new -sha256 -key "$T/srv.key" -subj "/CN=127.0.0.1" -out "$T/srv.csr" 2>/dev/null || fail "gen srv csr"
    printf 'basicConstraints=CA:FALSE\nsubjectAltName=IP:127.0.0.1\nauthorityKeyIdentifier=keyid\n' > "$T/ext.cnf"
    openssl x509 -req -sha256 -in "$T/srv.csr" -CA "$T/ca.pem" -CAkey "$T/ca.key" -CAcreateserial \
        -days 2 -extfile "$T/ext.cnf" -out "$T/srv.pem" 2>/dev/null || fail "sign srv cert"
    chmod 600 "$T/ca.key" "$T/srv.key"
    chmod 644 "$T/ca.pem" "$T/srv.pem"

    "$PY" "$SIDECAR" --host 127.0.0.1 --port-file "$T/sc.port" \
        --harness "pic=$(sq "$PIC") acp -C $(sq "$T/ws_http") --db $(sq "$T/http.sqlite") --provider-script $(sq "$T/perm.script")" \
        --cert "$T/srv.pem" --key "$T/srv.key" &
    spid=$!
    i=0
    while [ ! -s "$T/sc.port" ]; do
        i=$((i + 1)); [ "$i" -lt 400 ] || fail "sidecar did not start"; sleep 0.05
    done
    sport=$(cat "$T/sc.port")
    surl="https://127.0.0.1:$sport/v1/acp/pic"

    # Register remote "pic" harness and test via standard pic CLI.
    "$PIC" --db "$T/cli.sqlite" --workspace "$T/ws" harnesses add pic "$surl" --ca "$T/ca.pem" > /dev/null ||
        fail "add remote pic harness"
    "$PIC" --db "$T/cli.sqlite" --workspace "$T/ws" harnesses test pic > "$T/rpic.out" 2> "$T/rpic.err" ||
        fail "test remote pic harness: $(cat "$T/rpic.err")"
    grep -q '^pic: pic .* (ACP v1)$' "$T/rpic.out" || fail "remote pic summary: $(cat "$T/rpic.out")"

    # Live prompt + bidirectional permission round-trip over HTTPS+SSE through sidecar.
    "$PY" - "$surl" "$T/ca.pem" "$T/ws_http" <<'PY' || fail "HTTP+SSE prompt + permission round-trip failed"
import json, os, ssl, sys, urllib.request

url, cafile, ws = sys.argv[1:4]
ctx = ssl.create_default_context(cafile=cafile)

def post_json(obj, sid=None):
    hdrs = {"Content-Type": "application/json", "Accept": "application/json"}
    if sid:
        hdrs["Acp-Session-Id"] = sid
    req = urllib.request.Request(url, data=json.dumps(obj).encode(), headers=hdrs, method="POST")
    with urllib.request.urlopen(req, context=ctx, timeout=15) as r:
        body = r.read().decode("utf-8", "replace")
        return r.status, dict(r.headers), json.loads(body) if body.strip() else None

st, hdrs, r = post_json({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": 1}})
assert st == 200 and r["result"]["agentInfo"]["name"] == "pic", (st, r)
http_sid = hdrs.get("Acp-Session-Id") or hdrs.get("acp-session-id")
assert http_sid, hdrs

st, _, r = post_json({
    "jsonrpc": "2.0",
    "id": 2,
    "method": "session/new",
    "params": {"cwd": ws, "mcpServers": [], "_meta": {"pic": {"permissionMode": "ask-all"}}},
}, sid=http_sid)
assert st == 200, (st, r)
acp_sid = r["result"]["sessionId"]

# Stream session/prompt over SSE, answer session/request_permission via secondary POST.
hdrs_sse = {"Content-Type": "application/json", "Accept": "text/event-stream", "Acp-Session-Id": http_sid}
prompt_body = json.dumps({
    "jsonrpc": "2.0",
    "id": 3,
    "method": "session/prompt",
    "params": {"sessionId": acp_sid, "prompt": [{"type": "text", "text": "write over http"}]},
}).encode()
req = urllib.request.Request(url, data=prompt_body, headers=hdrs_sse, method="POST")
saw_perm = False
saw_text = []
final_res = None
with urllib.request.urlopen(req, context=ctx, timeout=20) as resp:
    for raw in resp:
        line = raw.decode("utf-8", "replace").strip()
        if not line.startswith("data: "):
            continue
        m = json.loads(line[6:])
        if m.get("method") == "session/request_permission":
            saw_perm = True
            pst, _, _ = post_json({
                "jsonrpc": "2.0",
                "id": m["id"],
                "result": {"outcome": {"outcome": "selected", "optionId": "allow_once"}},
            }, sid=http_sid)
            assert pst == 202, pst
        elif m.get("method") == "session/update" and m["params"]["update"]["sessionUpdate"] == "agent_message_chunk":
            saw_text.append(m["params"]["update"]["content"]["text"])
        elif m.get("id") == 3 and "method" not in m:
            final_res = m
            break

assert saw_perm, "no permission request over SSE"
assert final_res and final_res["result"]["stopReason"] == "end_turn", final_res
assert "".join(saw_text) == "after-perm-turn", saw_text
with open(os.path.join(ws, "guarded.txt"), "r") as f:
    assert f.read() == "allowed-payload"

del_req = urllib.request.Request(url, headers={"Acp-Session-Id": http_sid}, method="DELETE")
with urllib.request.urlopen(del_req, context=ctx, timeout=5) as dr:
    assert dr.status == 204
PY

    # noos proof with build/pic/inproc/pic when built:
    # 1. Without a saved "pic" row, testing "pic" fails cleanly directing to `pic harnesses add pic`.
    # 2. After saving the remote HTTPS+SSE "pic" row, `pic harnesses test pic` passes!
    INPROC=${PIC_INPROC:-}
    if [ -z "$INPROC" ] && [ -x "$ROOT/build/pic/inproc/pic" ]; then
        INPROC="$ROOT/build/pic/inproc/pic"
    fi
    if [ -n "$INPROC" ] && [ -x "$INPROC" ]; then
        mkdir -p "$T/inproc-home"
        HOME="$T/inproc-home" "$INPROC" --db "$T/ij" --workspace "$T/ws" harnesses test pic > /dev/null 2> "$T/np1.err" &&
            fail "inproc built-in pic succeeded without saved remote row"
        grep -q 'pic harnesses add pic' "$T/np1.err" || fail "inproc built-in pic error: $(cat "$T/np1.err")"
        HOME="$T/inproc-home" "$INPROC" --db "$T/ij" --workspace "$T/ws" harnesses add pic "$surl" --ca "$T/ca.pem" > /dev/null ||
            fail "inproc add remote pic"
        HOME="$T/inproc-home" "$INPROC" --db "$T/ij" --workspace "$T/ws" harnesses test pic > "$T/np2.out" 2> "$T/np2.err" ||
            fail "inproc test remote pic failed: $(cat "$T/np2.err")"
        grep -q '^pic: pic .* (ACP v1)$' "$T/np2.out" || fail "inproc remote pic summary: $(cat "$T/np2.out")"
        printf 'PASS: noos pic-inproc refuses local pic acp cleanly and passes remote HTTP+SSE pic acp\n'
    fi

    stop_bg
    printf 'PASS: remote HTTP+SSE pic acp over TLS IP-SAN + --ca + bidirectional permission works end-to-end\n'
fi

# 6. Multi-model advertisement in pic acp: active endpoint's sibling models and concrete scoped
#    models appear first so a large alphabetically earlier endpoint cannot starve them.
"$PY" -c 'import json; print(json.dumps({"data":[{"id":f"m-{i}"} for i in range(30)]}))' > "$T/big_models.json"
cat > "$T/ep_models.json" <<'JSON'
{"data":[{"id":"claude-haiku-4-5"},{"id":"claude-sonnet-4-6"}]}
JSON
"$SERVER" "$T/ep.port" "$T/reqlog" 60 "status:200:$T/big_models.json" "status:200:$T/ep_models.json" &
fpid=$!
i=0
while [ ! -s "$T/ep.port" ]; do
    i=$((i + 1)); [ "$i" -lt 400 ] || fail "ep fake_server did not start"; sleep 0.05
done
ep_port=$(cat "$T/ep.port")
"$PIC" endpoints add aaa-big "http://127.0.0.1:$ep_port/v1" > /dev/null 2> "$T/ep.err" ||
    fail "endpoints add aaa-big failed: $(cat "$T/ep.err")"
"$PIC" endpoints add valet "http://127.0.0.1:$ep_port/v1" > /dev/null 2> "$T/ep.err" ||
    fail "endpoints add valet failed: $(cat "$T/ep.err")"
"$PIC" scoped-models --set 'valet/claude-haiku-4-5' 'anthropic/claude-opus-4-6' 'openai/*' > /dev/null
"$PY" - "$PIC" "$T/ws" "$T/models_acp.sqlite" <<'PY' || fail "pic acp multi-model advertisement failed"
import json, subprocess, sys

pic_bin, ws, db_path = sys.argv[1:4]
p = subprocess.Popen(
    [pic_bin, "acp", "-C", ws, "--db", db_path, "--model", "valet/claude-haiku-4-5"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
)
def call(req_id, method, params=None):
    p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}) + "\n")
    p.stdin.flush()
    while True:
        line = p.stdout.readline()
        assert line, f"EOF: {p.stderr.read()}"
        m = json.loads(line)
        if m.get("id") == req_id and "method" not in m:
            return m

r0 = call(1, "initialize", {"protocolVersion": 1, "clientInfo": {"name": "test", "version": "1"}})
assert "result" in r0, r0
r1 = call(2, "session/new", {"cwd": ws, "mcpServers": []})
res = r1["result"]
cfg = {c["id"]: c for c in res.get("configOptions", [])}
opts = [o["value"] for o in cfg["model"]["options"]]
avail = [m["modelId"] for m in res.get("models", {}).get("availableModels", [])]
assert opts == avail, (opts, avail)
assert opts[0] == "valet/claude-haiku-4-5", opts
assert "valet/claude-sonnet-4-6" in opts, opts
assert "anthropic/claude-opus-4-6" in opts, opts
assert "openai/*" not in opts, opts
assert len(opts) == len(set(opts)), f"duplicate models: {opts}"
p.stdin.close()
p.wait(timeout=10)
PY
stop_bg
printf 'PASS: pic acp advertises active, endpoint, and concrete scoped models cleanly\n'
