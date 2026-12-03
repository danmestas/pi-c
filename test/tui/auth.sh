#!/bin/sh
# /auth in the terminal interface, on a pseudo-terminal: every key of every provider in one list with
# what pic knows of each and which one the model uses; Enter fixes the selected row (makes a healthy
# key the provider's, opens the login for a refused one); d removes a stored key after y; a opens the
# login's providers, as /login does; m the model picker; /key and /logout with no provider open it; a model
# whose provider has no key gets a row to add one; the screen names no Alt or F-key and no key text.
# In the box over the transcript (fullscreen) and docked above the footer (regular). --no-faults
# (the release build): skipped, since the keys are stored with PIC_TEST_PASSPHRASE, which only the
# dev build reads.
set -eu
PIC=${PIC:?set PIC to the pic binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
DRIVE=${DRIVE:?set DRIVE to the pty_drive binary}
SQLITE3=${SQLITE3:-sqlite3}
if [ "${1:-}" = --no-faults ]; then
    printf 'SKIP: auth needs the dev build (PIC_TEST_PASSPHRASE)\n'
    exit 0
fi
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-tui-auth.XXXXXX")
T=$(cd "$T" && pwd -P)
spid=
cleanup() { [ -n "$spid" ] && kill "$spid" 2>/dev/null || :; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
mkdir "$T/ws" "$T/log" "$T/home"
for v in $(env | sed -nE 's/^([A-Za-z0-9_]*_(API_KEY|TOKEN))=.*/\1/p'); do unset "$v"; done
PASS="pic-tui-auth-pass-$$"
K1="pic-tui-auth-one-$$"
K2="pic-tui-auth-two-$$"
export HOME="$T/home" PIC_MODELS_FILE="$T/models.json" PIC_MODEL_CATALOG=offline PIC_PI_EXPORT=0 T PIC_TEST_PASSPHRASE="$PASS"
export PIC_NO_NATIVE_CLIPBOARD=1 PIC_NO_KEY_CHECKS=1
printf '{"type":"error","error":{"type":"billing_error","message":"Your credit balance is too low to access the Anthropic API."}}' > "$T/billing.json"
"$SERVER" "$T/port" "$T/log" 120 "status:402:$T/billing.json" &
spid=$!
i=0
while [ ! -s "$T/port" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "server"; sleep 0.05; done
cat > "$T/models.json" <<EOM
{"providers":{
 "fake":{"baseUrl":"http://127.0.0.1:$(cat "$T/port")","api":"anthropic-messages","apiKey":"\$FAKE_API_KEY","models":[{"id":"m","contextWindow":200000},{"id":"n","contextWindow":200000}]},
 "bare":{"baseUrl":"http://127.0.0.1:$(cat "$T/port")","api":"anthropic-messages","apiKey":"\$BARE_API_KEY","models":[{"id":"b","contextWindow":200000}]}}}
EOM
printf '%s\n' "$K1" | "$PIC" --db "$T/j" --workspace "$T/ws" login fake > /dev/null 2> "$T/login.err" || fail "login: $(cat "$T/login.err")"
printf '%s\n' "$K2" | "$PIC" --db "$T/j" --workspace "$T/ws" auth login fake --api-key --as second > /dev/null 2> "$T/login.err" ||
    fail "login --as: $(cat "$T/login.err")"
screen() { perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\e\][^\a\e]*(\a|\e\\)//g; s/\r//g' "$1" | grep -v '^\s*$' | tail -20; }
drive() { # NAME MODE ARGS...: pic on a pseudo-terminal, the script on stdin
    name=$1
    mode=$2
    shift 2
    "$DRIVE" "$T/$name.tx" 100 30 "$PIC" --tui-mode "$mode" --db "$T/j" --workspace "$T/ws" "$@" || fail "$name: $(screen "$T/$name.tx")"
}
active() { "$SQLITE3" "$HOME/.pic/pic.sqlite" "SELECT coalesce((SELECT value FROM picu_setting WHERE key = 'activeKey:fake'), '-')"; }

# The list, the model's key marked, and Enter on another healthy key makes it the provider's.
drive list regular --model fake/m <<'EOF'
expect pic fake/m
send /auth\r
expect Auth
expect model fake/m · key default · store not opened yet
expect default*  ← this model
expect second
expect enter: fix · a: add · b: models for a key · e: expiry
send \e[B
expect enter: use this key
send \r
expect fake's requests use "second" from the next one
send \e
wait 200
send \x04\x04
EOF
[ "$(active)" = second ] || fail "enter: not the active key: $(active)"
printf 'PASS: /auth lists every key, marks the model'"'"'s, and Enter makes another the provider'"'"'s\n'

# b gives a key a family of models: the rule is saved, the row says so, and the model picker's key
# column names the key each model uses.
drive bind regular --model fake/m <<'EOF'
expect pic fake/m
send /auth\r
expect Auth
send \e[A
expect enter: use this key · b: models for this key
send b
expect Models for "default": fake/_
send n*
expect fake/n*_
send \r
expect For fake/n* by rule
expect fake/n* uses "default" from the next request
send \e
wait 200
send /model\r
expect by rule
send \e
wait 200
send \x04\x04
EOF
[ "$("$SQLITE3" "$HOME/.pic/pic.sqlite" "SELECT value FROM picu_setting WHERE key = 'keyFor:fake/n*'")" = default ] ||
    fail "bind: the rule was not saved"
grep -aq 'default by rule' "$T/bind.tx" || fail "bind: the picker's key column: $(screen "$T/bind.tx")"
printf 'PASS: b gives a key a family of models, and the model picker names each model'"'"'s key\n'

# A refused key: red, its reason whole, and Enter opens its login under its label.
"$SQLITE3" "$HOME/.pic/pic.sqlite" "INSERT OR REPLACE INTO picu_credential_health(name, state, reason, status, checked_ms)
    VALUES('fake:second', 'credit', 'Your credit balance is too low to access the Anthropic API.', 402, $(date +%s)000)"
drive refused fullscreen --model fake/m <<'EOF'
expect pic fake/m
send /auth\r
expect Auth
expect ! out of credit
expect Your credit balance is too low
expect enter: replace this key
send \r
expect API key "second" for fake:
send \e
wait 200
send \x04\x04
EOF
printf 'PASS: a refused key says why, and Enter opens its login under its label\n'

# d then y removes a stored key; any other key keeps it.
drive remove regular --model fake/m <<'EOF'
expect pic fake/m
send /key\r
expect Auth
send \e[A
send d
expect Remove fake's "default"? y: remove · any other key: keep
send n
wait 200
send d
expect Remove fake's "default"?
send y
expect Removed fake's "default".
send \e
wait 200
send \x04\x04
EOF
n=$("$SQLITE3" "$HOME/.pic/pic.sqlite" "SELECT count(*) FROM picu_credential WHERE name = 'fake'")
[ "$n" = 0 ] || fail "remove: the key is still stored"
printf 'PASS: d asks, y removes a stored key, any other key keeps it\n'

# An expiry: past is red with its date and source, and e records a new one.
"$PIC" --db "$T/j" --workspace "$T/ws" auth expires fake:second 2020-01-01 > /dev/null 2> "$T/exp.err" || fail "expires: $(cat "$T/exp.err")"
drive expiry regular --model fake/m <<'EOF'
expect pic fake/m
send /auth\r
expect Auth
expect ! expired 01 Jan (recorded)
send e
expect expires: _
send 30d\r
expect expires in 30 days
expect The expiry of "second" is recorded.
send \e
wait 200
send \x04\x04
EOF
printf 'PASS: an expired key says so with its date and source, and e records a new expiry\n'

# A model whose provider has no key: a row to add one; a, m, /login and /logout open what they say.
drive nokey regular --model bare/b <<'EOF'
expect pic bare/b
send /auth\r
expect Auth
expect none  ← this model
expect enter: add a key or sign in
send \r
expect API key for bare:
send \e
wait 300
send /logout\r
expect d removes the selected key or sign-in
send m
expect Select a model
send \e
wait 200
send /auth\r
expect Auth
send a
expect Log in
send \e
wait 200
send /login\r
expect Log in
send \e
wait 200
send \x04\x04
EOF
printf 'PASS: a keyless provider has a row to add one; a, m, /login and /logout open what they say\n'

# c with the offline setting on says so, instead of claiming every key is being checked.
"$SQLITE3" "$HOME/.pic/pic.sqlite" "INSERT OR REPLACE INTO picu_setting(key, value, updated_ms) VALUES('offline', 'true', 1)"
drive offline regular --model fake/m <<'EOF3'
expect pic fake/m
send /auth\r
expect Auth
send c
expect Offline is on, so checks are off
send \e
wait 200
send \x04\x04
EOF3
! grep -aq 'Checking every key' "$T/offline.tx" || fail "offline: c claimed to check every key"
"$SQLITE3" "$HOME/.pic/pic.sqlite" "DELETE FROM picu_setting WHERE key = 'offline'"
printf 'PASS: /auth c says offline is on and checks are off\n'

# Direction B inline quota meters, detail drawer reset times, and u budget cap keybinding.
now_ms=$(($(date +%s) * 1000))
reset_ms=$((now_ms + 7200000))
"$SQLITE3" "$HOME/.pic/pic.sqlite" "INSERT OR REPLACE INTO picu_credential_health(name, state, status, checked_ms, valid_ms, windows_json)
    VALUES('fake:second', 'ok', 200, $now_ms, $now_ms, '[{\"label\":\"5h\",\"used_pct\":28.0,\"remaining\":null,\"limit\":null,\"unit\":\"pct\",\"reset_ms\":$reset_ms,\"observed_ms\":$now_ms,\"source\":\"header\"}]')"
drive quota regular --model fake/m <<'EOFQ'
expect pic fake/m
send /auth\r
expect Auth
expect 5h 
expect 72%
expect 5h: 72% left
send u
expect budget: _
send 50 monthly\r
expect cap 
expect $0.00/$50.00 monthly cap.
expect Budget cap for "second" set to $50.00 monthly.
send u
expect budget: _
send none\r
expect Budget cap cleared for "second".
send \e
wait 200
send \x04\x04
EOFQ
printf 'PASS: /auth shows inline quota meters, detail drawer reset times, and u sets/clears budget caps\n'

for f in "$T"/*.tx; do
    ! grep -aqiE 'alt\+|f2' "$f" || fail "$(basename "$f"): the screen names an Alt or F-key: $(grep -aioE '.{20}(alt\+|f2).{20}' "$f" | head -2)"
    ! grep -aqF -e "$K1" -e "$K2" "$f" || fail "$(basename "$f"): a key reached the screen"
done
printf 'PASS: no Alt or F-key and no key text on any screen\n'

# A saved endpoint's key is listed with the rest, under the endpoint's name.
mkdir "$T/elog"
printf '{"object":"list","data":[{"id":"gpt-x","object":"model"}]}' > "$T/elist.json"
"$SERVER" "$T/eport" "$T/elog" 60 "status:200:$T/elist.json" &
epid=$!
i=0
while [ ! -s "$T/eport" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "endpoint server"; sleep 0.05; done
printf 'pic-tui-auth-proxy-%s\n' "$$" | "$PIC" --db "$T/j" --workspace "$T/ws" endpoints add proxy "http://127.0.0.1:$(cat "$T/eport")/v1" --key > /dev/null 2> "$T/ep.err" ||
    fail "endpoints add: $(cat "$T/ep.err")"
kill "$epid" 2> /dev/null || :
drive endpoint regular --model fake/m <<'EOF2'
expect pic fake/m
send /auth\r
expect Auth
expect proxy
expect default*
send \e
wait 200
send \x04\x04
EOF2
grep -aq 'pic-tui-auth-proxy' "$T/endpoint.tx" && fail "endpoint: the endpoint's key reached the screen"
printf 'PASS: /auth lists a saved endpoint'"'"'s key under its name\n'

# Valet and CLIProxyAPI status rows, rolling quota meters, warnings, and selected-row detail drawer in /auth.
"$PIC" --db "$T/j" --workspace "$T/ws" endpoints remove proxy > /dev/null
now_ms=$(($(date +%s) * 1000))
reset_ms=$((now_ms + 7200000))
due_ms=$((now_ms + 5400000))
"$SQLITE3" "$HOME/.pic/pic.sqlite" <<SQL
INSERT INTO picu_endpoint(name, url, api, models, added_ms, fetched_ms, mgmt_kind, status_ms, status_json)
VALUES(
  'valet', 'http://127.0.0.1:18080/v1', 'openai-completions',
  '[{"id":"openrouter-auto","owned_by":"openrouter","apis":["anthropic-messages"]}]',
  $now_ms, $now_ms, 'valet', $now_ms,
  '{"object":"valet.status","reachable":true,"error":null,"ledger":{"valid":true,"schema":12,"maintenance":"recent","heartbeat_age_s":15,"needs_attention":1},"grants":[{"alias":"openrouter-auto","upstream_model":"openrouter/auto","provider":"openrouter","apis":["anthropic-messages","openai-completions"],"kind":"api_key","family":1,"generation":0,"epochs":{"connection":1,"family":1,"grant":1},"enabled":true,"retired":false,"quarantined":false,"due_ms":0,"last_outcome":"ok","notices":[],"windows":[{"name":"5h","used_pct":12.5,"remaining":875,"limit":1000,"reset_ms":$reset_ms}]},{"alias":"claude oauth","upstream_model":"anthropic/claude-sonnet-5","provider":"anthropic","apis":["anthropic-messages"],"kind":"oauth","family":2,"generation":1,"epochs":{"connection":2,"family":2,"grant":3},"enabled":true,"retired":false,"quarantined":true,"due_ms":$due_ms,"last_outcome":"invalid_grant","notices":["\u001b]52;c;YWJj\u0007invalid_grant"],"windows":[]}]}'
);
INSERT INTO picu_endpoint(name, url, api, models, added_ms, fetched_ms, mgmt_kind, status_ms, status_json)
VALUES(
  'cliproxy', 'http://127.0.0.1:18317/v1', 'openai-completions',
  '[{"id":"gpt-x","owned_by":"openai"}]',
  $now_ms, $now_ms, 'cliproxy', $now_ms,
  '{"object":"cliproxy.status","reachable":true,"error":null,"accounts":[{"provider":"claude","type":"claude","label":"claude-ok","status":"active","disabled":false,"unavailable":false},{"provider":"claude","type":"claude","label":"claude-off","status":"disabled","disabled":true,"unavailable":false},{"provider":"codex","type":"codex","label":"codex-bad","status":"error","disabled":false,"unavailable":true}]}'
);
SQL
drive valet_tui regular --model valet/openrouter-auto <<'EOFV'
expect pic valet/openrouter-auto
send /auth\r
expect Auth
expect via Valet
expect valid s12 · maint recent
expect openrouter-auto
expect 88%
expect claude oauth
expect ! quarantined · ! invalid_grant
expect Upstream openrouter/auto
expect family 1 gen 0 epochs
expect 1/1/1
expect 5h: 88% left
send \e[B
expect Upstream anthropic/claude-sonnet-5
expect family 2 gen 1 epochs 2/2/3
expect notices: invalid_grant
send d
expect Managed endpoint status is read-only; pic endpoints remove
send b
expect rules apply to local keys
send e
expect expiry applies to local keys
send u
expect budgets apply to local keys
send \e[B
send \e[B
expect CLIProxyAPI
expect 1 active / 3 total · ! 2 degraded
send \e[B
expect claude-ok
send \e[B
expect claude-off
expect ! disabled
send \e[B
expect codex-bad
expect ! error · unavailable
send \e
wait 200
send \x04\x04
EOFV
grep -aq '52;c;YWJj' "$T/valet_tui.tx" && fail "valet_tui: OSC 52 payload reached the terminal"
printf 'PASS: /auth shows Valet grants/meters/notices/detail drawer, read-only guards, and CLIProxyAPI degraded accounts\n'

# Custom saved endpoint without mgmt_kind status rows: /auth row shows URL, model count, and wire API.
"$SQLITE3" "$HOME/.pic/pic.sqlite" <<SQL
INSERT INTO picu_endpoint(name, url, api, models, added_ms, fetched_ms)
VALUES(
  'myproxy', 'http://127.0.0.1:19999/v1', 'anthropic-messages',
  '[{"id":"m1","owned_by":"p"},{"id":"m2","owned_by":"p"}]',
  $now_ms, $now_ms
);
SQL
printf '%s\n' "sk-myproxy-test-key" | "$PIC" --db "$T/j" --workspace "$T/ws" auth login myproxy --api-key > /dev/null 2> "$T/myproxy.err" ||
    fail "auth login myproxy: $(cat "$T/myproxy.err")"
drive custom_ep regular --model myproxy/m1 <<'EOFC'
expect pic myproxy/m1
send /auth\r
expect Auth
expect For myproxy's models (http://127.0.0.1:19999/v1, 2 models, anthropic-messages).
send \e
wait 200
send \x04\x04
EOFC
printf 'PASS: /auth shows URL, model count, and wire API for custom saved endpoints without managed status rows\n'
