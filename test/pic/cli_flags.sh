#!/bin/sh
# End-to-end tests for Pi CLI flag parity (#130):
# --offline / PI_OFFLINE, --name / -n, --approve / -a / --no-approve / -na,
# --no-skills / -ns / --skill, --no-prompt-templates / -np / --prompt-template,
# --no-context-files / -nc, --no-themes, --models, --fork, --provider,
# --list-models [FILTER], --verbose / quietStartup, TUI child forwarding, and
# verification that per-run overrides never mutate ~/.pic/pic.sqlite.
set -eu
PIC=${PIC:?set PIC to the pic binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
DRIVE=${DRIVE:-}
SQL=${SQLITE3:-sqlite3}
here=$(cd "$(dirname "$0")" && pwd)
S=$here/streams
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-cliflags.XXXXXX")
T=$(cd "$T" && pwd -P)
export HOME="$T/home"
mkdir -p "$HOME"
spid=
cleanup() {
    [ -n "$spid" ] && kill "$spid" 2>/dev/null || :
    rm -rf -- "$T"
}
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
export ANTHROPIC_API_KEY=pic-cliflags-test-key PIC_PI_EXPORT=0 PIC_MODEL_CATALOG=offline
unset PI_OFFLINE || true
"$PIC" settings cacheRetention none > /dev/null

n=0
serve() {
    [ -n "$spid" ] && kill "$spid" 2>/dev/null || :
    n=$((n + 1))
    mkdir -p "$T/log$n" "$T/ws$n"
    DB="$T/j$n.sqlite"
    WS="$T/ws$n"
    LOG="$T/log$n"
    "$SERVER" "$T/port$n" "$LOG" 120 "$@" &
    spid=$!
    i=0
    while [ ! -s "$T/port$n" ]; do
        i=$((i + 1))
        [ "$i" -lt 600 ] || fail "server did not start"
        sleep 0.05
    done
    port=$(cat "$T/port$n")
    cat > "$T/models$n.json" <<JSON
{"providers":{"va":{"baseUrl":"http://127.0.0.1:$port","api":"anthropic-messages","apiKey":"\$ANTHROPIC_API_KEY","models":[{"id":"see","name":"See Model"},{"id":"one","name":"Alpha One"},{"id":"two","name":"Beta Two"},{"id":"three","name":"Gamma Three"}]}}}
JSON
    export PIC_MODELS_FILE="$T/models$n.json"
}
pic() { "$PIC" --db "$DB" --workspace "$WS" --model va/see "$@"; }
has() { [ -s "$1" ] || fail "$3: request file $1 missing"; grep -qF -- "$2" "$1" || fail "$3: $(cut -c1-400 "$1")"; }
hasnt() { [ -s "$1" ] || fail "$3: request file $1 missing"; ! grep -qF -- "$2" "$1" || fail "$3"; }
plain() { perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\e\][^\a\e]*(\a|\e\\)//g; s/\r//g' "$1"; }

# ---- 1. --offline and PI_OFFLINE -------------------------------------------
"$PIC" settings offline > /dev/null 2>&1 && fail "offline setting should start unset"
"$PIC" --offline auth status --check > "$T/off.out" 2> "$T/off.err" || fail "--offline auth status"
grep -qF 'offline is on, so no key was checked' "$T/off.err" || fail "--offline did not block key check: $(cat "$T/off.err")"
"$PIC" settings offline > /dev/null 2>&1 && fail "--offline mutated ~/.pic/pic.sqlite"

for v in 1 true TRUE yes; do
    PI_OFFLINE="$v" "$PIC" auth status --check > "$T/off.out" 2> "$T/off.err" || fail "PI_OFFLINE=$v"
    grep -qF 'offline is on, so no key was checked' "$T/off.err" || fail "PI_OFFLINE=$v did not enable offline: $(cat "$T/off.err")"
done
"$PIC" settings offline > /dev/null 2>&1 && fail "PI_OFFLINE mutated ~/.pic/pic.sqlite"

for v in "" 0 false no off; do
    PI_OFFLINE="$v" "$PIC" auth status --check > "$T/off.out" 2> "$T/off.err" || fail "PI_OFFLINE=$v"
    ! grep -qF 'offline is on, so no key was checked' "$T/off.err" || fail "PI_OFFLINE=$v unexpectedly enabled offline"
done

# web_fetch tool refuses under --offline and PI_OFFLINE=1 without mutating DB
sed -e 's|"name":"write"|"name":"web_fetch"|' \
    -e 's|{\\"path\\": \\"notes.txt\\", \\"content\\": \\"hi\\"}|{\\"url\\": \\"https://example.com\\"}|' \
    "$S/tool_use.sse" > "$T/wf.sse"
serve "sse:$T/wf.sse" "sse:$S/text.sse" "sse:$T/wf.sse" "sse:$S/text.sse"
pic --offline -p 'fetch page' < /dev/null > /dev/null 2> "$T/err" || fail "--offline web_fetch: $(cat "$T/err")"
has "$LOG/2.req" 'web_fetch: offline is on' "--offline did not block web_fetch"
PI_OFFLINE=1 pic -p 'fetch page 2' < /dev/null > /dev/null 2> "$T/err" || fail "PI_OFFLINE web_fetch: $(cat "$T/err")"
has "$LOG/4.req" 'web_fetch: offline is on' "PI_OFFLINE did not block web_fetch"
"$PIC" settings offline > /dev/null 2>&1 && fail "offline mutated DB after web_fetch"
printf 'PASS: --offline and PI_OFFLINE enable offline mode per-run without mutating pic.sqlite\n'

# ---- 2. --name / -n NAME ---------------------------------------------------
for bad in "" "   "; do
    rc=0
    "$PIC" --name "$bad" -p hi < /dev/null > /dev/null 2> "$T/err" || rc=$?
    [ "$rc" = 2 ] || fail "--name '$bad' exited $rc, want 2"
done
rc=0
"$PIC" -n > /dev/null 2> "$T/err" || rc=$?
[ "$rc" = 2 ] || fail "bare -n exited $rc, want 2"

serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
pic --name 'Print Named' -p 'hello print' < /dev/null > /dev/null 2> "$T/err" || fail "--name -p: $(cat "$T/err")"
pic sessions --json | grep -qF '"name":"Print Named"' || fail "--name -p not saved: $(pic sessions --json)"

pic -c -n 'Renamed Print' -p 'second turn' < /dev/null > /dev/null 2> "$T/err" || fail "-n -c -p: $(cat "$T/err")"
pic sessions --json | grep -qF '"name":"Renamed Print"' || fail "-n -c -p not renamed: $(pic sessions --json)"

pic --name 'Ask Named' ask 'hello ask' > /dev/null 2> "$T/err" || fail "--name ask: $(cat "$T/err")"
pic sessions --json | grep -qF '"name":"Ask Named"' || fail "--name ask not saved: $(pic sessions --json)"

pic --mode json --name 'Json Named' 'hello json' < /dev/null > "$T/json.out" 2> "$T/err" || fail "--mode json --name: $(cat "$T/err")"
grep -q '"type":"agent_end"' "$T/json.out" || fail "--mode json missing agent_end"
pic sessions --json | grep -qF '"name":"Json Named"' || fail "--mode json --name not saved: $(pic sessions --json)"

# --mode rpc --name sets sessionName immediately before any prompt
printf '{"id":"s1","type":"get_state"}\n' | pic --mode rpc --name 'Rpc Named' > "$T/rpc.out" 2> "$T/err" || fail "--mode rpc --name: $(cat "$T/err")"
grep -qF '"sessionName":"Rpc Named"' "$T/rpc.out" || fail "--mode rpc --name missing in get_state: $(cat "$T/rpc.out")"
pic sessions --json | grep -qF '"name":"Rpc Named"' || fail "--mode rpc --name not saved in journal"
printf 'PASS: --name / -n names sessions in -p, ask, --mode json, and --mode rpc\n'

# ---- 3. --approve / -a and --no-approve / -na ------------------------------
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
mkdir -p "$WS/.pic/skills/pskill" "$WS/.pic/prompts"
printf -- '---\nname: pskill\ndescription: Project skill desc\n---\nProject skill body\n' > "$WS/.pic/skills/pskill/SKILL.md"
printf 'Project prompt body $@\n' > "$WS/.pic/prompts/pprompt.md"
printf 'Project custom system.' > "$WS/.pic/SYSTEM.md"

[ "$(pic trust)" = "undecided" ] || fail "workspace should start undecided"
# Untrusted by default
pic skills | grep -q '^pskill	' && fail "untrusted workspace loaded project skill"
pic prompts | grep -q '^pprompt	' && fail "untrusted workspace loaded project prompt"
# --approve / -a enables project resources without touching DB
pic --approve skills | grep -q '^pskill	' || fail "--approve did not load project skill"
pic -a prompts | grep -q '^pprompt	' || fail "-a did not load project prompt"
pic -a -p 'hi approved' < /dev/null > /dev/null 2> "$T/err" || fail "-a -p: $(cat "$T/err")"
has "$LOG/1.req" 'Project custom system.' "-a -p did not load project SYSTEM.md"
has "$LOG/1.req" '<name>pskill</name>' "-a -p did not load project skill"
[ "$(pic trust)" = "undecided" ] || fail "--approve mutated trust state"
trows=$("$SQL" "$HOME/.pic/pic.sqlite" "SELECT count(*) FROM picu_trust")
[ "$trows" = "0" ] || fail "--approve wrote $trows rows to picu_trust"

# Last flag wins
pic --approve --no-approve skills | grep -q '^pskill	' && fail "--approve --no-approve should be untrusted"
pic --no-approve --approve skills | grep -q '^pskill	' || fail "--no-approve --approve should be trusted"
pic -a -na skills | grep -q '^pskill	' && fail "-a -na should be untrusted"
pic -na -a skills | grep -q '^pskill	' || fail "-na -a should be trusted"

# Save trusted, then --no-approve / -na suppresses project resources without touching DB
pic trust yes > /dev/null
[ "$(pic trust)" = "trusted" ] || fail "trust yes failed"
pic --no-approve skills | grep -q '^pskill	' && fail "--no-approve loaded project skill"
pic -na prompts | grep -q '^pprompt	' && fail "-na loaded project prompt"
pic -na -p 'hi unapproved' < /dev/null > /dev/null 2> "$T/err" || fail "-na -p: $(cat "$T/err")"
hasnt "$LOG/2.req" 'Project custom system.' "-na -p loaded project SYSTEM.md"
hasnt "$LOG/2.req" '<name>pskill</name>' "-na -p loaded project skill"
[ "$(pic trust)" = "trusted" ] || fail "--no-approve mutated saved trust"
printf 'PASS: --approve/-a and --no-approve/-na override trust per-run (last wins) without mutating DB\n'

# ---- 4. Resource discovery toggles & additive resource paths ---------------
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
mkdir -p "$HOME/.pic/skills/uskill" "$HOME/.pic/prompts" "$T/extra/skills/eskill" "$T/extra/prompts"
printf -- '---\nname: uskill\ndescription: User skill desc\n---\nUser skill body\n' > "$HOME/.pic/skills/uskill/SKILL.md"
printf 'User prompt body $@\n' > "$HOME/.pic/prompts/uprompt.md"
printf 'Global agents instruction.\n' > "$HOME/.pic/AGENTS.md"
printf 'Workspace agents instruction.\n' > "$WS/AGENTS.md"
printf -- '---\nname: eskill\ndescription: Explicit dir skill\n---\nExplicit dir skill body\n' > "$T/extra/skills/eskill/SKILL.md"
printf -- '---\ndescription: Explicit single file skill\n---\nSingle file skill body\n' > "$T/extra/single-skill.md"
printf 'Explicit file prompt: $1\n' > "$T/extra/efprompt.md"
printf 'Explicit dir prompt: $1\n' > "$T/extra/prompts/edprompt.md"

# Baseline: discovered resources load
pic skills | grep -q '^uskill	' || fail "baseline user skill missing"
pic prompts | grep -q '^uprompt	' || fail "baseline user prompt missing"
pic -p 'baseline' < /dev/null > /dev/null 2> "$T/err" || fail "baseline -p"
has "$LOG/1.req" 'Global agents instruction.' "baseline missing global AGENTS.md"
has "$LOG/1.req" 'Workspace agents instruction.' "baseline missing workspace AGENTS.md"
has "$LOG/1.req" '<name>uskill</name>' "baseline missing user skill"

# --no-skills / -ns, --no-prompt-templates / -np, --no-context-files / -nc
[ -z "$(pic --no-skills skills)" ] || fail "--no-skills still listed skills"
[ -z "$(pic -ns skills)" ] || fail "-ns still listed skills"
[ -z "$(pic --no-prompt-templates prompts)" ] || fail "--no-prompt-templates still listed prompts"
[ -z "$(pic -np prompts)" ] || fail "-np still listed prompts"
pic -ns -np -nc -p '/uprompt hello' < /dev/null > /dev/null 2> "$T/err" || fail "-ns -np -nc -p"
hasnt "$LOG/2.req" 'Global agents instruction.' "-nc kept global AGENTS.md"
hasnt "$LOG/2.req" 'Workspace agents instruction.' "-nc kept workspace AGENTS.md"
hasnt "$LOG/2.req" '<name>uskill</name>' "-ns kept user skill"
has "$LOG/2.req" '"/uprompt hello"' "-np still expanded /uprompt"

# Additive --skill (file + dir, repeatable) WITH --no-skills
pic --no-skills --skill "$T/extra/skills" --skill "$T/extra/single-skill.md" skills > "$T/esk.out"
! grep -q '^uskill	' "$T/esk.out" || fail "--no-skills --skill still had uskill: $(cat "$T/esk.out")"
grep -q '^eskill	' "$T/esk.out" || fail "--skill dir missing eskill: $(cat "$T/esk.out")"
grep -q '^single-skill	' "$T/esk.out" || fail "--skill file missing single-skill: $(cat "$T/esk.out")"

pic -ns --skill "$T/extra/skills/eskill" --skill "$T/extra/single-skill.md" -p '/skill:single-skill arg1' < /dev/null > /dev/null 2> "$T/err" || fail "--skill -p"
has "$LOG/3.req" '<name>eskill</name>' "--skill dir missing in system prompt"
has "$LOG/3.req" '<name>single-skill</name>' "--skill file missing in system prompt"
hasnt "$LOG/3.req" '<name>uskill</name>' "-ns leaked uskill in system prompt"
has "$LOG/3.req" 'Single file skill body' "--skill did not expand /skill:single-skill"

# Additive --prompt-template (file + dir, repeatable) WITH --no-prompt-templates
pic --no-prompt-templates --prompt-template "$T/extra/efprompt.md" --prompt-template "$T/extra/prompts" prompts > "$T/epr.out"
! grep -q '^uprompt	' "$T/epr.out" || fail "--no-prompt-templates --prompt-template leaked uprompt"
grep -q '^efprompt	' "$T/epr.out" || fail "--prompt-template file missing efprompt: $(cat "$T/epr.out")"
grep -q '^edprompt	' "$T/epr.out" || fail "--prompt-template dir missing edprompt: $(cat "$T/epr.out")"

pic -np --prompt-template "$T/extra/efprompt.md" -p '/efprompt world' < /dev/null > /dev/null 2> "$T/err" || fail "--prompt-template -p"
has "$LOG/4.req" 'Explicit file prompt: world' "--prompt-template did not expand"
pic -np --prompt-template "$T/extra/prompts" -p '/edprompt mars' < /dev/null > /dev/null 2> "$T/err" || fail "--prompt-template dir -p"
has "$LOG/5.req" 'Explicit dir prompt: mars' "--prompt-template dir did not expand"
printf 'PASS: --no-skills/-ns, --skill, --no-prompt-templates/-np, --prompt-template, --no-context-files/-nc\n'

# ---- 5. --models, --provider, --list-models, --fork ------------------------
# 5a. --models (comma-separated & repeatable) without mutating DB
"$PIC" scoped-models --set 'va/one' > /dev/null
[ "$("$PIC" scoped-models)" = "va/one" ] || fail "initial scoped-models setup"
got=$("$PIC" --models 'va/two, va/three' scoped-models | tr '\n' ' ')
[ "$got" = "va/two va/three " ] || fail "--models comma list: '$got'"
got=$("$PIC" --models 'va/two' --models 'va/three' scoped-models | tr '\n' ' ')
[ "$got" = "va/two va/three " ] || fail "--models repeatable: '$got'"
# RPC cycle_model uses --models override
printf '{"id":"c1","type":"cycle_model"}\n{"id":"c2","type":"cycle_model"}\n' | \
    "$PIC" --db "$DB" --workspace "$WS" --model va/two --models 'va/two,va/three' --mode rpc > "$T/rpc-cyc.out" 2> "$T/err" || fail "rpc --models"
grep -q '"id":"c1".*"id":"three"' "$T/rpc-cyc.out" || fail "rpc cycle 1 did not pick va/three: $(cat "$T/rpc-cyc.out")"
grep -q '"id":"c2".*"id":"two"' "$T/rpc-cyc.out" || fail "rpc cycle 2 did not wrap to va/two: $(cat "$T/rpc-cyc.out")"
# DB unchanged!
[ "$("$PIC" scoped-models)" = "va/one" ] || fail "--models mutated picu_scoped_model: $("$PIC" scoped-models)"
rc=0
"$PIC" --models ' , ' scoped-models > /dev/null 2> "$T/err" || rc=$?
[ "$rc" = 2 ] || fail "empty --models exited $rc, want 2"
printf 'PASS: --models overrides Ctrl+P / RPC cycle scope per-run without mutating DB\n'

# 5b. Top-level --provider NAME
serve "sse:$S/text.sse" "sse:$S/text.sse"
"$PIC" --db "$DB" --workspace "$WS" --provider va --model two -p 'via provider' < /dev/null > /dev/null 2> "$T/err" || fail "--provider --model: $(cat "$T/err")"
has "$LOG/1.req" '"model":"two"' "--provider va --model two did not send model two"
"$PIC" --db "$DB" --workspace "$WS" --provider va --model va/three -p 'via provider prefixed' < /dev/null > /dev/null 2> "$T/err" || fail "--provider prefixed: $(cat "$T/err")"
has "$LOG/2.req" '"model":"three"' "--provider va --model va/three did not send model three"
rc=0
"$PIC" --db "$DB" --workspace "$WS" --provider va -p 'no model' < /dev/null > /dev/null 2> "$T/err" || rc=$?
[ "$rc" = 2 ] || fail "--provider without --model exited $rc, want 2"
for badprov in "" "a/b" "open ai"; do
    rc=0
    "$PIC" --db "$DB" --workspace "$WS" --provider "$badprov" --model two -p 'x' < /dev/null > /dev/null 2> "$T/err" || rc=$?
    [ "$rc" = 2 ] || fail "--provider '$badprov' --model exited $rc, want 2"
    rc=0
    "$PIC" --db "$DB" --workspace "$WS" --provider "$badprov" --list-models > /dev/null 2> "$T/err" || rc=$?
    [ "$rc" = 2 ] || fail "--provider '$badprov' --list-models exited $rc, want 2"
done
printf 'PASS: top-level --provider resolves alongside --model and rejects invalid names\n'

# 5c. --list-models [FILTER] (and --provider filtering)
mkdir -p "$T/fresh-ws"
"$PIC" --workspace "$T/fresh-ws" --list-models > "$T/lm-all.out" 2> "$T/err" || fail "--list-models: $(cat "$T/err")"
grep -qF 'va/one' "$T/lm-all.out" && grep -qF 'va/two' "$T/lm-all.out" && grep -qF 'va/three' "$T/lm-all.out" ||
    fail "--list-models missing va models: $(cat "$T/lm-all.out")"
[ ! -e "$T/fresh-ws/.pic" ] || fail "--list-models created .pic directory"
"$PIC" --list-models two > "$T/lm-sub.out" || fail "--list-models substring"
grep -qF 'va/two' "$T/lm-sub.out" || fail "--list-models two missing va/two"
! grep -qF 'va/one' "$T/lm-sub.out" || fail "--list-models two included va/one"
"$PIC" --list-models 'va/t*' > "$T/lm-glob.out" || fail "--list-models glob"
grep -qF 'va/two' "$T/lm-glob.out" && grep -qF 'va/three' "$T/lm-glob.out" || fail "--list-models glob missing matches"
! grep -qF 'va/one' "$T/lm-glob.out" || fail "--list-models glob included va/one"
"$PIC" --json --list-models two > "$T/lm-json.out" || fail "--json --list-models"
grep -qF '"model":"va/two"' "$T/lm-json.out" || fail "--json --list-models missing va/two: $(cat "$T/lm-json.out")"
"$PIC" --provider va --list-models > "$T/lm-prov.out" || fail "--provider va --list-models"
grep -qF 'va/one' "$T/lm-prov.out" && grep -qF 'va/two' "$T/lm-prov.out" || fail "--provider va --list-models missing va"
! grep -qF 'anthropic/' "$T/lm-prov.out" || fail "--provider va --list-models leaked anthropic models"
"$PIC" --provider va --list-models two > "$T/lm-prov-f.out" || fail "--provider va --list-models two"
grep -qF 'va/two' "$T/lm-prov-f.out" && ! grep -qF 'va/one' "$T/lm-prov-f.out" || fail "--provider va --list-models two wrong output"
"$PIC" --provider nonexistent --list-models > "$T/lm-prov-none.out" || fail "--provider nonexistent --list-models"
[ ! -s "$T/lm-prov-none.out" ] || fail "--provider nonexistent --list-models should be empty: $(cat "$T/lm-prov-none.out")"
printf 'PASS: --list-models [FILTER] lists and filters models (including --provider) and exits 0\n'

# 5d. --fork ID (in -p, ask, --mode json, --mode rpc, and conflict checks)
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
pic -p 'origin prompt' < /dev/null > /dev/null 2> "$T/err" || fail "fork origin"
S1=$(pic sessions | awk '{print $1; exit}')
[ -n "$S1" ] || fail "fork origin: no session id"

# Empty --fork and conflict checks must exit 2 WITHOUT creating orphaned forks
BEFORE_FORK=$(pic sessions | wc -l | tr -d ' ')
rc=0
pic --fork "" -p 'nope' < /dev/null > /dev/null 2> "$T/err" || rc=$?
[ "$rc" = 2 ] || fail "--fork empty with -p exited $rc, want 2"
rc=0
pic --fork "" < /dev/null > /dev/null 2> "$T/err" || rc=$?
[ "$rc" = 2 ] || fail "--fork empty exited $rc, want 2"
for conflict in "-c" "--session $S1" "--no-session" "--session-id abc"; do
    rc=0
    # shellcheck disable=SC2086
    pic --fork "$S1" $conflict -p 'nope' < /dev/null > /dev/null 2> "$T/err" || rc=$?
    [ "$rc" = 2 ] || fail "--fork with $conflict exited $rc, want 2"
done
for badcmd in "ask -c hi" "ask --session $S1 hi" "ask --session-id custom1 hi" "ask" "tui -c" "tui --session $S1" "tui bogus extra"; do
    rc=0
    # shellcheck disable=SC2086
    pic --fork "$S1" $badcmd < /dev/null > /dev/null 2> "$T/err" || rc=$?
    [ "$rc" = 2 ] || fail "--fork with '$badcmd' exited $rc, want 2"
done
AFTER_FORK=$(pic sessions | wc -l | tr -d ' ')
[ "$BEFORE_FORK" = "$AFTER_FORK" ] || fail "rejected --fork invocations left orphaned sessions ($BEFORE_FORK -> $AFTER_FORK)"

# --fork with -p and --name
pic --fork "$S1" --name 'Fork Print' -p 'forked print turn' < /dev/null > /dev/null 2> "$T/err" || fail "--fork -p: $(cat "$T/err")"
has "$LOG/2.req" 'origin prompt' "--fork -p missing origin history"
has "$LOG/2.req" 'forked print turn' "--fork -p missing new turn"
pic log "$S1" | grep -qF 'forked print turn' && fail "--fork -p mutated original session $S1"
pic sessions --json | grep -qF '"name":"Fork Print"' || fail "--fork --name not applied"

# --fork with ask
pic --fork "$S1" ask 'forked ask turn' > /dev/null 2> "$T/err" || fail "--fork ask: $(cat "$T/err")"
has "$LOG/3.req" 'origin prompt' "--fork ask missing origin history"
has "$LOG/3.req" 'forked ask turn' "--fork ask missing new turn"
pic log "$S1" | grep -qF 'forked ask turn' && fail "--fork ask mutated original session $S1"

# --fork with --mode json
pic --fork "$S1" --mode json 'forked json turn' < /dev/null > "$T/fj.out" 2> "$T/err" || fail "--fork --mode json: $(cat "$T/err")"
grep -q '"type":"agent_end"' "$T/fj.out" || fail "--fork --mode json missing agent_end"
has "$LOG/4.req" 'origin prompt' "--fork --mode json missing origin history"
has "$LOG/4.req" 'forked json turn' "--fork --mode json missing new turn"

# --fork with --mode rpc
printf '{"id":"g1","type":"get_state"}\n{"id":"g2","type":"get_messages"}\n' | \
    pic --fork "$S1" --name 'Fork Rpc' --mode rpc > "$T/fr.out" 2> "$T/err" || fail "--fork --mode rpc: $(cat "$T/err")"
grep -qF '"sessionName":"Fork Rpc"' "$T/fr.out" || fail "--fork --mode rpc missing sessionName: $(cat "$T/fr.out")"
grep -qF 'origin prompt' "$T/fr.out" || fail "--fork --mode rpc missing origin message: $(cat "$T/fr.out")"
grep -qF "\"sessionId\":\"$S1\"" "$T/fr.out" && fail "--fork --mode rpc reused original sessionId $S1"
printf 'PASS: --fork ID works in -p, ask, --mode json, and --mode rpc without mutating source\n'

# ---- 6. Forbidden flags stay rejected --------------------------------------
for badflag in "--api-key secret" "--extension foo.ts" "-e foo.ts" "--no-extensions" "--session-dir /tmp"; do
    rc=0
    # shellcheck disable=SC2086
    pic $badflag -p 'hi' < /dev/null > /dev/null 2> "$T/err" || rc=$?
    [ "$rc" = 2 ] || fail "forbidden flag '$badflag' exited $rc, want 2"
done
printf 'PASS: omitted flags (--api-key, --extension/-e/--no-extensions, --session-dir) are rejected\n'

# ---- 6b. Focused subcommand --help/-h, bare pic auth, uniform --json, non-TTY cred errors ----
mkdir -p "$T/help-ws"
for sub in auth endpoints mcp models settings keys sessions prompts skills hooks loop remote remote-control rc doctor usage acp; do
    for hf in --help -h; do
        "$PIC" --workspace "$T/help-ws" "$sub" "$hf" > "$T/h.out" 2> "$T/h.err" ||
            fail "pic $sub $hf exited non-zero: $(cat "$T/h.err")"
        [ ! -s "$T/h.err" ] || fail "pic $sub $hf wrote to stderr: $(cat "$T/h.err")"
        grep -q '^usage: pic ' "$T/h.out" || fail "pic $sub $hf missing focused usage: $(cat "$T/h.out")"
        hlines=$(wc -l < "$T/h.out" | tr -d ' ')
        [ "$hlines" -le 12 ] || fail "pic $sub $hf dumped $hlines lines (expected focused <= 12)"
    done
done
[ ! -e "$T/help-ws/.pic" ] || fail "subcommand --help created .pic/ directory"

# Bare `pic auth` and optional-status flags (`pic auth --json`, `--refresh --active --json`, `--active --json`)
"$PIC" auth > "$T/auth-bare.out" 2> "$T/auth-bare.err" || fail "bare pic auth failed: $(cat "$T/auth-bare.err")"
[ ! -s "$T/auth-bare.err" ] || fail "bare pic auth wrote to stderr: $(cat "$T/auth-bare.err")"
"$PIC" auth --help | grep -q '^usage: pic auth \[status\]' || fail "pic auth --help missing [status] syntax"

# Uniform --json on endpoints, settings, mcp, keys, and optional-status auth (all exit 0 and emit valid JSON)
check_json_cmd() {
    label=$1
    want=$2
    shift 2
    "$PIC" --workspace "$T/help-ws" "$@" > "$T/j.out" 2> "$T/j.err" ||
        fail "$label exited non-zero: $(cat "$T/j.err")"
    [ "$("$SQL" :memory: "SELECT json_valid(readfile('$T/j.out'))")" = "1" ] ||
        fail "$label emitted invalid JSON: $(cat "$T/j.out")"
    grep -qF "$want" "$T/j.out" || fail "$label missing $want: $(cat "$T/j.out")"
}
check_json_cmd "auth --json" '"credentials":[' auth --json
check_json_cmd "auth --refresh --active --json" '"credentials":[' auth --refresh --active --json
rc=0
"$PIC" auth --active --json > /dev/null 2> "$T/err" || rc=$?
[ "$rc" = 2 ] && grep -qF -- '--active needs --check or --refresh' "$T/err" ||
    fail "pic auth --active --json should route to auth_status (rc=$rc): $(cat "$T/err")"
check_json_cmd "endpoints --json" '"endpoints":[' endpoints --json
check_json_cmd "endpoints list --json" '"endpoints":[' endpoints list --json
check_json_cmd "settings --json" '"settings":[' settings --json
check_json_cmd "mcp --json" '"servers":[' mcp --json
check_json_cmd "mcp list --json" '"servers":[' mcp list --json
check_json_cmd "keys --json" '"keys":[' keys --json

# Clear, actionable non-TTY credential errors
"$PIC" endpoints add badbasic http://127.0.0.1:1/v1 --basic < /dev/null > /dev/null 2> "$T/err" &&
    fail "empty stdin --basic succeeded"
grep -qF "HTTP Basic user must be non-empty" "$T/err" && grep -qF "stdin" "$T/err" ||
    fail "unexpected non-TTY --basic error: $(cat "$T/err")"
"$PIC" endpoints add badkey http://127.0.0.1:1/v1 --key < /dev/null > /dev/null 2> "$T/err" &&
    fail "empty stdin endpoints --key succeeded"
grep -qF "the key is empty" "$T/err" && grep -qF "stdin" "$T/err" ||
    fail "unexpected non-TTY endpoints --key error: $(cat "$T/err")"
"$PIC" auth login anthropic --api-key < /dev/null > /dev/null 2> "$T/err" &&
    fail "empty stdin auth login --api-key succeeded"
grep -qF "the key is empty" "$T/err" && grep -qF "stdin" "$T/err" ||
    fail "unexpected non-TTY auth login --api-key error: $(cat "$T/err")"
printf 'PASS: focused --help/-h, bare pic auth, uniform --json listings, and actionable non-TTY cred errors\n'

# ---- 7. TUI tests: --name, --fork, --approve/--no-approve forwarding,
#         resource forwarding, --no-themes, --models Ctrl+P, --verbose -------
[ -n "$DRIVE" ] || { printf 'SKIP: TUI flag tests need DRIVE\n'; exit 0; }
export TERM=xterm-256color PIC_NO_NATIVE_CLIPBOARD=1

# 7a. TUI --approve child forwarding & resource flag forwarding (DB trust stays untouched)
serve "sse:$S/text.sse" "sse:$S/text.sse"
mkdir -p "$WS/.pic/skills/tproj" "$WS/.pic/prompts"
printf -- '---\nname: tproj\ndescription: TUI project skill\n---\nTUI project skill body\n' > "$WS/.pic/skills/tproj/SKILL.md"
printf 'TUI Project System.' > "$WS/.pic/SYSTEM.md"
printf 'TUI Workspace Agents.\n' > "$WS/AGENTS.md"
[ "$(pic trust)" = "undecided" ] || fail "tui ws should start undecided"

"$DRIVE" "$T/tui-approve.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/see \
    --approve --name 'Tui Named' --no-context-files --no-skills --skill "$T/extra/single-skill.md" \
    --no-prompt-templates --prompt-template "$T/extra/efprompt.md" <<'EOF' ||
expect pic va/see
expect Tui Named
send /efprompt forwarded\r
expect Hello, "world"
send \x04\x04
EOF
    fail "tui approve/forward: $(plain "$T/tui-approve.tx" | grep -v '^\s*$' | tail -10)"
has "$LOG/1.req" 'TUI Project System.' "TUI child did not inherit --approve"
has "$LOG/1.req" '<name>single-skill</name>' "TUI child did not inherit --skill"
hasnt "$LOG/1.req" '<name>uskill</name>' "TUI child did not inherit --no-skills"
hasnt "$LOG/1.req" 'TUI Workspace Agents.' "TUI child did not inherit --no-context-files"
has "$LOG/1.req" 'Explicit file prompt: forwarded' "TUI child did not inherit --prompt-template"
[ "$(pic trust)" = "undecided" ] || fail "TUI --approve mutated trust DB"
pic sessions --json | grep -qF '"name":"Tui Named"' || fail "TUI --name did not persist session name"

# 7b. TUI --no-approve child forwarding (when DB trust is yes)
pic trust yes > /dev/null
"$DRIVE" "$T/tui-noapprove.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/see \
    --no-approve <<'EOF' ||
expect pic va/see
send plain msg\r
expect Hello, "world"
send \x04\x04
EOF
    fail "tui no-approve: $(plain "$T/tui-noapprove.tx" | grep -v '^\s*$' | tail -10)"
hasnt "$LOG/2.req" 'TUI Project System.' "TUI child did not inherit --no-approve"
[ "$(pic trust)" = "trusted" ] || fail "TUI --no-approve mutated saved trust"
printf 'PASS: TUI forwards --approve/--no-approve, resource flags, and --name to child requests\n'

# 7c. TUI --fork ID and --name
S_TUI=$(pic sessions | awk '{print $1; exit}')
"$DRIVE" "$T/tui-fork.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/see \
    --fork "$S_TUI" --name 'Forked TUI' <<'EOF' ||
expect continuing
expect Forked TUI
send \x04\x04
EOF
    fail "tui --fork: $(plain "$T/tui-fork.tx" | grep -v '^\s*$' | tail -10)"
pic sessions --json | grep -qF '"name":"Forked TUI"' || fail "TUI --fork --name not persisted"
printf 'PASS: TUI --fork ID opens the new fork directly with --name\n'

# 7d. TUI --no-themes skips custom theme files
mkdir -p "$HOME/.pic/themes"
cat > "$HOME/.pic/themes/mycustom.json" <<'JSON'
{
  "name": "mycustom",
  "colors": {
    "accent": "#ff0000", "border": "#00ff00", "borderAccent": "#0000ff", "borderMuted": "#444444",
    "success": "#00ff00", "error": "#ff0000", "warning": "#ffff00", "muted": "#888888", "dim": "#666666",
    "text": "", "thinkingText": "#999999", "selectedBg": "#222222", "userMessageBg": "#111111", "userMessageText": "",
    "customMessageBg": "#111111", "customMessageText": "", "customMessageLabel": "#ff00ff",
    "toolPendingBg": "#111111", "toolSuccessBg": "#112211", "toolErrorBg": "#221111", "toolTitle": "#ffffff",
    "toolOutput": "#cccccc", "mdHeading": "#ffaa00", "mdLink": "#00aaff", "mdLinkUrl": "#888888", "mdCode": "#00ffff",
    "mdCodeBlock": "#00ffaa", "mdCodeBlockBorder": "#666666", "mdQuote": "#aaaaaa", "mdQuoteBorder": "#666666",
    "mdHr": "#666666", "mdListBullet": "#00ffff", "toolDiffAdded": "#00ff00", "toolDiffRemoved": "#ff0000",
    "toolDiffContext": "#888888", "syntaxComment": "#666666", "syntaxKeyword": "#ff00ff", "syntaxFunction": "#00aaff",
    "syntaxVariable": "#ffaa00", "syntaxString": "#00ff00", "syntaxNumber": "#00ffff", "syntaxType": "#ffff00",
    "syntaxOperator": "#ffffff", "syntaxPunctuation": "#cccccc", "thinkingOff": "#444444", "thinkingMinimal": "#666666",
    "thinkingLow": "#888888", "thinkingMedium": "#aaaaaa", "thinkingHigh": "#cccccc", "thinkingXhigh": "#ffffff",
    "bashMode": "#00ff00"
  }
}
JSON
"$DRIVE" "$T/tui-nothemes.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/see \
    --no-themes --theme mycustom <<'EOF' ||
expect Theme "mycustom" not found
send \x04\x04
EOF
    fail "tui --no-themes: $(plain "$T/tui-nothemes.tx" | grep -v '^\s*$' | tail -10)"
printf 'PASS: TUI --no-themes disables custom theme file discovery\n'

# 7e. TUI --verbose overrides quietStartup
"$PIC" settings quietStartup true > /dev/null
"$DRIVE" "$T/tui-quiet.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/see <<'EOF' ||
wait 300
send \x04\x04
EOF
    fail "tui quietStartup: $(plain "$T/tui-quiet.tx" | grep -v '^\s*$' | tail -10)"
plain "$T/tui-quiet.tx" | grep -qF 'Skills' && fail "quietStartup=true should hide Skills"

"$DRIVE" "$T/tui-verbose.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/see \
    --verbose <<'EOF' ||
expect pic va/see
expect Context
expect Skills
expect Prompts
send \x04\x04
EOF
    fail "tui --verbose: $(plain "$T/tui-verbose.tx" | grep -v '^\s*$' | tail -10)"
"$PIC" settings --unset quietStartup > /dev/null
printf 'PASS: TUI --verbose overrides quietStartup and shows Context, Skills, and Prompts\n'

# 7f. TUI --models overrides Ctrl+P cycling without mutating DB
"$PIC" scoped-models --set 'va/one' > /dev/null
"$DRIVE" "$T/tui-models.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/two \
    --models 'va/two,va/three' <<'EOF' ||
expect pic va/two
send \x10
expect va/three
send \x10
expect va/two
send \x04\x04
EOF
    fail "tui --models Ctrl+P: $(plain "$T/tui-models.tx" | grep -v '^\s*$' | tail -10)"
[ "$("$PIC" scoped-models)" = "va/one" ] || fail "TUI --models mutated DB scopedModels"
printf 'PASS: TUI --models overrides Ctrl+P cycling without mutating DB\n'

# 7g. pic_trust_set clears per-run trust override (RPC and TUI /trust)
WS_REAL=$(cd "$WS" && pwd -P)
pic trust no > /dev/null
printf '{"id":"t1","type":"get_trust","path":"%s"}\n{"id":"t2","type":"set_trust","path":"%s","trusted":true}\n{"id":"t3","type":"get_trust","path":"%s"}\n' \
    "$WS_REAL" "$WS_REAL" "$WS_REAL" | \
    pic --no-approve --mode rpc > "$T/trust-rpc.out" 2> "$T/err" || fail "trust override rpc: $(cat "$T/err")"
grep -F '"id":"t1"' "$T/trust-rpc.out" | grep -qF '"trusted":0' || fail "t1 should reflect --no-approve: $(cat "$T/trust-rpc.out")"
grep -F '"id":"t3"' "$T/trust-rpc.out" | grep -qF '"trusted":1' || fail "t3 should reflect set_trust immediately: $(cat "$T/trust-rpc.out")"

serve "sse:$S/text.sse"
mkdir -p "$WS/.pic"
printf 'TUI Project System.' > "$WS/.pic/SYSTEM.md"
pic trust no > /dev/null
"$DRIVE" "$T/tui-trust-clear.tx" 100 30 "$PIC" --tui-mode regular --db "$DB" --workspace "$WS" --model va/see \
    --no-approve <<'EOF' ||
expect pic va/see
send /trust yes\r
expect saved trust decision: trusted
send after trust msg\r
expect Hello, "world"
send \x04\x04
EOF
    fail "tui /trust clears override: $(plain "$T/tui-trust-clear.tx" | grep -v '^\s*$' | tail -10)"
has "$LOG/1.req" 'TUI Project System.' "child after /trust yes still got --no-approve"
[ "$(pic trust)" = "trusted" ] || fail "/trust yes did not save trusted"
printf 'PASS: saving trust clears per-run --approve/--no-approve override in RPC and TUI\n'

# 7h. TUI spawn_in dynamically allocates argv without silently truncating many flags
mkdir -p "$T/many-sk" "$T/many-pr"
k=1
while [ "$k" -le 64 ]; do
    printf -- '---\nname: msk%02d\ndescription: Many skill %02d\n---\nbody\n' "$k" "$k" > "$T/many-sk/s$k.md"
    printf 'Many prompt %02d: $ARGUMENTS\n' "$k" > "$T/many-pr/mpr$k.md"
    k=$((k + 1))
done
serve "sse:$S/text.sse"
# Build argument list with 64 --skill, 64 --prompt-template, and 30 --append-system-prompt (>340 argv slots)
set -- --tui-mode regular --db "$DB" --workspace "$WS" --model va/see --no-skills --no-prompt-templates
k=1
while [ "$k" -le 64 ]; do
    set -- "$@" --skill "$T/many-sk/s$k.md" --prompt-template "$T/many-pr/mpr$k.md"
    k=$((k + 1))
done
k=1
while [ "$k" -le 30 ]; do
    set -- "$@" --append-system-prompt "Extra note $k."
    k=$((k + 1))
done
"$DRIVE" "$T/tui-many.tx" 100 30 "$PIC" "$@" <<'EOF' ||
expect pic va/see
send /mpr64 not-dropped\r
expect Hello, "world"
send \x04\x04
EOF
    fail "tui many argv: $(plain "$T/tui-many.tx" | grep -v '^\s*$' | tail -10)"
has "$LOG/1.req" '<name>msk64</name>' "64th --skill was silently truncated in TUI child argv"
has "$LOG/1.req" 'Many prompt 64: not-dropped' "64th --prompt-template or message was silently truncated in TUI child argv"
has "$LOG/1.req" 'Extra note 30.' "30th --append-system-prompt was silently truncated in TUI child argv"
printf 'PASS: TUI dynamically sizes child argv without truncating flags or prompt\n'
