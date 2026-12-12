#!/bin/sh
# End-to-end tests for Slice 3: Universal ACP subagents, parent-as-human-operator control plane,
# terse non-human prompt, subharness->parent inbox steering, live permission mediation (parent LLM
# and human first-writer-wins), mid-task cancel vs terminate, hooks, >50 KB pagination, RPC/CLI,
# interactive /agents TUI panel, and noos (pic-inproc) remote HTTP+SSE sidecar proof.
set -eu
PIC=${PIC:?set PIC to the pic binary}
ACP=${ACP:?set ACP to the fake_acp binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
DRIVE=${DRIVE:-}
SQLITE3=${SQLITE3:-sqlite3}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SIDECAR="$ROOT/tools/pic-acp-sidecar.py"
STREAMS="$ROOT/test/pic/streams"
FAULTS=yes
[ "${1:-}" = --no-faults ] && FAULTS=no
PY=${PIC_PYTHON:-}
[ -n "$PY" ] && [ -x "$PY" ] || PY=$(python3 -c 'import sys; print(sys.executable)' 2>/dev/null </dev/null || :)
[ -n "$PY" ] || [ ! -x /opt/homebrew/bin/python3 ] || PY=/opt/homebrew/bin/python3
[ -n "$PY" ] || [ ! -x /usr/bin/python3 ] || PY=/usr/bin/python3

T=$(mktemp -d "${TMPDIR:-/tmp}/pic-subagents.XXXXXX")
T=$(cd "$T" && pwd -P)
spid_srv=
spid_sc1=
spid_sc2=
stop_bg() {
    [ -n "$spid_srv" ] && kill "$spid_srv" 2>/dev/null && wait "$spid_srv" 2>/dev/null || :; spid_srv=
    [ -n "$spid_sc1" ] && kill "$spid_sc1" 2>/dev/null && wait "$spid_sc1" 2>/dev/null || :; spid_sc1=
    [ -n "$spid_sc2" ] && kill "$spid_sc2" 2>/dev/null && wait "$spid_sc2" 2>/dev/null || :; spid_sc2=
}
cleanup() { stop_bg; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

unset PIC_TEST_PASSPHRASE SSL_CERT_FILE PIC_SUBAGENT_DEPTH
mkdir -p "$T/home" "$T/ws" "$T/ws/.pic"
export HOME="$T/home" PIC_MODEL_CATALOG=offline PIC_PI_EXPORT=0 PIC_NO_KEY_CHECKS=1 ANTHROPIC_API_KEY=sub-test-key
DB="$T/ws/.pic/journal.sqlite"
WS="$T/ws"
pic() { "$PIC" --db "$DB" --workspace "$WS" "$@"; }

# Helper: start fake_server with given specs; sets SRV_URL and SRV_LOG.
start_server() {
    [ -n "$spid_srv" ] && kill "$spid_srv" 2>/dev/null && wait "$spid_srv" 2>/dev/null || :
    spid_srv=
    rm -rf "$T/srv_log" "$T/srv.port"
    mkdir -p "$T/srv_log"
    SRV_LOG="$T/srv_log"
    "$SERVER" "$T/srv.port" "$SRV_LOG" 90 "$@" &
    spid_srv=$!
    i=0
    while [ ! -s "$T/srv.port" ]; do
        i=$((i + 1))
        [ "$i" -lt 200 ] || fail "fake_server did not start"
        sleep 0.05
    done
    SRV_URL="http://127.0.0.1:$(cat "$T/srv.port")/v1/messages"
}

# =============================================================================================
# 1. Uniform built-in `pic` ACP subagent: fresh AND forked (with terse native _meta.systemPrompt)
# =============================================================================================
start_server "sse:$STREAMS/text.sse" "sse:$STREAMS/text.sse"
pic harnesses add pic -- "$PIC" acp --db "$DB" --model anthropic/test-model --provider-url "$SRV_URL" > /dev/null ||
    fail "register custom pic harness"

# Turn 1 on parent: plant secret token ALPHA-9988 in parent conversation history.
printf 'text Stored secret token ALPHA-9988.\n' > "$T/parent_seed.script"
pic submit seed1 'Remember secret token ALPHA-9988.' > /dev/null || fail "submit seed1"
pic run --script "$T/parent_seed.script" > /dev/null || fail "run seed1"
PARENT_SID=$("$SQLITE3" "$DB" "SELECT id FROM pic_session LIMIT 1")
[ -n "$PARENT_SID" ] || fail "missing parent session id"
PARENT_HEAD_BEFORE=$("$SQLITE3" "$DB" "SELECT head_seq FROM pic_session WHERE id='$PARENT_SID'")

# Turn 2 on parent: call agent(task="fresh task", context="fresh") then agent(task="fork task", context="fork").
cat > "$T/parent_pic_sub.script" <<'EOF'
tool raw agent {"task":"fresh task","context":"fresh","mode":"wait","title":"Fresh pic child"}
tool raw agent {"task":"fork task","context":"fork","mode":"wait","title":"Forked pic child"}
text Both pic subagents finished.
EOF
pic submit subpic1 'Run fresh and forked pic subagents' --session "$PARENT_SID" > /dev/null || fail "submit subpic1"
pic run --script "$T/parent_pic_sub.script" > "$T/subpic1.out" 2> "$T/subpic1.err" ||
    fail "run subpic1: $(cat "$T/subpic1.err")"
pic dump | grep -q 'Both pic subagents finished.' || fail "subpic1 dump: $(pic dump)"

# Request 1 (fresh child) must carry terse non-human system prompt AND NOT have ALPHA-9988.
[ -f "$SRV_LOG/1.req" ] && [ -f "$SRV_LOG/2.req" ] || fail "expected 2 child requests to fake_server"
grep -q 'not a human' "$SRV_LOG/1.req" || fail "fresh child missing terse prompt"
! grep -q 'ALPHA-9988' "$SRV_LOG/1.req" || fail "fresh child unexpectedly saw parent secret"
# Request 2 (forked child) MUST carry BOTH parent history (ALPHA-9988) AND terse prompt!
grep -q 'ALPHA-9988' "$SRV_LOG/2.req" || fail "forked child did not inherit parent history"
grep -q 'not a human' "$SRV_LOG/2.req" || fail "forked child missing terse prompt"
# Parent conversation must still only have its own entries (fork child has its own session).
FORK_COUNT=$("$SQLITE3" "$DB" "SELECT count(*) FROM pic_session WHERE forked_from='$PARENT_SID'")
[ "$FORK_COUNT" -ge 1 ] || fail "expected forked pic_session row"
printf 'PASS: uniform pic ACP subagent works in both fresh and forked modes with native terse prompt\n'

# =============================================================================================
# 2. External ACP harness (`fake_acp`): async steer + inspect (mirrored descendants) + mid-task
#    steer on SAME live session + subharness -> parent inbox steering!
# =============================================================================================
pic harnesses add ext -- "$ACP" > /dev/null || fail "add ext harness"
cat > "$T/rpc_ext.py" <<'PYEOF'
import json, select, subprocess, sys, time

pic, db, ws = sys.argv[1], sys.argv[2], sys.argv[3]
p = subprocess.Popen(
    [pic, "--db", db, "--workspace", ws, "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    text=True, bufsize=1
)

def send(obj):
    p.stdin.write(json.dumps(obj) + "\n")
    p.stdin.flush()

def recv_id(rid, timeout=15.0):
    deadline = time.time() + timeout
    seen = []
    while True:
        rem = deadline - time.time()
        if rem <= 0:
            p.kill()
            err = p.stderr.read()
            raise RuntimeError(f"timeout waiting for {rid}; seen={seen}; stderr={err}")
        rlist, _, _ = select.select([p.stdout], [], [], min(rem, 0.5))
        if not rlist:
            continue
        line = p.stdout.readline()
        if not line:
            raise RuntimeError(f"EOF waiting for {rid}; seen={seen}; stderr={p.stderr.read()}")
        seen.append(line.strip())
        msg = json.loads(line)
        if msg.get("id") == rid:
            return msg

# Verify get_subagents lists our 2 pic subagents immediately over RPC.
send({"id": "g1", "type": "get_subagents", "all": True})
r = recv_id("g1")
assert r["success"] and len(r["data"]["subagents"]) >= 2, r
sid0 = r["data"]["subagents"][0]["id"]
send({"id": "i1", "type": "inspect_subagent", "subagentId": sid0})
r = recv_id("i1")
assert r["success"] and r["data"]["subagent"]["id"] == sid0, r
# Verify JSON-RPC correlation id is NEVER conflated with subagentId.
send({"id": sid0, "type": "inspect_subagent"})
r = recv_id(sid0)
assert (not r["success"]) and "missing subagent id" in r.get("error", ""), r

p.stdin.close()
p.wait(timeout=10)
print("RPC_BASICS_OK")
PYEOF
"$PY" "$T/rpc_ext.py" "$PIC" "$DB" "$WS" | grep -q 'RPC_BASICS_OK' || fail "RPC get/inspect failed"

# Now run a live multi-turn parent script that:
# Turn 1: spawns ext with slow-steer in mode=steer
# Turn 2: inspects subagents (checking live running state + mirrored descendant desc-child-1)
# Turn 3: steers the running subagent mid-task to "stream" (wait=true) on the SAME live session
# Turn 4: verifies result arrived and ends!
cat > "$T/ext_flow.py" <<'PYEOF'
import json, os, sqlite3, subprocess, sys, time

pic, db, ws, script_dir = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]

# Turn 1: spawn async ext slow-steer via a small script run in pic --mode rpc? Better: use a
# fake_server that serves dynamic tool-call SSE turns? Even cleaner: pic --script reads one line
# per turn from a single script! Wait: we need the dynamically generated subagent ID for
# agent_steer/agent_inspect! We can inspect the latest subagent via agent_inspect() (no id) OR
# drive the parent via a tiny loopback HTTP provider script in Python that reads tool results and
# emits the next Anthropic SSE turn with the exact subagent ID!
import http.server, threading

class Handler(http.server.BaseHTTPRequestHandler):
    turn = 0
    sub_id = None
    seen_inbox_done = False
    seen_descendant = False
    seen_working = False
    seen_steered_reply = False
    seen_cancel_idle = False
    seen_after_cancel_steer = False
    seen_term_err = False
    seen_trunc_hint = False
    seen_page_marker = False
    seen_perm_allow = False
    seen_perm_deny = False
    seen_perm_inbox = False
    seen_perm_ask = False
    scenario = "steer_and_stop"
    lock = threading.Lock()

    def log_message(self, fmt, *args):
        pass

    def sse_tool(self, name, inp, tid):
        body = (
            'event: message_start\n'
            'data: {"type":"message_start","message":{"id":"m1","type":"message","role":"assistant","content":[],"model":"test","usage":{"input_tokens":10,"output_tokens":5}}}\n\n'
            'event: content_block_start\n'
            f'data: {{"type":"content_block_start","index":0,"content_block":{{"type":"tool_use","id":"{tid}","name":"{name}","input":{{}}}}}}\n\n'
            'event: content_block_delta\n'
            f'data: {{"type":"content_block_delta","index":0,"delta":{{"type":"input_json_delta","partial_json":{json.dumps(json.dumps(inp))}}}}}\n\n'
            'event: content_block_stop\n'
            'data: {"type":"content_block_stop","index":0}\n\n'
            'event: message_delta\n'
            'data: {"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":10}}\n\n'
            'event: message_stop\n'
            'data: {"type":"message_stop"}\n\n'
        )
        return body

    def sse_text(self, txt):
        body = (
            'event: message_start\n'
            'data: {"type":"message_start","message":{"id":"m2","type":"message","role":"assistant","content":[],"model":"test","usage":{"input_tokens":10,"output_tokens":5}}}\n\n'
            'event: content_block_start\n'
            'data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}\n\n'
            'event: content_block_delta\n'
            f'data: {{"type":"content_block_delta","index":0,"delta":{{"type":"text_delta","text":{json.dumps(txt)}}}}}\n\n'
            'event: content_block_stop\n'
            'data: {"type":"content_block_stop","index":0}\n\n'
            'event: message_delta\n'
            'data: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":10}}\n\n'
            'event: message_stop\n'
            'data: {"type":"message_stop"}\n\n'
        )
        return body

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n).decode("utf-8", "replace")
        req = json.loads(raw)
        msgs = req.get("messages", [])
        all_txt = json.dumps(msgs)
        with Handler.lock:
            Handler.turn += 1
            t = Handler.turn
            sc = Handler.scenario

        import re
        ids = re.findall(r'\b(?:ext|pic|pic-fork)/[a-z0-9][a-z0-9._-]*\b', all_txt)
        if ids:
            Handler.sub_id = ids[-1]

        out = None
        if sc == "steer_and_stop":
            if t == 1:
                out = self.sse_tool("agent", {"harness": "ext", "task": "slow-steer", "mode": "steer", "title": "Async worker"}, "tu1")
            elif t == 2:
                time.sleep(0.25)
                out = self.sse_tool("agent_inspect", {"id": Handler.sub_id}, "tu2")
            elif t == 3:
                if "desc-child-1" in all_txt:
                    Handler.seen_descendant = True
                if "WORKING_SLOW" in all_txt:
                    Handler.seen_working = True
                # Steer mid-task on same live session!
                out = self.sse_tool("agent_steer", {"id": Handler.sub_id, "message": "stream", "interrupt": True, "wait": True}, "tu3")
            elif t == 4:
                if "Hello from fake-acp!" in all_txt:
                    Handler.seen_steered_reply = True
                # Start another slow turn on the same subagent, then cancel (not terminate!)
                out = self.sse_tool("agent_steer", {"id": Handler.sub_id, "message": "slow-steer", "interrupt": False, "wait": False}, "tu4")
            elif t == 5:
                time.sleep(0.2)
                out = self.sse_tool("agent_stop", {"id": Handler.sub_id, "action": "cancel"}, "tu5")
            elif t == 6:
                if "state=idle" in all_txt:
                    Handler.seen_cancel_idle = True
                # Verify cancelled session is STILL steerable!
                out = self.sse_tool("agent_steer", {"id": Handler.sub_id, "message": "after-cancel", "interrupt": False, "wait": True}, "tu6")
            elif t == 7:
                if "Echo: after-cancel" in all_txt:
                    Handler.seen_after_cancel_steer = True
                # Now terminate permanently!
                out = self.sse_tool("agent_stop", {"id": Handler.sub_id, "action": "terminate"}, "tu7")
            elif t == 8:
                # Steering after terminate MUST fail cleanly!
                out = self.sse_tool("agent_steer", {"id": Handler.sub_id, "message": "dead", "wait": False}, "tu8")
            elif t == 9:
                if "cannot be steered" in all_txt or "has terminated" in all_txt:
                    Handler.seen_term_err = True
                # Check inbox steering message arrived from turn 3 completion!
                if "[subharness " in all_txt and "DONE]" in all_txt:
                    Handler.seen_inbox_done = True
                # Test >50 KB truncation + agent_inspect pagination!
                out = self.sse_tool("agent", {"harness": "ext", "task": "big-output", "mode": "wait", "title": "Big output"}, "tu9")
            elif t == 10:
                if "Output truncated at 50 KB" in all_txt:
                    Handler.seen_trunc_hint = True
                big_id = ids[-1]
                out = self.sse_tool("agent_inspect", {"id": big_id, "offset": 51200, "limit": 16384}, "tu10")
            else:
                if "MARKER_END_60KB" in all_txt:
                    Handler.seen_page_marker = True
                if "[subharness " in all_txt and "DONE]" in all_txt:
                    Handler.seen_inbox_done = True
                out = self.sse_text("STEER_STOP_BIG_DONE")

        elif sc == "perm_allow_deny":
            def sub_by_title(title):
                con = sqlite3.connect(db)
                row = con.execute("SELECT id, state, output_text, pending_ask_id FROM pic_subagent WHERE title=? ORDER BY created_ms DESC LIMIT 1", (title,)).fetchone()
                con.close()
                return row

            if t == 1:
                out = self.sse_tool("agent", {"harness": "ext", "task": "ask-perm-slow", "permissionMode": "ask-parent", "mode": "steer", "title": "Perm allow"}, "tp1")
            elif t == 2:
                allow_id = None
                for _ in range(40):
                    row = sub_by_title("Perm allow")
                    if row and row[1] == "requires_action":
                        allow_id = row[0]
                        break
                    time.sleep(0.05)
                assert allow_id, "Perm allow did not reach requires_action"
                out = self.sse_tool("agent_permission", {"id": allow_id, "decision": "allow"}, "tp2")
            elif t == 3:
                if "NEEDS_PERMISSION" in all_txt:
                    Handler.seen_perm_inbox = True
                for _ in range(40):
                    row = sub_by_title("Perm allow")
                    if row and row[1] == "done":
                        if "PERM_RESULT:selected:allow-once" in (row[2] or ""):
                            Handler.seen_perm_allow = True
                        break
                    time.sleep(0.05)
                out = self.sse_tool("agent", {"harness": "ext", "task": "ask-perm-slow", "permissionMode": "ask-parent", "mode": "steer", "title": "Perm deny"}, "tp3")
            elif t == 4:
                deny_id = None
                for _ in range(40):
                    row = sub_by_title("Perm deny")
                    if row and row[1] == "requires_action":
                        deny_id = row[0]
                        break
                    time.sleep(0.05)
                assert deny_id, "Perm deny did not reach requires_action"
                out = self.sse_tool("agent_permission", {"id": deny_id, "decision": "deny"}, "tp4")
            elif t == 5:
                for _ in range(40):
                    row = sub_by_title("Perm deny")
                    if row and row[1] == "done":
                        if "PERM_RESULT:selected:reject-once" in (row[2] or ""):
                            Handler.seen_perm_deny = True
                        break
                    time.sleep(0.05)
                out = self.sse_tool("agent", {"harness": "ext", "task": "ask-perm-slow", "permissionMode": "ask-user", "mode": "steer", "title": "Perm human ask"}, "tp5")
            elif t == 6:
                ask_id = None
                for _ in range(40):
                    row = sub_by_title("Perm human ask")
                    if row and row[1] == "requires_action" and row[3]:
                        ask_id = row[3]
                        break
                    time.sleep(0.05)
                assert ask_id, "expected pending_ask_id for ask-user permission"
                rpc_in = json.dumps({"id": "ans1", "type": "answer_ask", "ask": ask_id, "value": "Allow for this conversation", "by": "terminal"}) + "\n"
                rr = subprocess.run([pic, "--db", db, "--workspace", ws, "--mode", "rpc"], input=rpc_in, capture_output=True, text=True, timeout=10)
                assert '"result":"answered"' in rr.stdout, rr.stdout + rr.stderr
                for _ in range(50):
                    row = sub_by_title("Perm human ask")
                    if row and row[1] == "done":
                        if "PERM_RESULT:selected:allow-always" in (row[2] or ""):
                            Handler.seen_perm_ask = True
                        break
                    time.sleep(0.05)
                out = self.sse_text("PERM_ALL_DONE")
            else:
                out = self.sse_text("PERM_ALL_DONE")

        data = out.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
port = srv.server_address[1]
th = threading.Thread(target=srv.serve_forever, daemon=True)
th.start()
url = f"http://127.0.0.1:{port}/v1/messages"

# Scenario A: steer, inspect, descendants, cancel vs terminate, inbox steering, >50KB pagination
Handler.scenario = "steer_and_stop"
Handler.turn = 0
subprocess.run([pic, "--db", db, "--workspace", ws, "submit", "ext-steer-1", "run steer test"], check=True, capture_output=True, text=True, timeout=15)
r1 = subprocess.run([pic, "--db", db, "--workspace", ws, "run", "--provider", "anthropic", "--model", "anthropic/test-model", "--api-url", url], capture_output=True, text=True, timeout=45)
assert r1.returncode == 0, f"steer_and_stop failed rc={r1.returncode} stderr={r1.stderr} stdout={r1.stdout}"
assert Handler.seen_descendant, "did not observe mirrored descendant desc-child-1"
assert Handler.seen_working, "did not observe live streamed output WORKING_SLOW"
assert Handler.seen_steered_reply, "mid-task agent_steer did not produce Hello from fake-acp!"
assert Handler.seen_cancel_idle, "agent_stop(cancel) did not transition to idle"
assert Handler.seen_after_cancel_steer, "cancelled subagent was not steerable"
assert Handler.seen_term_err, "terminated subagent unexpectedly allowed steering"
assert Handler.seen_inbox_done, "subagent completion did not steer parent via inbox"
assert Handler.seen_trunc_hint, "output >50 KB was not truncated inline with hint"
assert Handler.seen_page_marker, "agent_inspect pagination did not return MARKER_END_60KB"
print("PASS_STEER_STOP_BIG")

# Scenario B: parent-as-human-operator permissions (allow, deny, human answer_ask first-writer-wins)
Handler.scenario = "perm_allow_deny"
Handler.turn = 0
subprocess.run([pic, "--db", db, "--workspace", ws, "submit", "ext-perm-1", "run perm test"], check=True, capture_output=True, text=True, timeout=15)
r2 = subprocess.run([pic, "--db", db, "--workspace", ws, "run", "--provider", "anthropic", "--model", "anthropic/test-model", "--api-url", url], capture_output=True, text=True, timeout=45)
assert r2.returncode == 0, f"perm_allow_deny failed rc={r2.returncode} stderr={r2.stderr} stdout={r2.stdout}"
assert Handler.seen_perm_inbox, "ask-parent did not deliver NEEDS_PERMISSION via inbox"
assert Handler.seen_perm_allow, "agent_permission(allow) did not unblock subharness"
assert Handler.seen_perm_deny, "agent_permission(deny) did not deny subharness cleanly"
assert Handler.seen_perm_ask, "human answer_ask RPC did not unblock ask-user permission first-writer-wins"
print("PASS_PERM_ALL")

srv.shutdown()
PYEOF
"$PY" "$T/ext_flow.py" "$PIC" "$DB" "$WS" "$T" > "$T/ext_flow.out" 2> "$T/ext_flow.err" ||
    fail "ext_flow failed: $(cat "$T/ext_flow.out") $(cat "$T/ext_flow.err")"
grep -q 'PASS_STEER_STOP_BIG' "$T/ext_flow.out" || fail "missing PASS_STEER_STOP_BIG"
grep -q 'PASS_PERM_ALL' "$T/ext_flow.out" || fail "missing PASS_PERM_ALL"
printf 'PASS: external ACP subagent async steer, inspect+descendants, cancel/terminate, inbox steering, >50KB pagination, and permissions work\n'

# =============================================================================================
# 3. Hooks: SubagentStart blocking (exit 2) and SubagentStop firing
# =============================================================================================
pic trust yes > /dev/null || fail "trust workspace"
cat > "$WS/.pic/hooks.json" <<EOF
{
  "hooks": {
    "SubagentStart": [
      {"matcher": "blocked_har", "hooks": [{"type": "command", "command": "echo 'blocked by policy' >&2; exit 2"}]}
    ],
    "SubagentStop": [
      {"matcher": "ext", "hooks": [{"type": "command", "command": "cat >> '$T/stop_hook.log'; echo '' >> '$T/stop_hook.log'"}]}
    ]
  }
}
EOF
pic harnesses add blocked_har -- "$ACP" > /dev/null || fail "add blocked_har"
cat > "$T/hook_test.script" <<'EOF'
tool raw agent {"harness":"blocked_har","task":"stream","mode":"wait"}
tool raw agent {"harness":"ext","task":"stream","mode":"wait"}
text Hooks tested.
EOF
pic submit hk1 'test hooks' > /dev/null || fail "submit hk1"
pic run --script "$T/hook_test.script" > "$T/hk1.out" 2> "$T/hk1.err" || fail "run hk1: $(cat "$T/hk1.err")"
pic dump | grep -q 'blocked by policy' || fail "SubagentStart did not block blocked_har"
[ -s "$T/stop_hook.log" ] && grep -q '"harness":"ext"' "$T/stop_hook.log" || fail "SubagentStop did not fire: $(cat "$T/stop_hook.log" 2>/dev/null || :)"
rm -f "$WS/.pic/hooks.json"
printf 'PASS: SubagentStart blocking hook and SubagentStop hook work\n'

# =============================================================================================
# 4. CLI (`pic agents`) and Interactive TUI `/agents` panel
# =============================================================================================
pic agents list > "$T/cli_list.out" 2> "$T/cli_list.err" || fail "pic agents list: $(cat "$T/cli_list.err")"
grep -q '^NAME ' "$T/cli_list.out" || fail "pic agents list missing header: $(cat "$T/cli_list.out")"
grep -q 'ext/' "$T/cli_list.out" || fail "pic agents list missing slug id: $(cat "$T/cli_list.out")"
grep -q 'subagent (fork)' "$T/cli_list.out" || fail "pic agents list missing subagent (fork): $(cat "$T/cli_list.out")"
grep -q 'subharness' "$T/cli_list.out" || fail "pic agents list missing subharness: $(cat "$T/cli_list.out")"
grep -q 'desc-child-1' "$T/cli_list.out" || fail "pic agents list missing mirrored descendant: $(cat "$T/cli_list.out")"
pic agents --json > "$T/cli_list.json" || fail "pic agents --json"
grep -q '"subagents":\[' "$T/cli_list.json" || fail "pic agents --json bad: $(cat "$T/cli_list.json")"
ONE_ID=$("$SQLITE3" "$DB" "SELECT id FROM pic_subagent LIMIT 1")
pic agents inspect "$ONE_ID" > "$T/cli_insp.json" || fail "pic agents inspect"
grep -q "\"id\":\"$ONE_ID\"" "$T/cli_insp.json" || fail "pic agents inspect mismatch"
pic agents stop "$ONE_ID" > "$T/cli_stop.out" || fail "pic agents stop"
grep -q 'terminated' "$T/cli_stop.out" || fail "pic agents stop out: $(cat "$T/cli_stop.out")"
# Verify pic agents list strips ANSI CSI/OSC and bidi controls from stored title/descendants.
"$PY" - "$DB" "$ONE_ID" <<'PYEOF'
import sqlite3, sys
c = sqlite3.connect(sys.argv[1])
c.execute("UPDATE pic_subagent SET title = ? WHERE id = ?", ("\x1b[31mSAFE_T\x1b[0m\x1b]0;bad\x07\u202eEND", sys.argv[2]))
c.commit()
c.close()
PYEOF
pic agents list > "$T/cli_esc.out" || fail "pic agents list esc"
"$PY" - "$T/cli_esc.out" <<'PYEOF' || fail "pic agents list leaked escape sequences"
import sys
raw = open(sys.argv[1], "rb").read()
assert b"SAFE_TEND" in raw, raw
assert b"\x1b" not in raw and b"\xe2\x80\xae" not in raw and b"bad" not in raw, raw
PYEOF
printf 'PASS: CLI pic agents list/--json/inspect/stop and escape sanitization work\n'

if [ -n "$DRIVE" ] && [ -x "$DRIVE" ]; then
    if ! "$DRIVE" "$T/tui_agents.tx" 110 60 "$PIC" --tui-mode fullscreen --db "$DB" --workspace "$WS" <<'EOF'
expect pic
send /agents\r
expect Subagents
expect child-1
send \r
expect Hello from fake-acp!
expect portal
send \e
send /quit\r
EOF
    then
        "$PY" -c 'import re,sys; s=open(sys.argv[1],"rb").read().decode("utf-8","replace"); print(re.sub(r"\x1b\[[0-9;?]*[ -/]*[@-~]"," ",s)[-2500:])' "$T/tui_agents.tx" >&2
        "$SQLITE3" "$DB" "SELECT id,state,updated_ms,descendants_json FROM pic_subagent ORDER BY updated_ms DESC" >&2
        fail "TUI /agents failed"
    fi
    printf 'PASS: interactive TUI /agents panel displays subagents, mirrored descendants, and Portal Mode\n'
fi

# =============================================================================================
# 5. noos (`pic-inproc`) end-to-end proof via HTTPS+TLS `tools/pic-acp-sidecar.py`
#    serving BOTH `fake_acp` AND `pic acp`!
# =============================================================================================
INPROC=${PIC_INPROC:-}
if [ -z "$INPROC" ] && [ -x "$ROOT/build/pic/inproc/pic" ]; then
    INPROC="$ROOT/build/pic/inproc/pic"
fi
if [ -n "$INPROC" ] && [ -x "$INPROC" ] && command -v openssl > /dev/null 2>&1 && [ -n "$PY" ] && [ -f "$SIDECAR" ]; then
    # LibreSSL & OpenSSL 3 compatible CA + leaf with IP:127.0.0.1 SAN
    printf '[req]\ndistinguished_name=dn\nx509_extensions=v3\n[dn]\n[v3]\nbasicConstraints=critical,CA:TRUE\n' > "$T/ca.cnf"
    openssl ecparam -name prime256v1 -genkey -noout -out "$T/ca.key" 2>/dev/null || fail "gen ca key"
    openssl req -new -x509 -sha256 -key "$T/ca.key" -days 2 -subj "/CN=pic-sub-ca" \
        -config "$T/ca.cnf" -extensions v3 -out "$T/ca.pem" 2>/dev/null || fail "gen ca"
    openssl ecparam -name prime256v1 -genkey -noout -out "$T/srv.key" 2>/dev/null || fail "gen srv key"
    openssl req -new -sha256 -key "$T/srv.key" -subj "/CN=127.0.0.1" -out "$T/srv.csr" 2>/dev/null || fail "gen csr"
    printf 'basicConstraints=CA:FALSE\nsubjectAltName=IP:127.0.0.1\n' > "$T/ext.cnf"
    openssl x509 -req -sha256 -in "$T/srv.csr" -CA "$T/ca.pem" -CAkey "$T/ca.key" -CAcreateserial \
        -days 2 -extfile "$T/ext.cnf" -out "$T/srv.pem" 2>/dev/null || fail "sign srv"
    chmod 600 "$T/ca.key" "$T/srv.key"
    chmod 644 "$T/ca.pem" "$T/srv.pem"

    # Shell-quote paths so spaces in paths NEVER break shlex.split inside pic-acp-sidecar.py!
    CMD_EXT=$("$PY" -c 'import shlex, sys; print(shlex.quote(sys.argv[1]))' "$ACP")
    printf 'text NOOS_PIC_CHILD_OK\n' > "$T/inproc_child.script"
    CMD_PIC=$("$PY" -c 'import shlex, sys; print(" ".join(shlex.quote(a) for a in sys.argv[1:]))' \
        "$PIC" acp --provider-script "$T/inproc_child.script")

    "$PY" "$SIDECAR" --host 127.0.0.1 --port-file "$T/sc1.port" --cmd "$CMD_EXT" \
        --cert "$T/srv.pem" --key "$T/srv.key" > /dev/null 2> "$T/sc1.err" &
    spid_sc1=$!
    "$PY" "$SIDECAR" --host 127.0.0.1 --port-file "$T/sc2.port" --cmd "$CMD_PIC" \
        --cert "$T/srv.pem" --key "$T/srv.key" > /dev/null 2> "$T/sc2.err" &
    spid_sc2=$!
    i=0
    while [ ! -s "$T/sc1.port" ] || [ ! -s "$T/sc2.port" ]; do
        i=$((i + 1))
        [ "$i" -lt 200 ] || fail "sidecars did not start: $(cat "$T/sc1.err") $(cat "$T/sc2.err")"
        sleep 0.05
    done
    P1=$(cat "$T/sc1.port")
    P2=$(cat "$T/sc2.port")

    mkdir -p "$T/noos_home" "$T/noos_ws/.pic"
    NDB="$T/noos_ws/.pic/journal.sqlite"
    HOME="$T/noos_home" "$INPROC" --db "$NDB" --workspace "$T/noos_ws" harnesses add rem-ext \
        "https://127.0.0.1:$P1/v1/acp" --ca "$T/ca.pem" > /dev/null || fail "inproc add rem-ext"
    HOME="$T/noos_home" "$INPROC" --db "$NDB" --workspace "$T/noos_ws" harnesses add rem-pic \
        "https://127.0.0.1:$P2/v1/acp" --ca "$T/ca.pem" > /dev/null || fail "inproc add rem-pic"

    cat > "$T/noos_sub.script" <<'EOF'
tool raw agent {"harness":"rem-ext","task":"stream","mode":"wait","title":"noos ext"}
tool raw agent {"harness":"rem-pic","task":"hello from noos","mode":"wait","title":"noos pic"}
tool raw agent_inspect {}
text NOOS_SUBAGENTS_OK
EOF
    HOME="$T/noos_home" "$INPROC" --db "$NDB" --workspace "$T/noos_ws" submit n1 'noos test' > /dev/null || fail "noos submit"
    HOME="$T/noos_home" "$INPROC" --db "$NDB" --workspace "$T/noos_ws" run --script "$T/noos_sub.script" \
        > "$T/noos.out" 2> "$T/noos.err" || fail "noos run: $(cat "$T/noos.err")"
    NDUMP=$(HOME="$T/noos_home" "$INPROC" --db "$NDB" --workspace "$T/noos_ws" dump)
    printf '%s\n' "$NDUMP" | grep -q 'NOOS_SUBAGENTS_OK' || fail "noos dump: $NDUMP"
    printf '%s\n' "$NDUMP" | grep -q 'Hello from fake-acp!' || fail "noos rem-ext output missing"
    printf '%s\n' "$NDUMP" | grep -q 'NOOS_PIC_CHILD_OK' || fail "noos rem-pic output missing"

    # Also verify noos (pic-inproc) remote HTTP+SSE steer, permission, and stop via loopback provider.
    cat > "$T/noos_ctrl.py" <<'PYEOF'
import http.server, json, os, sqlite3, subprocess, sys, threading, time

inproc, db, ws, home = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
env = dict(os.environ)
env["HOME"] = home

class H(http.server.BaseHTTPRequestHandler):
    turn = 0
    perm_ok = False
    steer_ok = False
    stop_ok = False
    def log_message(self, *a): pass
    def sse_tool(self, name, inp, tid):
        return (
            'event: message_start\ndata: {"type":"message_start","message":{"id":"m","type":"message","role":"assistant","content":[],"model":"test","usage":{"input_tokens":5,"output_tokens":5}}}\n\n'
            f'event: content_block_start\ndata: {{"type":"content_block_start","index":0,"content_block":{{"type":"tool_use","id":"{tid}","name":"{name}","input":{{}}}}}}\n\n'
            f'event: content_block_delta\ndata: {{"type":"content_block_delta","index":0,"delta":{{"type":"input_json_delta","partial_json":{json.dumps(json.dumps(inp))}}}}}\n\n'
            'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n'
            'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":5}}\n\n'
            'event: message_stop\ndata: {"type":"message_stop"}\n\n'
        )
    def sse_text(self, txt):
        return (
            'event: message_start\ndata: {"type":"message_start","message":{"id":"m","type":"message","role":"assistant","content":[],"model":"test","usage":{"input_tokens":5,"output_tokens":5}}}\n\n'
            'event: content_block_start\ndata: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}\n\n'
            f'event: content_block_delta\ndata: {{"type":"content_block_delta","index":0,"delta":{{"type":"text_delta","text":{json.dumps(txt)}}}}}\n\n'
            'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n'
            'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}}\n\n'
            'event: message_stop\ndata: {"type":"message_stop"}\n\n'
        )
    def by_title(self, title):
        con = sqlite3.connect(db)
        row = con.execute("SELECT id, state, output_text FROM pic_subagent WHERE title=? ORDER BY created_ms DESC LIMIT 1", (title,)).fetchone()
        con.close()
        return row
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n).decode("utf-8", "replace")
        H.turn += 1
        t = H.turn
        if t == 1:
            out = self.sse_tool("agent", {"harness": "rem-ext", "task": "ask-perm-slow", "permissionMode": "ask-parent", "mode": "steer", "title": "noos-perm"}, "np1")
        elif t == 2:
            sid = None
            for _ in range(40):
                row = self.by_title("noos-perm")
                if row and row[1] == "requires_action":
                    sid = row[0]; break
                time.sleep(0.05)
            assert sid, "noos-perm did not reach requires_action"
            out = self.sse_tool("agent_permission", {"id": sid, "decision": "allow"}, "np2")
        elif t == 3:
            sid = None
            for _ in range(40):
                row = self.by_title("noos-perm")
                if row and row[1] == "done":
                    sid = row[0]
                    H.perm_ok = "PERM_RESULT:selected:allow-once" in (row[2] or "")
                    break
                time.sleep(0.05)
            assert sid, "noos-perm did not complete"
            out = self.sse_tool("agent_steer", {"id": sid, "message": "noos-steered", "interrupt": False, "wait": True}, "np3")
        elif t == 4:
            if "Echo: noos-steered" in raw:
                H.steer_ok = True
            sid = self.by_title("noos-perm")[0]
            out = self.sse_tool("agent_stop", {"id": sid, "action": "terminate"}, "np4")
        else:
            if "terminated" in raw:
                H.stop_ok = True
            out = self.sse_text("NOOS_CTRL_OK")
        b = out.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
url = f"http://127.0.0.1:{srv.server_address[1]}/v1/messages"
threading.Thread(target=srv.serve_forever, daemon=True).start()
subprocess.run([inproc, "--db", db, "--workspace", ws, "submit", "nctrl1", "noos ctrl"], env=env, check=True, capture_output=True, timeout=15)
rr = subprocess.run([inproc, "--db", db, "--workspace", ws, "run", "--provider", "anthropic", "--model", "anthropic/test-model", "--api-url", url], env=env, capture_output=True, text=True, timeout=45)
srv.shutdown()
assert rr.returncode == 0, rr.stderr
assert H.perm_ok, "noos permission failed"
assert H.steer_ok, "noos steer failed"
assert H.stop_ok, "noos stop failed"
print("NOOS_CTRL_PASS")
PYEOF
    "$PY" "$T/noos_ctrl.py" "$INPROC" "$NDB" "$T/noos_ws" "$T/noos_home" | grep -q 'NOOS_CTRL_PASS' || fail "noos ctrl test failed"
    printf 'PASS: noos (pic-inproc) runs agent, inspect, permission, steer, and stop over HTTPS+TLS sidecars (fake_acp + pic acp)\n'
fi

# =============================================================================================
# 7. Pure event-driven RPC push (`subagent_update` while active AND idle without get_subagents),
#    default `follow_up` queued reports, cross-process OS bell wakeups, and FIFO --queue vs
#    --interrupt steering!
# =============================================================================================
cat > "$T/rpc_event_driven.py" <<'PYEOF'
import http.server, json, re, select, sqlite3, subprocess, sys, threading, time

pic, db, ws = sys.argv[1], sys.argv[2], sys.argv[3]

class H(http.server.BaseHTTPRequestHandler):
    turn = 0
    saw_default_followup = False
    def log_message(self, fmt, *args):
        pass
    def sse_tool(self, name, inp, tid):
        return (
            'event: message_start\ndata: {"type":"message_start","message":{"id":"m","type":"message","role":"assistant","content":[],"model":"test","usage":{"input_tokens":5,"output_tokens":5}}}\n\n'
            f'event: content_block_start\ndata: {{"type":"content_block_start","index":0,"content_block":{{"type":"tool_use","id":"{tid}","name":"{name}","input":{{}}}}}}\n\n'
            f'event: content_block_delta\ndata: {{"type":"content_block_delta","index":0,"delta":{{"type":"input_json_delta","partial_json":{json.dumps(json.dumps(inp))}}}}}\n\n'
            'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n'
            'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":5}}\n\n'
            'event: message_stop\ndata: {"type":"message_stop"}\n\n'
        )
    def sse_text(self, txt):
        return (
            'event: message_start\ndata: {"type":"message_start","message":{"id":"m","type":"message","role":"assistant","content":[],"model":"test","usage":{"input_tokens":5,"output_tokens":5}}}\n\n'
            'event: content_block_start\ndata: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}\n\n'
            f'event: content_block_delta\ndata: {{"type":"content_block_delta","index":0,"delta":{{"type":"text_delta","text":{json.dumps(txt)}}}}}\n\n'
            'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n'
            'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}}\n\n'
            'event: message_stop\ndata: {"type":"message_stop"}\n\n'
        )
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n).decode("utf-8", "replace")
        H.turn += 1
        if H.turn == 1:
            # Omit `mode` intentionally: default MUST be non-blocking "follow_up"!
            out = self.sse_tool("agent", {
                "harness": "ext",
                "task": "ask-perm-slow",
                "permissionMode": "ask-parent",
                "title": "RPC push child"
            }, "ev1")
        else:
            if "mode=follow_up" in raw and "Do NOT call agent_inspect" in raw:
                H.saw_default_followup = True
            out = self.sse_text("Spawned async child.")
        b = out.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()

import os
models_path = os.path.join(ws, "models_ev.json")
with open(models_path, "w") as mf:
    json.dump({
        "providers": {
            "fake": {
                "baseUrl": f"http://127.0.0.1:{port}",
                "api": "anthropic-messages",
                "apiKey": "$ANTHROPIC_API_KEY",
                "models": [{"id": "m"}]
            }
        }
    }, mf)

rpc_env = dict(os.environ)
rpc_env["PIC_MODELS_FILE"] = models_path

p = subprocess.Popen(
    [pic, "--db", db, "--workspace", ws, "--model", "fake/m", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    env=rpc_env, bufsize=0
)

def send(obj):
    p.stdin.write((json.dumps(obj) + "\n").encode("utf-8"))
    p.stdin.flush()

events = []
raw_buf = bytearray()
out_fd = p.stdout.fileno()

def wait_for(pred, timeout=15.0):
    deadline = time.monotonic() + timeout
    for ev in events:
        if pred(ev):
            return ev
    while True:
        while b"\n" in raw_buf:
            idx = raw_buf.index(b"\n")
            line = bytes(raw_buf[:idx]).decode("utf-8", "replace").strip()
            del raw_buf[:idx + 1]
            if not line:
                continue
            msg = json.loads(line)
            events.append(msg)
            if pred(msg):
                return msg
        rem = deadline - time.monotonic()
        if rem <= 0:
            p.kill()
            raise RuntimeError(f"timeout waiting for event; seen={events}; stderr={p.stderr.read().decode('utf-8', 'replace')}")
        rlist, _, _ = select.select([out_fd], [], [], min(rem, 0.5))
        if not rlist:
            continue
        chunk = os.read(out_fd, 4096)
        if not chunk:
            raise RuntimeError(f"EOF waiting for event; seen={events}; stderr={p.stderr.read().decode('utf-8', 'replace')}")
        raw_buf.extend(chunk)

# 1. Start parent prompt; client NEVER calls get_subagents!
send({"id": "p1", "type": "prompt", "message": "spawn event-driven child"})
wait_for(lambda e: e.get("type") == "agent_settled")
assert H.saw_default_followup, "default agent mode was not non-blocking follow_up"

# Must have received live pushed subagent_update events for running AND requires_action!
ev_run = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("state") == "running" and e.get("title") == "RPC push child")
sub_id = ev_run["subagentId"]
ev_perm = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sub_id and e.get("state") == "requires_action" and e.get("pendingPerm") == 1)

# 2. While pic --mode rpc is completely IDLE, approve permission via cross-process CLI!
#    OS bell wakes subagent immediately and idle RPC process pushes state="done" on stdout!
events.clear()
t0 = time.monotonic()
subprocess.run([pic, "--db", db, "--workspace", ws, "agents", "allow", sub_id], check=True, capture_output=True, timeout=10)
ev_done = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sub_id and e.get("state") == "done" and e.get("running") == 0 and e.get("pendingPerm") == 0, timeout=10.0)
dt_ms = (time.monotonic() - t0) * 1000.0
assert dt_ms < 2000.0, f"slow bell wakeup: {dt_ms:.1f} ms"

# Verify report queued in pic_inbox as followUp (NOT steer)!
con = sqlite3.connect(db)
rows = con.execute("SELECT command FROM pic_inbox WHERE sender = ?", (f"subagent:{sub_id}",)).fetchall()
con.close()
assert len(rows) >= 2, f"expected ask-parent + done inbox rows, got {rows}"
assert all(json.loads(r[0]).get("streamingBehavior") == "followUp" for r in rows), f"expected followUp behavior: {rows}"

# 3. While RPC is still IDLE, send TWO cross-process --queue messages via CLI!
#    Both MUST execute in FIFO order via OS bell wakeup and push state="done"!
events.clear()
subprocess.run([pic, "--db", db, "--workspace", ws, "agents", "steer", sub_id, "--queue", "queued-alpha"], check=True, capture_output=True, timeout=10)
subprocess.run([pic, "--db", db, "--workspace", ws, "agents", "steer", sub_id, "--queue", "queued-beta"], check=True, capture_output=True, timeout=10)
ev_beta = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sub_id and e.get("deltaKind") == "text" and "Echo: queued-beta" in (e.get("delta") or ""), timeout=10.0)
events[:] = events[events.index(ev_beta) + 1:]
wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sub_id and e.get("state") == "done" and e.get("running") == 0, timeout=10.0)
con = sqlite3.connect(db)
out_txt = con.execute("SELECT output_text FROM pic_subagent WHERE id = ?", (sub_id,)).fetchone()[0]
con.close()
assert "Echo: queued-alpha" in out_txt and "Echo: queued-beta" in out_txt, out_txt
assert out_txt.index("Echo: queued-alpha") < out_txt.index("Echo: queued-beta"), out_txt

# 4. Cross-process --interrupt while running slow-steer cancels mid-task and runs urgent-now!
events.clear()
subprocess.run([pic, "--db", db, "--workspace", ws, "agents", "steer", sub_id, "--interrupt", "slow-steer"], check=True, capture_output=True, timeout=10)
ev_slow = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sub_id and e.get("deltaKind") == "text" and "WORKING_SLOW" in (e.get("delta") or ""), timeout=10.0)
events[:] = events[events.index(ev_slow) + 1:]
t1 = time.monotonic()
subprocess.run([pic, "--db", db, "--workspace", ws, "agents", "steer", sub_id, "--interrupt", "urgent-now"], check=True, capture_output=True, timeout=10)
wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sub_id and e.get("state") == "done" and e.get("running") == 0, timeout=10.0)
dt_intr_ms = (time.monotonic() - t1) * 1000.0
con = sqlite3.connect(db)
out_txt = con.execute("SELECT output_text FROM pic_subagent WHERE id = ?", (sub_id,)).fetchone()[0]
con.close()
assert "Echo: urgent-now" in out_txt, out_txt
assert dt_intr_ms < 2500.0, f"slow interrupt steer: {dt_intr_ms:.1f} ms"

p.stdin.close()
p.wait(timeout=10)
srv.shutdown()
print("RPC_EVENT_DRIVEN_PASS")
PYEOF
"$PY" "$T/rpc_event_driven.py" "$PIC" "$DB" "$WS" | grep -q 'RPC_EVENT_DRIVEN_PASS' || fail "RPC event-driven test failed"
printf 'PASS: RPC pushes subagent_update live (active + idle, zero polling), default follow_up queues reports, and --queue/--interrupt wake via OS bell\n'

# =============================================================================================
# 8. `spawn_subagent` RPC Portal Mode: idle open, spec systemPrompt, live streaming deltas +
#    usage_update, structured transcript, suffix resolution, and zero parent inbox spam
# =============================================================================================
pic harnesses add ext-spec -- "$ACP" --spec-sysprompt > /dev/null || fail "add ext-spec harness"
cat > "$T/rpc_portal.py" <<'PYEOF'
import json, os, select, sqlite3, subprocess, sys, time

pic, db, ws = sys.argv[1], sys.argv[2], sys.argv[3]
p = subprocess.Popen(
    [pic, "--db", db, "--workspace", ws, "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    bufsize=0
)

def send(obj):
    p.stdin.write((json.dumps(obj) + "\n").encode("utf-8"))
    p.stdin.flush()

events = []
raw_buf = bytearray()
out_fd = p.stdout.fileno()

def wait_for(pred, timeout=15.0):
    deadline = time.monotonic() + timeout
    for ev in events:
        if pred(ev):
            return ev
    while True:
        while b"\n" in raw_buf:
            idx = raw_buf.index(b"\n")
            line = bytes(raw_buf[:idx]).decode("utf-8", "replace").strip()
            del raw_buf[:idx + 1]
            if not line:
                continue
            msg = json.loads(line)
            events.append(msg)
            if pred(msg):
                return msg
        rem = deadline - time.monotonic()
        if rem <= 0:
            p.kill()
            raise RuntimeError(f"timeout waiting for event; seen={events}; stderr={p.stderr.read().decode('utf-8', 'replace')}")
        rlist, _, _ = select.select([out_fd], [], [], min(rem, 0.5))
        if not rlist:
            continue
        chunk = os.read(out_fd, 4096)
        if not chunk:
            raise RuntimeError(f"EOF waiting for event; seen={events}; stderr={p.stderr.read().decode('utf-8', 'replace')}")
        raw_buf.extend(chunk)

# Explicit portal:false or non-portal mode with empty task must NOT be coerced into Portal Mode!
send({"id": "badp1", "type": "spawn_subagent", "harness": "ext-spec", "portal": False})
bp1 = wait_for(lambda e: e.get("id") == "badp1")
assert not bp1.get("success"), bp1
send({"id": "badp2", "type": "spawn_subagent", "harness": "ext-spec", "mode": "follow_up"})
bp2 = wait_for(lambda e: e.get("id") == "badp2")
assert not bp2.get("success"), bp2

# Spawn idle portal subharness with custom name & native spec systemPrompt.
send({
    "id": "sp1",
    "type": "spawn_subagent",
    "harness": "ext-spec",
    "name": "portal-live",
    "portal": True,
    "systemPrompt": "Be helpful in portal mode."
})
resp = wait_for(lambda e: e.get("id") == "sp1")
assert resp.get("success"), resp
data = resp["data"]
assert data["id"] == "ext-spec/portal-live", data
sub0 = data["subagent"]
assert sub0["id"] == "ext-spec/portal-live", sub0
assert sub0["state"] == "idle", sub0
assert sub0["kind"] == "subharness", sub0
assert sub0["transport"] == "stdio", sub0
assert sub0["permissionMode"] == "allow", sub0

# Steer via unique suffix ("portal-live") with "stream" -> live streaming deltas + usage_update + return to idle!
events.clear()
send({"id": "st1", "type": "steer_subagent", "subagentId": "portal-live", "message": "stream"})
st_resp = wait_for(lambda e: e.get("id") == "st1")
assert st_resp.get("success"), st_resp
wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == "ext-spec/portal-live" and e.get("deltaKind") == "thought")
wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == "ext-spec/portal-live" and e.get("deltaKind") == "tool")
ev_txt = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == "ext-spec/portal-live" and e.get("deltaKind") == "text")
events[:] = events[events.index(ev_txt) + 1:]
idle_ev = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == "ext-spec/portal-live" and e.get("state") == "idle" and e.get("running") == 0)
assert idle_ev.get("contextUsed") == 12000 and idle_ev.get("contextSize") == 200000, idle_ev

# Inspect via suffix -> structured transcript contains user, thought, tool, assistant.
send({"id": "in1", "type": "inspect_subagent", "subagentId": "portal-live"})
in_resp = wait_for(lambda e: e.get("id") == "in1")
assert in_resp.get("success"), in_resp
sub = in_resp["data"]["subagent"]
assert sub["id"] == "ext-spec/portal-live" and sub["state"] == "idle", sub
tx_kinds = [item.get("kind") for item in sub.get("transcript", [])]
assert "user" in tx_kinds and "thought" in tx_kinds and "tool" in tx_kinds and "assistant" in tx_kinds, sub.get("transcript")

# Verify zero parent inbox spam for portal mode!
con = sqlite3.connect(db)
rows = con.execute("SELECT command FROM pic_inbox WHERE sender = ?", ("subagent:ext-spec/portal-live",)).fetchall()
con.close()
assert len(rows) == 0, f"portal mode unexpectedly wrote parent inbox rows: {rows}"

# Terminate cleanly via suffix.
send({"id": "stop1", "type": "stop_subagent", "subagentId": "portal-live", "action": "terminate"})
stop_resp = wait_for(lambda e: e.get("id") == "stop1")
assert stop_resp.get("success") and stop_resp["data"]["state"] == "stopped", stop_resp

p.stdin.close()
p.wait(timeout=10)
print("RPC_PORTAL_PASS")
PYEOF
"$PY" "$T/rpc_portal.py" "$PIC" "$DB" "$WS" | grep -q 'RPC_PORTAL_PASS' || fail "RPC portal test failed"
printf 'PASS: spawn_subagent Portal Mode (idle open, streaming deltas, usage_update, transcript, suffix lookup, zero inbox spam)\n'

# =============================================================================================
# 7. CLI usability & live polish checks (non-TTY --harness, subcommand --help, no double pic:,
#    no ghost row on typo harness, modes/model/progressive-tool/auto-title end-to-end)
# =============================================================================================
set +e
"$PIC" --harness nonexistent </dev/null > "$T/nontty1.out" 2> "$T/nontty1.err"
rc1=$?
"$PIC" tui --harness nonexistent </dev/null > "$T/nontty2.out" 2> "$T/nontty2.err"
rc2=$?
set -e
[ "$rc1" -eq 2 ] || fail "pic --harness non-TTY exit $rc1 != 2"
[ "$rc2" -eq 2 ] || fail "pic tui --harness non-TTY exit $rc2 != 2"
grep -q 'pic: --harness requires a terminal' "$T/nontty1.err" || fail "nontty1 err: $(cat "$T/nontty1.err")"
! grep -q 'remote-control' "$T/nontty1.err" || fail "nontty1 dumped 40-line usage"
grep -q 'pic: --harness requires a terminal' "$T/nontty2.err" || fail "nontty2 err: $(cat "$T/nontty2.err")"

for flag in --help -h; do
    "$PIC" harnesses "$flag" > "$T/h_help.out" 2> "$T/h_help.err" || fail "pic harnesses $flag failed"
    grep -q 'usage: pic harnesses' "$T/h_help.out" || fail "harnesses $flag missing focused usage: $(cat "$T/h_help.out")"
    ! grep -q 'remote-control' "$T/h_help.out" || fail "harnesses $flag dumped top-level usage"
    "$PIC" agents "$flag" > "$T/a_help.out" 2> "$T/a_help.err" || fail "pic agents $flag failed"
    grep -q 'usage: pic agents' "$T/a_help.out" || fail "agents $flag missing focused usage: $(cat "$T/a_help.out")"
    ! grep -q 'remote-control' "$T/a_help.out" || fail "agents $flag dumped top-level usage"
done

HOME="/dev/null/missing" "$PIC" harnesses test pic > /dev/null 2> "$T/badhome.err" && fail "bad HOME harnesses test succeeded"
if grep -q 'pic: pic:' "$T/badhome.err"; then
    fail "double 'pic: pic:' error prefix: $(cat "$T/badhome.err")"
fi

pic harnesses add ext-modes -- "$ACP" --modes --log "$T/ext-modes.log" > /dev/null || fail "add ext-modes"
cat > "$T/rpc_polish.py" <<'PYEOF'
import json, os, select, subprocess, sys, time

pic, db, ws, mlog = sys.argv[1:5]
p = subprocess.Popen(
    [pic, "--db", db, "--workspace", ws, "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    bufsize=0,
)
out_fd = p.stdout.fileno()
raw_buf = bytearray()
events = []

def send(obj):
    p.stdin.write((json.dumps(obj) + "\n").encode("utf-8"))
    p.stdin.flush()

def wait_for(pred, timeout=15.0):
    deadline = time.monotonic() + timeout
    for ev in events:
        if pred(ev):
            return ev
    while True:
        while b"\n" in raw_buf:
            idx = raw_buf.index(b"\n")
            line = bytes(raw_buf[:idx]).decode("utf-8", "replace").strip()
            del raw_buf[:idx + 1]
            if not line:
                continue
            msg = json.loads(line)
            events.append(msg)
            if pred(msg):
                return msg
        rem = deadline - time.monotonic()
        if rem <= 0:
            p.kill()
            raise RuntimeError(f"timeout; seen={events}; stderr={p.stderr.read().decode('utf-8','replace')}")
        rlist, _, _ = select.select([out_fd], [], [], min(rem, 0.5))
        if not rlist:
            continue
        chunk = os.read(out_fd, 4096)
        if not chunk:
            raise RuntimeError(f"EOF; seen={events}")
        raw_buf.extend(chunk)

# Typo harness fails fast and leaves ZERO ghost rows.
send({"id": "typo1", "type": "spawn_subagent", "harness": "no-such-harness", "portal": True})
r = wait_for(lambda e: e.get("id") == "typo1")
assert not r.get("success") and "no harness is saved as no-such-harness" in r.get("error", ""), r
send({"id": "gtypo", "type": "get_subagents", "all": True})
g = wait_for(lambda e: e.get("id") == "gtypo")
assert all(s.get("harness") != "no-such-harness" for s in g["data"]["subagents"]), g

# Portal with fake_acp --modes: defaults to allow (bypassPermissions), learns opus model,
# auto-titles on first prompt, and deduplicates progressive tool_call_update cleanly.
send({"id": "sp", "type": "spawn_subagent", "harness": "ext-modes", "portal": True})
r = wait_for(lambda e: e.get("id") == "sp")
assert r.get("success"), r
sid = r["data"]["id"]
assert r["data"]["subagent"].get("model") == "opus", r["data"]["subagent"]
assert r["data"]["subagent"].get("permissionMode") == "allow", r["data"]["subagent"]

# Explicit ask-user portal sets modeId "default".
send({"id": "sp2", "type": "spawn_subagent", "harness": "ext-modes", "portal": True, "permissionMode": "ask-user"})
r2 = wait_for(lambda e: e.get("id") == "sp2")
assert r2.get("success") and r2["data"]["subagent"].get("permissionMode") == "ask-user", r2
sid2 = r2["data"]["id"]
send({"id": "stp2", "type": "stop_subagent", "subagentId": sid2, "action": "terminate"})
assert wait_for(lambda e: e.get("id") == "stp2").get("success")

events.clear()
send({"id": "st", "type": "steer_subagent", "subagentId": sid, "message": "progressive-tool"})
assert wait_for(lambda e: e.get("id") == "st").get("success")
ev_txt = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sid and e.get("deltaKind") == "text")
events[:] = events[events.index(ev_txt) + 1:]
wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sid and e.get("state") == "idle" and e.get("running") == 0)

send({"id": "ins", "type": "inspect_subagent", "subagentId": sid})
ins = wait_for(lambda e: e.get("id") == "ins")["data"]["subagent"]
assert ins.get("model") == "opus", ins
assert ins.get("thinking") == "medium", ins
assert ins.get("availableModels") == "opus, sonnet", ins
assert ins.get("availableEfforts") == "low, medium, high", ins
assert ins.get("title") == "progressive-tool", ins
assert ins.get("toolSummary") == "Read src/acp_wire.h (1 - 20) (completed)", ins
assert ins.get("toolCount") == 1, ins

# Live configure_subagent RPC: switch model, effort, permissionMode + push events + error + busy guard.
events.clear()
send({"id": "cfg1", "type": "configure_subagent", "subagentId": sid, "model": "sonnet", "thinking": "high", "permissionMode": "ask-user"})
cfg1 = wait_for(lambda e: e.get("id") == "cfg1")
assert cfg1.get("success"), cfg1
assert cfg1["data"]["model"] == "sonnet", cfg1["data"]
assert cfg1["data"]["thinking"] == "high", cfg1["data"]
assert cfg1["data"]["permissionMode"] == "ask-user", cfg1["data"]
assert cfg1["data"]["availableModels"] == "opus, sonnet", cfg1["data"]
assert cfg1["data"]["availableEfforts"] == "low, medium, high", cfg1["data"]
upd_cfg = wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sid and e.get("model") == "sonnet" and e.get("thinking") == "high" and e.get("permissionMode") == "ask-user")
assert upd_cfg, events

send({"id": "ins2", "type": "inspect_subagent", "subagentId": sid})
ins2 = wait_for(lambda e: e.get("id") == "ins2")["data"]["subagent"]
assert ins2.get("model") == "sonnet" and ins2.get("thinking") == "high" and ins2.get("permissionMode") == "ask-user", ins2

# Harness refusal error propagates cleanly, and embedded NULs are rejected with zero truncation.
send({"id": "cfg_bad", "type": "configure_subagent", "subagentId": sid, "model": "bad-model"})
cfg_bad = wait_for(lambda e: e.get("id") == "cfg_bad")
assert not cfg_bad.get("success") and "bad-model" in cfg_bad.get("error", ""), cfg_bad

for idx, bad_req in enumerate([
    {"subagentId": sid, "model": "opus\u0000x"},
    {"subagentId": sid, "thinking": "high\u0000x"},
    {"subagentId": sid, "permissionMode": "allow\u0000x"},
]):
    rid = f"cfg_nul_{idx}"
    send({"id": rid, "type": "configure_subagent", **bad_req})
    rn = wait_for(lambda e: e.get("id") == rid)
    assert not rn.get("success") and "NUL" in rn.get("error", ""), rn

# Partial-failure reconciliation: model succeeds before effort fails -> local state reconciles model without changing permissionMode.
send({"id": "cfg_part", "type": "configure_subagent", "subagentId": sid, "model": "opus", "thinking": "bad-effort", "permissionMode": "allow"})
cfg_part = wait_for(lambda e: e.get("id") == "cfg_part")
assert not cfg_part.get("success") and "bad-effort" in cfg_part.get("error", ""), cfg_part
send({"id": "ins_part", "type": "inspect_subagent", "subagentId": sid})
ins_part = wait_for(lambda e: e.get("id") == "ins_part")["data"]["subagent"]
assert ins_part.get("model") == "opus" and ins_part.get("thinking") == "high" and ins_part.get("permissionMode") == "ask-user", ins_part

# Busy rejection while a turn is running; succeeds again right after cancel.
events.clear()
send({"id": "st_slow", "type": "steer_subagent", "subagentId": sid, "message": "slow-steer"})
assert wait_for(lambda e: e.get("id") == "st_slow").get("success")
wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sid and e.get("deltaKind") == "text")
send({"id": "cfg_busy", "type": "configure_subagent", "subagentId": sid, "model": "opus"})
cfg_busy = wait_for(lambda e: e.get("id") == "cfg_busy")
assert not cfg_busy.get("success") and "busy" in cfg_busy.get("error", ""), cfg_busy
send({"id": "can1", "type": "stop_subagent", "subagentId": sid, "action": "cancel"})
assert wait_for(lambda e: e.get("id") == "can1").get("success")
send({"id": "cfg2", "type": "configure_subagent", "subagentId": sid, "model": "opus", "permissionMode": "read-only"})
cfg2 = wait_for(lambda e: e.get("id") == "cfg2")
assert cfg2.get("success") and cfg2["data"]["model"] == "opus" and cfg2["data"]["permissionMode"] == "read-only", cfg2

# steer_subagent with wait=true blocks until the steered turn completes and returns settled idle state.
send({"id": "st_wait", "type": "steer_subagent", "subagentId": sid, "message": "progressive-tool", "wait": True})
st_wait = wait_for(lambda e: e.get("id") == "st_wait")
assert st_wait.get("success") and st_wait["data"].get("state") == "idle" and st_wait["data"].get("queued") is False and st_wait["data"].get("waited") is True, st_wait

# Non-boolean wait is rejected cleanly.
send({"id": "st_bad_wait", "type": "steer_subagent", "subagentId": sid, "message": "progressive-tool", "wait": "yes"})
st_bad = wait_for(lambda e: e.get("id") == "st_bad_wait")
assert not st_bad.get("success") and "boolean" in st_bad.get("error", ""), st_bad

# steer_subagent with wait=true wakes cleanly on permission pause (requires_action) without deadlocking.
send({"id": "cfg_ask", "type": "configure_subagent", "subagentId": sid, "permissionMode": "ask-user"})
assert wait_for(lambda e: e.get("id") == "cfg_ask").get("success")
events.clear()
send({"id": "st_perm_wait", "type": "steer_subagent", "subagentId": sid, "message": "ask-perm", "wait": True})
st_pw = wait_for(lambda e: e.get("id") == "st_perm_wait")
assert st_pw.get("success") and st_pw["data"].get("state") == "requires_action" and st_pw["data"].get("waited") is True, st_pw
send({"id": "dec_perm", "type": "decide_subagent_permission", "subagentId": sid, "decision": "allow"})
assert wait_for(lambda e: e.get("id") == "dec_perm").get("success")
wait_for(lambda e: e.get("type") == "subagent_update" and e.get("subagentId") == sid and e.get("state") == "idle")

send({"id": "stp", "type": "stop_subagent", "subagentId": sid, "action": "terminate"})
assert wait_for(lambda e: e.get("id") == "stp").get("success")
p.stdin.close()
p.wait(timeout=10)

log_txt = open(mlog, "r").read()
assert '"method":"session/set_mode"' in log_txt and '"modeId":"bypassPermissions"' in log_txt, log_txt
assert '"modeId":"default"' in log_txt, log_txt
print("RPC_POLISH_PASS")
PYEOF
"$PY" "$T/rpc_polish.py" "$PIC" "$DB" "$WS" "$T/ext-modes.log" | grep -q 'RPC_POLISH_PASS' || fail "RPC polish test failed"
printf 'PASS: CLI usability (--harness non-TTY, subcommand --help, no double pic:, no ghost rows, set_mode/model/progressive-tool)\n'

# Under `pic acp`, a subagent's permission ask reaches the ACP client as session/request_permission
# and the client's answer reaches the subagent: during the turn (mode wait, answered Deny), and
# after it (mode steer: the answer is held until the prompt has ended, so it arrives between turns).
cat > "$T/acp_subperm.py" <<'PYEOF'
import json, signal, sqlite3, subprocess, sys, time
pic, ws, db, script, option, want, after_turn = sys.argv[1:8]
signal.alarm(60)
p = subprocess.Popen([pic, "acp", "-C", ws, "--db", db, "--provider-script", script],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)

def send(obj):
    p.stdin.write(json.dumps(obj) + "\n")
    p.stdin.flush()

def recv():
    line = p.stdout.readline()
    assert line, "pic acp closed its output"
    return json.loads(line)

send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": 1}})
assert recv().get("id") == 1
send({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": ws, "mcpServers": []}})
m = recv()
while m.get("id") != 2:
    m = recv()
sid = m["result"]["sessionId"]
send({"jsonrpc": "2.0", "id": 3, "method": "session/prompt",
      "params": {"sessionId": sid, "prompt": [{"type": "text", "text": "run it"}]}})
perm, done = None, False
while perm is None or not done:
    m = recv()
    if m.get("method") == "session/request_permission":
        perm = m
        tc = m["params"]["toolCall"]
        assert m["params"]["sessionId"] == sid, m
        assert tc["title"].startswith("Subharness ext/"), m
        assert [o["kind"] for o in m["params"]["options"]] == ["allow_once", "allow_always", "reject_once"], m
        if after_turn == "no":
            send({"jsonrpc": "2.0", "id": m["id"], "result": {"outcome": {"outcome": "selected", "optionId": option}}})
    elif m.get("id") == 3:
        assert m.get("result", {}).get("stopReason") == "end_turn", m
        done = True
if after_turn == "yes":
    send({"jsonrpc": "2.0", "id": perm["id"], "result": {"outcome": {"outcome": "selected", "optionId": option}}})
mark = "PERM_RESULT:selected:" + want
for _ in range(200):
    con = sqlite3.connect(db)
    got = con.execute("SELECT count(*) FROM pic_subagent WHERE coalesce(output_text, '') LIKE ?1"
                      " OR coalesce(transcript_json, '') LIKE ?1", ("%" + mark + "%",)).fetchone()[0]
    con.close()
    if got:
        break
    time.sleep(0.1)
else:
    raise SystemExit("the subagent never got " + mark)
p.stdin.close()
assert p.wait(timeout=20) == 0
print("ACP_SUBPERM_PASS")
PYEOF
mkdir -p "$T/ws_subperm"
printf '%s\n' 'tool raw agent {"harness":"ext","task":"ask-perm-slow","permissionMode":"ask-user","mode":"wait","title":"Perm in turn"}' \
    'text wait-turn-done' > "$T/subperm_wait.script"
printf '%s\n' 'tool raw agent {"harness":"ext","task":"ask-perm-slow","permissionMode":"ask-user","mode":"steer","title":"Perm after turn"}' \
    'text steer-turn-done' > "$T/subperm_steer.script"
"$PY" "$T/acp_subperm.py" "$PIC" "$T/ws_subperm" "$T/subperm_wait.sqlite" "$T/subperm_wait.script" \
    reject_once reject-once no | grep -q ACP_SUBPERM_PASS || fail "acp subagent permission ask during the turn"
"$PY" "$T/acp_subperm.py" "$PIC" "$T/ws_subperm" "$T/subperm_steer.sqlite" "$T/subperm_steer.script" \
    allow_once allow-once yes | grep -q ACP_SUBPERM_PASS || fail "acp subagent permission ask after the turn"
printf 'PASS: pic acp sends a subagent permission ask to the client, during and after the turn\n'

printf 'ALL PASS: subagents end-to-end suite\n'
