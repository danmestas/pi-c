#!/bin/sh
# Subagents live HUD, multi-row /agents panel, interactive Portal Mode (/portal, /back, Ctrl+B,
# pic --harness NAME), inline permission card, queueing/interrupting, and compact agent* tool cards.
set -eu
PIC=${PIC:?set PIC to the pic binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
DRIVE=${DRIVE:?set DRIVE to the pty_drive binary}
FAKE_ACP=${ACP:-${FAKE_ACP:?set ACP or FAKE_ACP to the fake_acp binary}}
S=$(cd "$(dirname "$0")/../pic/streams" && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-tui-portal.XXXXXX")
T=$(cd "$T" && pwd -P)
spid=
cleanup() { [ -n "$spid" ] && kill "$spid" 2>/dev/null || :; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
for v in $(env | sed -nE 's/^([A-Za-z0-9_]*_(API_KEY|TOKEN))=.*/\1/p'); do unset "$v"; done
unset PIC_TEST_PASSPHRASE
mkdir "$T/ws" "$T/log" "$T/home"
export HOME="$T/home" PIC_MODELS_FILE="$T/models.json" PIC_MODEL_CATALOG=offline PIC_PI_EXPORT=0 T
export PIC_NO_NATIVE_CLIPBOARD=1 PIC_NO_AUTO_UPDATE=1 WS="$T/ws"

# Build SSE scripts for Scenario 3:
# Turn 1: spawn worker-b (wait) and worker-a (follow_up, ask-perm-slow, ask-user)
# Turn 2: call agent_inspect on fake-acp/worker-b (to test compact structured card!)
# Turn 3: final short text reply
esc_b=$(printf '{"harness":"fake-acp","name":"worker-b","task":"hello two","permissionMode":"read-only","mode":"wait"}' | sed 's/\\/\\\\/g; s/"/\\"/g')
esc_a=$(printf '{"harness":"fake-acp","name":"worker-a","task":"ask-perm-slow","permissionMode":"ask-user","mode":"follow_up"}' | sed 's/\\/\\\\/g; s/"/\\"/g')
esc_i=$(printf '{"id":"fake-acp/worker-b"}' | sed 's/\\/\\\\/g; s/"/\\"/g')

{
    printf 'event: message_start\ndata: {"type":"message_start","message":{"id":"msg_01","type":"message","role":"assistant","model":"m","content":[],"stop_reason":null,"usage":{"input_tokens":20,"output_tokens":1}}}\n\n'
    printf 'event: content_block_start\ndata: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_b","name":"agent","input":{}}}\n\n'
    printf 'event: content_block_delta\ndata: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"%s"}}\n\n' "$esc_b"
    printf 'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n'
    printf 'event: content_block_start\ndata: {"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"toolu_a","name":"agent","input":{}}}\n\n'
    printf 'event: content_block_delta\ndata: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"%s"}}\n\n' "$esc_a"
    printf 'event: content_block_stop\ndata: {"type":"content_block_stop","index":1}\n\n'
    printf 'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"tool_use","stop_sequence":null},"usage":{"output_tokens":30}}\n\n'
    printf 'event: message_stop\ndata: {"type":"message_stop"}\n\n'
} > "$T/spawn.sse"

{
    printf 'event: message_start\ndata: {"type":"message_start","message":{"id":"msg_02","type":"message","role":"assistant","model":"m","content":[],"stop_reason":null,"usage":{"input_tokens":25,"output_tokens":1}}}\n\n'
    printf 'event: content_block_start\ndata: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_i","name":"agent_inspect","input":{}}}\n\n'
    printf 'event: content_block_delta\ndata: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"%s"}}\n\n' "$esc_i"
    printf 'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n'
    printf 'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"tool_use","stop_sequence":null},"usage":{"output_tokens":20}}\n\n'
    printf 'event: message_stop\ndata: {"type":"message_stop"}\n\n'
} > "$T/inspect.sse"

{
    printf 'event: message_start\ndata: {"type":"message_start","message":{"id":"msg_03","type":"message","role":"assistant","model":"m","content":[],"stop_reason":null,"usage":{"input_tokens":30,"output_tokens":1}}}\n\n'
    printf 'event: content_block_start\ndata: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}\n\n'
    printf 'event: content_block_delta\ndata: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"PARENT_DONE_MARKER"}}\n\n'
    printf 'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n'
    printf 'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"end_turn","stop_sequence":null},"usage":{"output_tokens":12}}\n\n'
    printf 'event: message_stop\ndata: {"type":"message_stop"}\n\n'
} > "$T/done.sse"

"$SERVER" "$T/port" "$T/log" 120 "at:/v1/models=status:404:-" \
    "sse:$T/spawn.sse" "sse:$T/inspect.sse" "sse:$T/done.sse" "sse:$S/text.sse" &
spid=$!
i=0
while [ ! -s "$T/port" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "server"; sleep 0.05; done
port=$(cat "$T/port")
cat > "$T/models.json" <<EOM
{"providers":{"fake":{"baseUrl":"http://127.0.0.1:$port","api":"anthropic-messages","apiKey":"\$FAKE_API_KEY","models":[
  {"id":"m","contextWindow":200000},{"id":"alt","contextWindow":200000}]}}}
EOM
export FAKE_API_KEY=pic-portal-fake
"$PIC" settings defaultModel fake/m > /dev/null
"$PIC" settings cacheRetention none > /dev/null
"$PIC" harnesses add fake-acp -- "$FAKE_ACP" --modes > /dev/null

screen() { perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$1" | grep -v '^\s*$' | tail -20; }
drive() {
    name=$1
    shift
    "$DRIVE" "$T/$name.tx" 120 34 "$PIC" --tui-mode fullscreen --db "$T/$name.j" --workspace "$T/ws" "$@" || fail "$name: $(screen "$T/$name.tx")"
}

# 1. pic --harness fake-acp: calm Portal Mode launch (default allow mode: does not block on permissions),
#    active model in footer, progressive tool_call_update, live streaming, Esc cancel & hint, /back
drive cli_harness --harness fake-acp <<'EOF1'
expect portal
expect subharness fake-acp/
expect (allow)
expect opus
send progressive-tool\r
expect Read src/acp_wire.h (1 - 20)
expect PROGRESSIVE_TOOL_OK
send stream\r
expect Inspect code
expect Hello from fake-acp!
expect 6.0%/200k
send ask-perm\r
expect PERM:selected:allow-once
expect opus · medium · idle
send slow-cancel\r
expect STARTING
expect Working
send \x1b
expect Cancelled turn
send \x1b
expect ctrl+d twice to exit
send /back\r
expect pic fake/m
send \x04\x04
EOF1
plain_cli=$(perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/cli_harness.tx")
if printf '%s' "$plain_cli" | grep -q 'PORTAL'; then
    fail "cli_harness: duplicate uppercase PORTAL banner still rendered"
fi
if printf '%s' "$plain_cli" | grep -q 'Task: Portal ('; then
    fail "cli_harness: boilerplate Task: Portal (...) still rendered"
fi
if printf '%s' "$plain_cli" | grep -q 'Live interactive ACP session ready'; then
    fail "cli_harness: boilerplate Live interactive ACP session ready still rendered"
fi
if printf '%s' "$plain_cli" | grep -qE '✓ tool([[:space:]]|$)'; then
    fail "cli_harness: rendered placeholder '✓ tool' instead of resolved tool title"
fi
"$PIC" --db "$T/cli_harness.j" --workspace "$T/ws" agents list --json | grep -q '"title":"progressive-tool"' ||
    fail "cli_harness: portal session was not auto-titled from first prompt"

# 1b. Explicit --permission-mode ask-all --harness fake-acp: inline [a]/[A]/[d] permission prompt works!
drive cli_harness_ask --permission-mode ask-all --harness fake-acp <<'EOF1B'
expect portal
expect (ask-user)
send ask-perm\r
expect Permission required: Edit file
send a
expect PERM:selected:allow-once
send \x04\x04
EOF1B
printf 'PASS: pic --harness launches calm Portal Mode (allow by default, explicit ask-all inline permission, model footer, progressive tool titles, auto-title, Esc, /back)\n'

# The regular model chooser lists saved portals, and opening one leaves the parent model alone.
drive chooser_portal <<'EOFCHOOSER'
expect pic fake/m
send /model\r
expect Portals
expect Open fake-acp portal
send fake-acp
expect enter: open fake-acp in Portal Mode
send \r
expect subharness fake-acp/
expect opus
send /back\r
expect pic fake/m
send \x04\x04
EOFCHOOSER
"$PIC" settings defaultModel | grep -q 'fake/m' || fail "chooser_portal: defaultModel changed"
printf 'PASS: the model chooser opens a saved portal without changing the parent model\n'

# 2. /portal fake-acp: queue while running, /interrupt steer, Ctrl+B return, and typo /portal leaves zero ghost rows
drive slash_portal <<'EOF2'
expect pic fake/m
send /portal nonexistent-typo\r
expect no subagent or harness matching 'nonexistent-typo'
send /portal fake-acp\r
expect portal
expect subharness fake-acp/
send slow-steer\r
expect Analyze repo
send queued followup\r
expect Queued: queued followup
send /interrupt urgent fix\r
expect Echo: urgent fix
send \x02
expect pic fake/m
send \x04\x04
EOF2
if "$PIC" --db "$T/slash_portal.j" --workspace "$T/ws" agents list --json | grep -q 'nonexistent-typo'; then
    fail "slash_portal: typo /portal left a ghost row in pic agents list"
fi
drive typo_harness --harness nonexistent-typo <<'EOF2B'
expect no harness is saved as nonexistent-typo
send \x04\x04
EOF2B
if "$PIC" --db "$T/typo_harness.j" --workspace "$T/ws" agents list --json | grep -q 'nonexistent-typo'; then
    fail "typo_harness: pic --harness nonexistent-typo left a ghost row in pic agents list"
fi
printf 'PASS: /portal queues prompts, interrupts via /interrupt, Ctrl+B returns cleanly, and typo /portal & --harness leave zero ghost rows\n'

# 3. Live HUD strip above editor, Ctrl+G jump straight into waiting permission portal, inline deny, HUD auto-collapse
drive hud_ctrl_g <<'EOF3'
expect pic fake/m
send /portal fake-acp ask-user\r
expect portal
send ask-perm-slow\r
expect Permission required: Deploy change
send \x02
expect pic fake/m
expect subharness
expect Permission: Deploy change
send \x07
expect portal
expect Permission required: Deploy change
send d
expect Permission denied
expect PERM_RESULT:selected:reject-once
send \x02
expect pic fake/m
send \x04\x04
EOF3
printf 'PASS: live HUD appears above editor, Ctrl+G jumps straight to permission portal, and HUD settles cleanly\n'

# 4. Compact agent_inspect card (no raw JSON wall), spacious multi-row /agents panel, Enter -> Portal Mode,
#    /portal <suffix> hydration, and Esc exiting an idle non-standalone portal cleanly
drive hud_agents <<'EOF4'
expect pic fake/m
send launch workers\r
expect PARENT_DONE_MARKER
send /agents\r
expect Subagents
expect fake-acp/worker-a
expect fake-acp/worker-b
expect enter: portal
send \r
expect portal
expect fake-acp/
send \x02
expect PARENT_DONE_MARKER
send /portal worker-b\r
expect hello two
expect portal
expect fake-acp/worker-b
send \x1b
expect PARENT_DONE_MARKER
send \x04\x04
EOF4
plain_hud=$(perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/hud_agents.tx")
printf '%s' "$plain_hud" | grep -q 'ctrl+o to expand' || fail "hud_agents: agent_inspect compact card missing ctrl+o hint"
if printf '%s' "$plain_hud" | grep -q '"outputPreview"'; then
    fail "hud_agents: agent_inspect dumped raw JSON into main transcript"
fi
printf 'PASS: compact agent_inspect card, multi-row /agents, Enter -> Portal, /portal suffix, and Esc exit work\n'

# 5. pic tui --harness fake-acp (flag after subcommand) + / menu Esc dismissal inside Portal Mode
drive tui_subcmd_harness tui --harness fake-acp <<'EOF5'
expect portal
expect subharness fake-acp/
send /po
expect /portal
send \x1b
sleep 150
send \x15
send /hotkeys\r
expect tui.altScreen.bottom
send /back\r
expect pic fake/m
send \x04\x04
EOF5
printf 'PASS: pic tui --harness works and / menu Esc + full /hotkeys stay isolated in Portal Mode\n'

# 6. Live Portal Mode /model, /thinking, /permissions controls (picker, direct switch, footer updates, live enforcement)
drive live_controls --harness fake-acp <<'EOF6'
expect portal
expect (allow)
expect opus · medium · idle
send /model\r
expect Select a model
expect fake-acp
expect opus
expect sonnet
send \x1b
sleep 100
send /model sonnet\r
expect model: sonnet
expect sonnet · medium · idle
send /thinking\r
expect thinking: medium · available: low, medium, high
send /thinking high\r
expect thinking: high
expect sonnet · high · idle
send /permissions\r
expect permissions: allow
send /permissions ask\r
expect permissions: ask-user
expect (ask-user)
send ask-perm\r
expect Permission required: Edit file
send a
expect PERM:selected:allow-once
expect sonnet · high · idle
send /model aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r
expect model name too long
send /permissions read-only\r
expect permissions: read-only
expect (read-only)
send ask-perm\r
expect PERM:cancelled
expect idle
send /permissions allow\r
expect permissions: allow
expect (allow)
send ask-perm\r
expect PERM:selected:allow-once
expect idle
send \x04\x04
EOF6
printf 'PASS: live Portal Mode /model, /thinking, and /permissions switch cleanly and enforce immediately\n'

# 7. Permission precedence bug fix: mid-session /permissions overrides startup --permission-mode for /portal spawns
drive perm_override --permission-mode read-only <<'EOF7'
expect pic fake/m
send hello parent\r
expect Hello
send /permissions allow\r
expect permission mode allow
send /portal fake-acp\r
expect portal
expect (allow)
send ask-perm\r
expect PERM:selected:allow-once
send /back\r
expect pic fake/m
send \x04\x04
EOF7
printf 'PASS: /permissions overrides startup --permission-mode for subsequent /portal spawns\n'

# 8. /portal pic inherits parent's active --model and advertises multiple selectable models in /model picker
drive portal_pic_model --model fake/alt <<'EOF8'
expect pic fake/alt
send /portal pic\r
expect portal
expect fake/alt
send /model\r
expect Select a model
expect fake/alt
expect fake/m
send \x1b
sleep 100
send /back\r
expect pic fake/alt
send \x04\x04
EOF8
printf 'PASS: /portal pic inherits parent active --model and advertises selectable models in /model picker\n'

# 9. Clean pic --harness startup (no parent banner), local /help, /cancel when idle, and /auth + Esc in Portal Mode
drive portal_local_cmds --harness fake-acp <<'EOF9'
expect portal
expect subharness fake-acp/
send /ca
expect /cancel
send \x1b
sleep 100
send \x15
send /help\r
expect Portal Mode commands:
expect alt+p, ctrl+p to cycle
expect shift+tab to cycle
expect /cancel, /stop
send /cancel\r
expect nothing running
send /auth\r
expect Auth
send \x1b
sleep 100
send /permissions\r
expect permissions: allow
send \x04\x04
EOF9
plain_local=$(perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/portal_local_cmds.tx")
if printf '%s' "$plain_local" | grep -q 'pic fake/m'; then
    fail "portal_local_cmds: pic --harness printed parent banner 'pic fake/m'"
fi
if printf '%s' "$plain_local" | grep -q 'Echo: /help'; then
    fail "portal_local_cmds: /help was sent to harness instead of handled locally"
fi
printf 'PASS: pic --harness suppresses parent banner; /help, /cancel, and /auth + Esc work locally in Portal Mode\n'

# 10. Portal-scoped model picker (Alt+P and bare /model), Ctrl+P / Ctrl+N model cycling, Shift+Tab effort cycling,
#     header+footer display, and complete isolation from parent session model & defaultModel
drive portal_picker_keys --model fake/m <<'EOF10'
expect pic fake/m
send /portal fake-acp\r
expect fake-acp · opus (medium)
expect opus · medium · idle
send \ep
expect Select a model
expect fake-acp
expect enter: switch
send son
expect sonnet
send \r
expect model: sonnet
expect sonnet · medium · idle
send /model\r
expect Select a model
expect ✓ sonnet
send op
expect opus
send \r
expect model: opus
expect opus · medium · idle
send \x10
expect model: sonnet
expect sonnet · medium · idle
send \x0e
expect model: opus
expect opus · medium · idle
send \e[Z
expect thinking: high
expect opus · high · idle
send \e[Z
expect thinking: low
expect opus · low · idle
send /back\r
expect pic fake/m
send \x04\x04
EOF10
plain_pk=$(perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/portal_picker_keys.tx")
if printf '%s' "$plain_pk" | grep -q 'Add an endpoint'; then
    fail "portal_picker_keys: portal model picker leaked parent endpoint actions"
fi
if printf '%s' "$plain_pk" | grep -q 'prices are \$ per million'; then
    fail "portal_picker_keys: portal model picker leaked parent price hints"
fi
[ "$("$PIC" --db "$T/portal_picker_keys.j" --workspace "$T/ws" settings defaultModel)" = fake/m ] ||
    fail "portal_picker_keys: portal model switch mutated parent defaultModel"
printf 'PASS: Portal Mode Alt+P / /model picker, Ctrl+P/Ctrl+N, and Shift+Tab switch portal only without touching parent\n'

# 11. Rebound app.model.select = ctrl+l opens the portal model picker and updates Portal /help
mkdir -p "$T/home_ctrll/.pic"
printf '{"app.model.select":"ctrl+l"}\n' > "$T/home_ctrll/.pic/keybindings.json"
HOME="$T/home_ctrll" "$PIC" settings defaultModel fake/m > /dev/null
HOME="$T/home_ctrll" "$PIC" settings cacheRetention none > /dev/null
HOME="$T/home_ctrll" "$PIC" harnesses add fake-acp -- "$FAKE_ACP" --modes > /dev/null
(
HOME="$T/home_ctrll" drive portal_ctrl_l --model fake/m <<'EOF11'
expect pic fake/m
send /portal fake-acp\r
expect opus · medium · idle
send /help\r
expect ctrl+l, ctrl+p to cycle
send \x0c
expect Select a model
expect fake-acp
send son
send \r
expect model: sonnet
expect sonnet · medium · idle
send /back\r
expect pic fake/m
send \x04\x04
EOF11
)
printf 'PASS: rebound Ctrl+L opens portal model picker and reflects in Portal /help\n'

# 12. Harness advertising no selectable models or efforts shows clean notices and never opens parent picker
"$PIC" harnesses add fake-acp-plain -- "$FAKE_ACP" > /dev/null
drive portal_no_models --model fake/m <<'EOF12'
expect pic fake/m
send /portal fake-acp-plain\r
expect subharness fake-acp-plain/
send \ep
expect harness lists no selectable models
send /model\r
expect harness lists no selectable models
send \x10
expect harness lists no selectable models
send \e[Z
expect harness lists no selectable levels
send /back\r
expect pic fake/m
send \x04\x04
EOF12
plain_nm=$(perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/portal_no_models.tx")
if printf '%s' "$plain_nm" | grep -q 'Select a model'; then
    fail "portal_no_models: opened parent model picker when harness listed no selectable models"
fi
printf 'PASS: harness with empty availableModels/availableEfforts shows clean notices without opening parent picker\n'

# 13. Portal Mode: pasting images (Ctrl+V & bracketed file path) reaches the portaled ACP harness,
#     and an agy-style harness switches cleanly from read-only to allow.
PNG_B64='iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg=='
printf '%s' "$PNG_B64" | base64 -d > "$T/dot.png" 2>/dev/null || printf '%s' "$PNG_B64" | base64 -D > "$T/dot.png"
"$PIC" harnesses add fake-agy -- "$FAKE_ACP" --modes-agy > /dev/null
(
    export PIC_CLIPBOARD_IMAGE_FILE="$T/dot.png"
    drive portal_img_and_allow --model fake/m <<EOS13
expect pic fake/m
send /portal fake-agy read-only\r
expect subharness fake-agy/
expect (read-only)
send /permissions allow\r
expect permissions: allow
expect (allow)
send look \x16
expect [image #1]
send \r
expect IMAGE_SEEN:image/png:look [image #1]
send drag \e[200~$T/dot.png\e[201~
expect [image #1]
send \r
expect IMAGE_SEEN:image/png:drag [image #1]
send /back\r
expect pic fake/m
send \x04\x04
EOS13
)
printf 'PASS: Portal Mode pastes images (Ctrl+V and path paste) to ACP harness and switches agy-style read-only -> allow\n'

# 14. /portal HARNESS spawns a fresh live portal even when exactly one prior <harness>/<slug> row
#     exists in the journal (a prefix match must never hijack a known harness name), while /portal <slug>
#     still opens that existing row.
SQL=${SQLITE3:-sqlite3}
drive portal_harness_first --model fake/m <<'EOF14A'
expect pic fake/m
send /portal fake-acp\r
expect subharness fake-acp/
send first portal turn\r
expect Echo: first portal turn
send /back\r
expect pic fake/m
send \x04\x04
EOF14A
old_id=$("$SQL" "$T/portal_harness_first.j" "SELECT id FROM pic_subagent")
[ -n "$old_id" ] || fail "portal_harness_first: no initial subagent row"
old_slug=${old_id#*/}
# Mark the prior row failed (matching a dead historical session) and reopen the same journal:
# /portal fake-acp must spawn a second live portal rather than opening old_id by prefix, and
# /portal <old_slug> must still open old_id.
"$SQL" "$T/portal_harness_first.j" "UPDATE pic_subagent SET state = 'failed', error = 'timed out' WHERE id = '$old_id'"
drive portal_harness_first --model fake/m <<EOF14B
expect pic fake/m
send /portal fake-acp\r
expect subharness fake-acp/
send fresh portal works\r
expect Echo: fresh portal works
send /back\r
expect pic fake/m
send /portal $old_slug\r
expect Echo: first portal turn
expect subharness $old_id
send /back\r
expect pic fake/m
send \x04\x04
EOF14B
n_ids=$("$SQL" "$T/portal_harness_first.j" "SELECT count(DISTINCT id) FROM pic_subagent WHERE harness = 'fake-acp'")
[ "$n_ids" = 2 ] || fail "portal_harness_first: expected 2 distinct fake-acp portals, got '$n_ids'"
printf 'PASS: /portal HARNESS spawns a fresh live portal even with one prior <harness>/<slug> row\n'

# 15. Portal Mode quota display: live _claude/rateLimit windows appear in the portal footer (remaining % + reset time)
#     and in /auth under portals, persist in pic harnesses list, and show immediately in a fresh portal before any turn.
drive portal_quota_live --harness fake-acp <<'EOF15A'
expect portal
expect subharness fake-acp/
send quota-update\r
expect QUOTA_UPDATE_OK
expect 5h: 72% left (resets
expect 7d: 6% left (resets
send /auth\r
expect Auth
expect portals
expect fake-acp
expect 7d: 6% left (resets
send \x1b
sleep 100
send \x04\x04
EOF15A
hlist=$("$PIC" harnesses list)
printf '%s' "$hlist" | grep -q 'quota:.*5h 72%.*7d 6%' || fail "portal_quota: pic harnesses list missing quota: $hlist"
hjson=$("$PIC" harnesses list --json)
printf '%s' "$hjson" | grep -q '"quotaWindows"' || fail "portal_quota: pic harnesses list --json missing quotaWindows"
drive portal_quota_persist --harness fake-acp <<'EOF15B'
expect portal
expect subharness fake-acp/
expect 5h: 72% left (resets
expect 7d: 6% left (resets
send \x04\x04
EOF15B
printf 'PASS: Portal Mode displays live ACP quota left and reset time, surfaces it in /auth and pic harnesses list, and persists across new portals\n'

# 16. Resuming & continuing a portal across pic exits via pic -c, pic --portal ID, and /resume picker.
"$PIC" harnesses add fake-acp-res -- "$FAKE_ACP" --modes --resume > /dev/null
drive portal_resume_flow --harness fake-acp-res <<'EOF16A'
expect portal
expect subharness fake-acp-res/
send first before exit\r
expect Echo: first before exit
send \x04\x04
EOF16A
res_id=$("$SQL" "$T/portal_resume_flow.j" "SELECT id FROM pic_subagent WHERE harness = 'fake-acp-res' LIMIT 1")
[ -n "$res_id" ] || fail "portal_resume_flow: no subagent row created"
res_slug=${res_id#*/}

# 16b. pic -c resumes the newest portal automatically and continues the exact ACP session.
drive portal_resume_flow -c <<'EOF16B'
expect portal
expect Echo: first before exit
send which-session\r
expect SESSION:sess-acp-1
send continued via -c\r
expect Echo: continued via -c
send \x04\x04
EOF16B

# 16c. pic --portal SLUG resumes by unique suffix and preserves full prior transcript.
drive portal_resume_flow --portal "$res_slug" <<'EOF16C'
expect portal
expect Echo: first before exit
expect Echo: continued via -c
send continued via flag\r
expect Echo: continued via flag
send \x04\x04
EOF16C

# 16d. /resume picker lists the resumable portal and Enter resumes & continues it.
drive portal_resume_flow <<'EOF16D'
expect pic fake/m
send /resume\r
expect [portal · fake-acp-res]
send \r
expect portal
expect Echo: continued via flag
send continued via picker\r
expect Echo: continued via picker
send \x04\x04
EOF16D
res_turns=$("$SQL" "$T/portal_resume_flow.j" "SELECT turns FROM pic_subagent WHERE id = '$res_id'")
[ "$res_turns" = 5 ] || fail "portal_resume_flow: expected 5 turns across resumes, got '$res_turns'"
printf 'PASS: portals resume and continue seamlessly via pic -c, pic --portal ID, and /resume picker\n'
