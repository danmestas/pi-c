#!/bin/sh
# The bundled rosetta tool: invokes the unified pure-CPU `rosetta` CLI (query, drift-spec,
# intent, edit, pnvi-check, ci-gate, precompile, migrate, cfg, compat) via pic_platform.run_program
# (fork/execvp, no shell interpolation), off by default (enable with --tools +rosetta), returns JSON
# results, treats exit code 3 soundness blocks as errors, and returns a structured JSON error
# when `rosetta` is absent from PATH.
set -eu
PIC=${PIC:?set PIC to the pic binary}
SQLITE3=${SQLITE3:-sqlite3}
T=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/pic-rosetta.XXXXXX")" && pwd -P)
trap 'rm -rf -- "$T"' EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
export HOME="$T/home" PIC_PI_EXPORT=0 PIC_MODEL_CATALOG=offline
mkdir -p "$HOME/.pic" "$T/bin" "$T/emptybin"

# Mock rosetta executable placed on a temp PATH directory.
# Records argv into valid JSON via python3 (or exits with MOCK_ROSETTA_RC / prints MOCK_ROSETTA_OUT).
cat > "$T/bin/rosetta" <<'EOF'
#!/bin/sh
if [ -n "${MOCK_ROSETTA_OUT:-}" ]; then
    printf '%s\n' "$MOCK_ROSETTA_OUT"
    exit "${MOCK_ROSETTA_RC:-0}"
fi
printf '{"ok":true,"argv":['
first=1
for a in "$@"; do
    [ "$first" = 0 ] && printf ','
    first=0
    esc=$(printf '%s' "$a" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g')
    printf '"%s"' "$esc"
done
printf ']}\n'
exit "${MOCK_ROSETTA_RC:-0}"
EOF
chmod +x "$T/bin/rosetta"

n=0
run_rosetta_env() {
    use_path=$1
    use_bin=$2
    json_in=$3
    shift 3
    n=$((n + 1))
    DB="$T/$n.sqlite"
    WS="$T/ws$n"
    mkdir -p "$WS"
    printf 'tool raw rosetta %s\ntext done\n' "$json_in" > "$T/script"
    "$PIC" --db "$DB" --workspace "$WS" submit job rosetta > /dev/null
    if [ -n "$use_bin" ]; then
        PATH="$use_path" PIC_ROSETTA_BIN="$use_bin" \
            "$PIC" --db "$DB" --workspace "$WS" "$@" run --script "$T/script" > /dev/null 2>&1 || :
    else
        PATH="$use_path" \
            "$PIC" --db "$DB" --workspace "$WS" "$@" run --script "$T/script" > /dev/null 2>&1 || :
    fi
    "$PIC" --db "$DB" --workspace "$WS" dump | awk '/^entry [0-9]+ [0-9]+ tool_result/ { on = 1; sub(/^[^|]*\| ?/, ""); print; next }
        /^(entry|effect|generation|submission) / { on = 0 } on { print }' > "$T/out"
    "$SQLITE3" "$DB" "SELECT is_error FROM pic_effect WHERE tool = 'rosetta'" > "$T/is_err"
    "$SQLITE3" "$DB" "SELECT json_valid(result) FROM pic_effect WHERE tool = 'rosetta'" > "$T/is_json"
    unset MOCK_ROSETTA_RC MOCK_ROSETTA_OUT || :
}

run_rosetta() {
    run_rosetta_env "$T/bin:$PATH" "" "$@"
}

has() { grep -qF -- "$1" "$T/out" || { cat "$T/out" >&2; fail "$2: missing '$1'"; }; }
not_has() {
    if grep -qF -- "$1" "$T/out"; then
        cat "$T/out" >&2
        fail "$2: unexpected '$1'"
    fi
}
assert_err() {
    [ "$(cat "$T/is_err")" = "1" ] || { cat "$T/is_err" "$T/out" >&2; fail "$1: expected is_error=1"; }
}
assert_ok() {
    [ "$(cat "$T/is_err")" = "0" ] || { cat "$T/is_err" "$T/out" >&2; fail "$1: expected is_error=0"; }
    [ "$(cat "$T/is_json")" = "1" ] || { cat "$T/out" >&2; fail "$1: expected valid JSON result"; }
}
assert_json_err() {
    assert_err "$1"
    [ "$(cat "$T/is_json")" = "1" ] || { cat "$T/out" >&2; fail "$1: expected valid JSON error"; }
}

# 1. Default-off gating: not exposed unless --tools +rosetta
run_rosetta '{"action":"query","stats":true}'
has "Tool rosetta not found" "default off"
assert_err "default off is_error"
printf 'PASS: rosetta is off by default\n'

# 2. query via PATH (symbol + callers/callees/clones/limit) + motif/caps/stats/cache
run_rosetta '{"action":"query","repo":"sqlite-fast","fn":"sqlite3VarintLen","callers":true,"callees":true,"clones":true,"limit":10}' --tools +rosetta
assert_ok "query symbol ok"
has '"argv":["query","--repo","sqlite-fast","--fn","sqlite3VarintLen","--callers","--callees","--clones","--limit","10","--json"]' "query symbol argv"

run_rosetta '{"action":"query","motif":"(>>= v 7)","caps":"PURE","stats":true,"cache":"cache.sqlite","rebuild_cache":true}' --tools +rosetta
assert_ok "query motif ok"
has '"argv":["query","--motif","(>>= v 7)","--caps","PURE","--stats","--cache","cache.sqlite","--rebuild-cache","--json"]' "query motif argv"
printf 'PASS: rosetta query forwards argv safely via PATH\n'

# 3. Safe argv forwarding: shell metacharacters are NOT executed
run_rosetta '{"action":"query","motif":"$(touch '"$T"'/pwned); echo hi"}' --tools +rosetta
assert_ok "query metachar ok"
[ ! -e "$T/pwned" ] || fail "shell injection executed"
has '"--motif","$(touch '"$T"'/pwned); echo hi"' "literal metachar argv"
printf 'PASS: rosetta forwards shell metacharacters literally without shell execution\n'

# 4. drift-spec (repo + single-leaf, pure CPU: never passes --gpu)
run_rosetta '{"action":"drift-spec","repo":"perl5","src":"leaf.c","fhir":"leaf.fhir","spec":"Compute clamped sum","top":5,"threshold":1.28,"fail_on_alarm":true}' --tools +rosetta
assert_ok "drift-spec ok"
has '"argv":["drift-spec","--repo","perl5","--src","leaf.c","--fhir","leaf.fhir","--spec","Compute clamped sum","--top","5","--threshold","1.28","--fail-on-alarm","--json"]' "drift-spec argv"
not_has '"--gpu"' "drift-spec never passes --gpu"
printf 'PASS: rosetta drift-spec forwards pure-CPU argv\n'

# 5. intent (list, inspect with select + emit_overlay, infer, explain, and exit 3 ESCAPE_UNSOUND)
run_rosetta '{"action":"intent","subaction":"list"}' --tools +rosetta
assert_ok "intent list ok"
has '"argv":["intent","list","--json"]' "intent list argv"

run_rosetta '{"action":"intent","subaction":"inspect","kernel":"list_inc","select":2,"emit_overlay":"out.fhir"}' --tools +rosetta
assert_ok "intent inspect ok"
has '"argv":["intent","inspect","list_inc","--select","2","--emit-overlay","out.fhir","--json"]' "intent inspect argv"

run_rosetta '{"action":"intent","subaction":"inspect","kernel":"list_inc","select":2,"emit_overlay":""}' --tools +rosetta
assert_ok "intent inspect temp overlay ok"
has '"argv":["intent","inspect","list_inc","--select","2","--emit-overlay","--json"]' "intent inspect temp overlay argv"

run_rosetta '{"action":"intent","subaction":"infer","path":"kernel.c"}' --tools +rosetta
assert_ok "intent infer ok"
has '"argv":["intent","infer","kernel.c","--json"]' "intent infer argv"

run_rosetta '{"action":"intent","subaction":"explain","before":"v1.c","after":"v2.c","fail_on_cliff":true}' --tools +rosetta
assert_ok "intent explain ok"
has '"argv":["intent","explain","v1.c","v2.c","--fail-on-cliff","--json"]' "intent explain argv"

run_rosetta '{"action":"intent","subaction":"calibrate"}' --tools +rosetta
assert_ok "intent calibrate ok"
has '"argv":["intent","calibrate","--json"]' "intent calibrate argv"
not_has '"--gpu"' "intent calibrate never passes --gpu"

run_rosetta '{"action":"intent","subaction":"calibrate","out":"host_cal.json"}' --tools +rosetta
assert_ok "intent calibrate out ok"
has '"argv":["intent","calibrate","--out","host_cal.json","--json"]' "intent calibrate out argv"

MOCK_ROSETTA_RC=3 MOCK_ROSETTA_OUT='{"rejected":true,"reject_reason":"ESCAPE_UNSOUND","exit_code":3}' \
    run_rosetta '{"action":"intent","subaction":"inspect","kernel":"neg_escaping_interior_ptr","select":2,"emit_overlay":""}' --tools +rosetta
assert_err "intent exit 3 is_error"
has '"reject_reason":"ESCAPE_UNSOUND"' "intent exit 3 json preserved"
printf 'PASS: rosetta intent forwards list/inspect/infer/explain/calibrate and flags exit 3 soundness block\n'

# 6. edit (verify-getput, apply-insert, apply-wrap)
run_rosetta '{"action":"edit","subaction":"verify-getput","fhir":"leaf.fhir","fskn":"leaf.fskn","manifest":"m.json","emit_inline":true}' --tools +rosetta
assert_ok "edit verify-getput ok"
has '"argv":["edit","verify-getput","--fhir","leaf.fhir","--fskn","leaf.fskn","--manifest","m.json","--emit-inline","--json"]' "edit verify-getput argv"

run_rosetta '{"action":"edit","subaction":"apply-insert","fhir":"leaf.fhir","fskn":"leaf.fskn","index":0,"guard_var":"p","guard_op":"==","guard_val":0,"out_c":"out.c","out_fskn":"out.fskn","emit_source":true}' --tools +rosetta
assert_ok "edit apply-insert ok"
has '"argv":["edit","apply-insert","--fhir","leaf.fhir","--fskn","leaf.fskn","--index","0","--guard-var","p","--guard-op","==","--guard-val","0","--out-c","out.c","--out-fskn","out.fskn","--emit-source","--json"]' "edit apply-insert argv"

run_rosetta '{"action":"edit","subaction":"apply-wrap","fhir":"leaf.fhir","fskn":"leaf.fskn","start":0,"end":2,"cond_var":"n","cond_op":"!=","cond_val":0,"out_c":"out.c"}' --tools +rosetta
assert_ok "edit apply-wrap ok"
has '"argv":["edit","apply-wrap","--fhir","leaf.fhir","--fskn","leaf.fskn","--start","0","--end","2","--cond-var","n","--cond-op","!=","--cond-val","0","--out-c","out.c","--json"]' "edit apply-wrap argv"
printf 'PASS: rosetta edit forwards verify-getput, apply-insert, and apply-wrap\n'

# 7. pnvi-check (self-test, escape-audit, and exit 3 ESCAPE_DETECTED)
run_rosetta '{"action":"pnvi-check"}' --tools +rosetta
assert_ok "pnvi-check default ok"
has '"argv":["pnvi-check","self-test","--json"]' "pnvi-check default argv"

run_rosetta '{"action":"pnvi-check","escape_audit":true,"kernel":"E04_escape_interior_addr_to_external"}' --tools +rosetta
assert_ok "pnvi-check escape-audit ok"
has '"argv":["pnvi-check","--escape-audit","--kernel","E04_escape_interior_addr_to_external","--json"]' "pnvi-check escape-audit argv"

MOCK_ROSETTA_RC=3 MOCK_ROSETTA_OUT='{"verdict":"ESCAPE_DETECTED","kernel":"E04_escape_interior_addr_to_external"}' \
    run_rosetta '{"action":"pnvi-check","subaction":"escape-audit","kernel":"E04_escape_interior_addr_to_external"}' --tools +rosetta
assert_err "pnvi-check exit 3 is_error"
has '"verdict":"ESCAPE_DETECTED"' "pnvi-check exit 3 json preserved"
printf 'PASS: rosetta pnvi-check forwards self-test and escape-audit and flags exit 3\n'

# 8. ci-gate
run_rosetta '{"action":"ci-gate","checks":"pnvi,contracts,cliff","repo":"libfossil","before":"a.c","after":"b.c","strict":true}' --tools +rosetta
assert_ok "ci-gate ok"
has '"argv":["ci-gate","--checks","pnvi,contracts,cliff","--repo","libfossil","--before","a.c","--after","b.c","--strict","--json"]' "ci-gate argv"
printf 'PASS: rosetta ci-gate forwards checks, repo, before/after, and strict\n'

# 9. precompile (normal + --prompt + --candidates/--pick/--test + lang alias + exit 3 B1-B5 boundary pin refusal)
run_rosetta '{"action":"precompile","spec":"spec.r06","target":"c99","lockfile":"lock.json","out":"gen.c","emit_fhir":"gen.fhir","verify":true,"force_abstract":true}' --tools +rosetta
assert_ok "precompile ok"
has '"argv":["precompile","spec.r06","--target","c99","--lockfile","lock.json","--out","gen.c","--emit-fhir","gen.fhir","--verify","--force-abstract","--json"]' "precompile argv"

run_rosetta '{"action":"precompile","prompt":true}' --tools +rosetta
assert_ok "precompile prompt ok"
has '"argv":["precompile","--prompt","--json"]' "precompile prompt argv"

run_rosetta '{"action":"precompile","candidates":"drafts.jsonl","pick":true,"verify":true,"lang":"c99","test":"harness.c","out":"picked.c"}' --tools +rosetta
assert_ok "precompile candidates pick ok"
has '"argv":["precompile","--candidates","drafts.jsonl","--pick","--target","c99","--test","harness.c","--out","picked.c","--verify","--json"]' "precompile candidates pick argv"

run_rosetta '{"action":"precompile","spec":"a1.r06","lang":"rust","test":"test_a1.rs","verify":true}' --tools +rosetta
assert_ok "precompile lang test ok"
has '"argv":["precompile","a1.r06","--target","rust","--test","test_a1.rs","--verify","--json"]' "precompile lang test argv"

run_rosetta '{"action":"precompile","candidates":"$(touch '"$T"'/pwn_pc);c.jsonl","test":"$(touch '"$T"'/pwn_pct);t.c","pick":true}' --tools +rosetta
assert_ok "precompile metachar ok"
[ ! -e "$T/pwn_pc" ] || fail "shell injection executed in precompile candidates"
[ ! -e "$T/pwn_pct" ] || fail "shell injection executed in precompile test"
has '"--candidates","$(touch '"$T"'/pwn_pc);c.jsonl"' "precompile literal candidates metachar"
has '"--test","$(touch '"$T"'/pwn_pct);t.c"' "precompile literal test metachar"

MOCK_ROSETTA_RC=3 MOCK_ROSETTA_OUT='{"rejected":true,"reason":"B3 boundary pinned"}' \
    run_rosetta '{"action":"precompile","spec":"spec.r06","force_abstract":true}' --tools +rosetta
assert_err "precompile exit 3 is_error"
has '"reason":"B3 boundary pinned"' "precompile exit 3 json preserved"
printf 'PASS: rosetta precompile forwards prompt/candidates/pick/test/lang argv and flags exit 3 refusal\n'

# 9a. Compiled-in manual workflow topic `pic help rosetta-precompile`
"$PIC" help rosetta-precompile > "$T/help_pc"
grep -qF '0xFE:0x06' "$T/help_pc" || { cat "$T/help_pc" >&2; fail "help rosetta-precompile missing 0xFE:0x06"; }
grep -qF 'rosetta-precompile' "$T/help_pc" || { cat "$T/help_pc" >&2; fail "help rosetta-precompile missing skill name"; }
printf 'PASS: pic help rosetta-precompile exposes zero-training workflow and skill template\n'

# 9b. migrate (Safe Go & Safe Rust standalone migration + metacharacter safety)
run_rosetta '{"action":"migrate","path":"libfoo","target":"go","out":"out_go","pkg":"foo","c_file":"foo.c","include":"inc","test_c":"test_foo.c","intent_opt":true,"verify_fhir":true,"run_tests":true}' --tools +rosetta
assert_ok "migrate go ok"
has '"argv":["migrate","libfoo","--target","go","--out","out_go","--pkg","foo","--c-file","foo.c","--include","inc","--test-c","test_foo.c","--intent-opt","--verify-fhir","--run-tests","--json"]' "migrate go argv"

run_rosetta '{"action":"migrate","src":"leaf.c","target":"rust","out":"out_rs","verify_fhir":true}' --tools +rosetta
assert_ok "migrate rust src ok"
has '"argv":["migrate","--src","leaf.c","--target","rust","--out","out_rs","--verify-fhir","--json"]' "migrate rust argv"

run_rosetta '{"action":"migrate","repo":"c_lib","out":"$(touch '"$T"'/pwn_mig);dir"}' --tools +rosetta
assert_ok "migrate metachar ok"
[ ! -e "$T/pwn_mig" ] || fail "shell injection executed in migrate"
has '"--out","$(touch '"$T"'/pwn_mig);dir"' "migrate literal metachar argv"
printf 'PASS: rosetta migrate forwards Safe Go/Rust options safely without shell execution\n'

# 9c. cfg (0x0A OVERLAY_CFG #ifdef/portability & Z3 dead-branch analysis)
run_rosetta '{"action":"cfg","path":"src/port.c","target":"rust","out":"port.rs","emit_overlay":"port.fhir","verify":true,"strict":true}' --tools +rosetta
assert_ok "cfg path ok"
has '"argv":["cfg","src/port.c","--target","rust","--out","port.rs","--emit-overlay","port.fhir","--verify","--strict","--json"]' "cfg path argv"

run_rosetta '{"action":"cfg","subaction":"audit","repo":"libfossil","emit_overlay":""}' --tools +rosetta
assert_ok "cfg audit ok"
has '"argv":["cfg","audit","--repo","libfossil","--emit-overlay","--json"]' "cfg audit argv"

run_rosetta '{"action":"cfg","src":"$(touch '"$T"'/pwn_cfg);x.c"}' --tools +rosetta
assert_ok "cfg metachar ok"
[ ! -e "$T/pwn_cfg" ] || fail "shell injection executed in cfg"
has '"--src","$(touch '"$T"'/pwn_cfg);x.c"' "cfg literal metachar argv"
printf 'PASS: rosetta cfg forwards 0x0A OVERLAY_CFG options safely\n'

# 9d. compat (deterministic 25-language target compilability oracle)
run_rosetta '{"action":"compat"}' --tools +rosetta
assert_ok "compat default ok"
has '"argv":["compat","--json"]' "compat default argv"

run_rosetta '{"action":"compat","path":"src/noise.c","fn":"nz_dit_enter","target":"zig","strict":true}' --tools +rosetta
assert_ok "compat path ok"
has '"argv":["compat","src/noise.c","--fn","nz_dit_enter","--target","zig","--strict","--json"]' "compat path argv"

run_rosetta '{"action":"compat","fhir":"leaf.fhir","fn":"$(touch '"$T"'/pwn_cmp);f"}' --tools +rosetta
assert_ok "compat metachar ok"
[ ! -e "$T/pwn_cmp" ] || fail "shell injection executed in compat"
has '"--fn","$(touch '"$T"'/pwn_cmp);f"' "compat literal metachar argv"
printf 'PASS: rosetta compat forwards 25-language oracle options safely\n'

# 10. Clean structured JSON fallback when rosetta is absent from PATH or PIC_ROSETTA_BIN is missing
run_rosetta_env "$T/emptybin" "" '{"action":"query","stats":true}' --tools +rosetta
assert_json_err "absent PATH is_error"
has '"error":"rosetta_not_found"' "absent PATH error code"
has '"exit_code":127' "absent PATH exit 127"
has "PIC_ROSETTA_BIN" "absent PATH hint"

run_rosetta_env "$T/emptybin" "$T/no-such-rosetta" '{"action":"pnvi-check"}' --tools +rosetta
assert_json_err "missing PIC_ROSETTA_BIN is_error"
has '"error":"rosetta_not_found"' "missing bin error code"
has "no-such-rosetta" "missing bin named"

# Non-JSON stderr from failing rosetta is wrapped into a structured JSON error
MOCK_ROSETTA_RC=2 MOCK_ROSETTA_OUT='usage: rosetta query ...' \
    run_rosetta '{"action":"query","stats":true}' --tools +rosetta
assert_json_err "non-json failure is_error"
has '"error":"rosetta_failed"' "non-json failure code"
has '"exit_code":2' "non-json failure exit_code"
has 'usage: rosetta query' "non-json failure message"
printf 'PASS: rosetta returns structured JSON fallback errors when absent or failing\n'

# 11. Validation errors refused before spawning rosetta
run_rosetta '{"action":"bogus"}' --tools +rosetta
assert_json_err "bad action"
has '"error":"invalid_arguments"' "bad action code"

run_rosetta '{"action":"query"}' --tools +rosetta
assert_json_err "empty query"
has "query needs at least one" "empty query msg"

run_rosetta '{"action":"intent","subaction":"inspect","kernel":"--evil"}' --tools +rosetta
assert_json_err "dash kernel"
has "cannot start with" "dash kernel msg"

run_rosetta '{"action":"intent","subaction":"inspect","kernel":"list_inc","select":9}' --tools +rosetta
assert_json_err "bad select"
has "select must be an integer in 1..4" "bad select msg"

run_rosetta '{"action":"edit","subaction":"verify-getput","fhir":"a.fhir"}' --tools +rosetta
assert_json_err "missing fskn"
has "edit needs both fhir and fskn" "missing fskn msg"

run_rosetta '{"action":"precompile","spec":"spec.r06","target":"fortran"}' --tools +rosetta
assert_json_err "bad target"
has "target must be one of" "bad target msg"

run_rosetta '{"action":"precompile","spec":"spec.r06","lang":"fortran"}' --tools +rosetta
assert_json_err "bad lang"
has "target must be one of" "bad lang msg"

run_rosetta '{"action":"precompile","pick":true}' --tools +rosetta
assert_json_err "pick without candidates"
has "precompile pick requires candidates" "pick without candidates msg"

run_rosetta '{"action":"precompile","candidates":"--evil","pick":true}' --tools +rosetta
assert_json_err "dash candidates"
has "precompile candidates cannot start with" "dash candidates msg"

run_rosetta '{"action":"precompile","spec":"spec.r06","test":"--evil"}' --tools +rosetta
assert_json_err "dash test"
has "precompile test cannot start with" "dash test msg"

run_rosetta '{"action":"precompile"}' --tools +rosetta
assert_json_err "empty precompile"
has "precompile needs spec, candidates, or prompt" "empty precompile msg"

run_rosetta '{"action":"migrate","out":"out_go"}' --tools +rosetta
assert_json_err "migrate missing source"
has "migrate needs path, src, or repo" "migrate missing source msg"

run_rosetta '{"action":"migrate","path":"--evil","out":"out_go"}' --tools +rosetta
assert_json_err "migrate dash path"
has "migrate path cannot start with" "migrate dash path msg"

run_rosetta '{"action":"migrate","path":"libfoo","target":"python","out":"out_py"}' --tools +rosetta
assert_json_err "migrate bad target"
has "migrate target must be go or rust" "migrate bad target msg"

run_rosetta '{"action":"cfg","subaction":"bogus"}' --tools +rosetta
assert_json_err "cfg bad subaction"
has "cfg subaction must be one of" "cfg bad subaction msg"

run_rosetta '{"action":"cfg","path":"--evil"}' --tools +rosetta
assert_json_err "cfg dash path"
has "cfg path cannot start with" "cfg dash path msg"

run_rosetta '{"action":"cfg","emit_overlay":"--evil"}' --tools +rosetta
assert_json_err "cfg dash emit_overlay"
has "cfg emit_overlay path cannot start with" "cfg dash emit_overlay msg"

run_rosetta '{"action":"compat","path":"--evil"}' --tools +rosetta
assert_json_err "compat dash path"
has "compat path cannot start with" "compat dash path msg"
printf 'PASS: rosetta validates arguments cleanly before spawning\n'
