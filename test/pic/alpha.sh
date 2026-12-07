#!/bin/sh
# The bundled alpha tool: runs `zit alpha <action> --json`, `zit diff --semantic`, and
# `zit blame --semantic` through pic_platform.run_program, off by default (enabled via
# --tools +alpha), read-only (allowed in read-only permission mode), validates action
# arguments before spawning, and reports cleanly when an older zit lacks --semantic.
set -eu
PIC=${PIC:?set PIC to the pic binary}
T=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/pic-alpha.XXXXXX")" && pwd -P)
trap 'rm -rf -- "$T"' EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
export HOME="$T/home" PIC_PI_EXPORT=0 PIC_MODEL_CATALOG=offline
mkdir -p "$HOME/.pic" "$T/ws"

# Stub zit binary recording every argv passed by pic's alpha tool.
cat > "$T/fake-zit" <<'EOF'
#!/bin/sh
if [ "${FAKE_ZIT_EMPTY:-0}" = "1" ]; then
    exit 0
fi
printf '{"argv":['
first=1
for a in "$@"; do
    [ "$first" = 0 ] && printf ','
    first=0
    printf '"%s"' "$a"
done
printf ']}\n'
EOF
chmod +x "$T/fake-zit"

# Stub older zit binary that rejects --semantic with exit 2 like zit <= 0.14.22.
cat > "$T/old-zit" <<'EOF'
#!/bin/sh
cmd=$1
[ "$cmd" = "blame" ] && cmd="annotate"
printf "zit %s: unknown option '--semantic'\ntry 'zit %s --help'\n" "$cmd" "$cmd" >&2
exit 2
EOF
chmod +x "$T/old-zit"

n=0
run_alpha_with() {
    zit_bin=$1
    shift
    n=$((n + 1))
    DB="$T/$n.sqlite"
    WS="$T/ws$n"
    mkdir -p "$WS"
    printf 'tool raw alpha %s\ntext done\n' "$1" > "$T/script"
    shift
    "$PIC" --db "$DB" --workspace "$WS" submit job alpha > /dev/null
    PIC_ZIT_BIN="$zit_bin" "$PIC" --db "$DB" --workspace "$WS" "$@" run --script "$T/script" > /dev/null 2>&1 || :
    "$PIC" --db "$DB" --workspace "$WS" dump | awk '/^entry [0-9]+ [0-9]+ tool_result/ { on = 1; sub(/^[^|]*\| ?/, ""); print; next }
        /^(entry|effect|generation|submission) / { on = 0 } on { print }' > "$T/out"
}
run_alpha() {
    run_alpha_with "$T/fake-zit" "$@"
}
has() { grep -qF -- "$1" "$T/out" || { cat "$T/out" >&2; fail "$2: missing '$1'"; }; }

# 1. Off by default unless chosen via --tools +alpha
run_alpha '{"action":"index"}'
has "Tool alpha not found" "default off"
printf 'PASS: alpha is off by default\n'

# 2. index with under and version
run_alpha '{"action":"index","under":"src/","version":"trunk"}' --tools +alpha
has '"alpha","index","--json","--under=src/","--","trunk"' "index argv"
printf 'PASS: alpha index forwards --json, --under, and version\n'

# 3. locate with target, repo, and limit
run_alpha '{"action":"locate","target":"src/a.zig","repo":"/tmp/repo","limit":5}' --tools +alpha
has '"alpha","-R","/tmp/repo","locate","--json","--limit=5","--","src/a.zig"' "locate argv"
printf 'PASS: alpha locate forwards --json, -R, --limit, and target\n'

# 4. log with --no-noise and --lang=c inside read-only permission mode
run_alpha '{"action":"log","path":"althttpd.c","no_noise":true,"lang":"c"}' --tools +alpha --permission-mode read-only
has '"alpha","log","--json","--lang=c","--no-noise","--","althttpd.c"' "log read-only"
printf 'PASS: alpha log passes --no-noise and is allowed in read-only mode\n'

# 5. Pairwise blame with rev_a, rev_b, path stays on `zit alpha blame --json`
run_alpha '{"action":"blame","rev_a":"abc123","rev_b":"def456","path":"src/main.zig"}' --tools +alpha
has '"alpha","blame","--json","--","abc123","def456","src/main.zig"' "pairwise blame argv"
printf 'PASS: alpha blame with rev_a/rev_b forwards to zit alpha blame --json\n'

# 6. Native per-line semantic blame with path only (in read-only mode)
run_alpha '{"action":"blame","path":"src/main.c"}' --tools +alpha --permission-mode read-only
has '"blame","--semantic","--","src/main.c"' "semantic blame argv"
printf 'PASS: alpha blame without rev_a/rev_b runs zit blame --semantic\n'

# 7. Native per-line semantic blame with repo, limit, version
run_alpha '{"action":"blame","path":"src/main.c","version":"trunk","limit":15,"repo":"/tmp/repo"}' --tools +alpha
has '"blame","-R","/tmp/repo","--semantic","-n","15","--","src/main.c","trunk"' "semantic blame opts"
printf 'PASS: alpha blame forwards -R, -n, path, and version to zit blame --semantic\n'

# 8. Native semantic diff on working tree (no args, read-only mode)
run_alpha '{"action":"diff"}' --tools +alpha --permission-mode read-only
has '"diff","--semantic"' "semantic diff worktree"
printf 'PASS: alpha diff runs zit diff --semantic in read-only mode\n'

# 9. Native semantic diff with rev_a..rev_b, path, brief, repo
run_alpha '{"action":"diff","rev_a":"abc123","rev_b":"def456","path":"src/alpha.c","brief":true,"repo":"/tmp/repo"}' --tools +alpha
has '"diff","-R","/tmp/repo","--semantic","--brief","--from","abc123","--to","def456","src/alpha.c"' "semantic diff range"
printf 'PASS: alpha diff forwards -R, --brief, --from/--to, and path\n'

# 10. Native semantic diff with version (--checkin) and branch (--branch)
run_alpha '{"action":"diff","version":"abc123","path":"src/"}' --tools +alpha
has '"diff","--semantic","--checkin","abc123","src/"' "semantic diff checkin"
run_alpha '{"action":"diff","branch":"feat"}' --tools +alpha
has '"diff","--semantic","--branch","feat"' "semantic diff branch"
printf 'PASS: alpha diff forwards --checkin and --branch\n'

# 11. Empty semantic diff reports cleanly
FAKE_ZIT_EMPTY=1 run_alpha '{"action":"diff"}' --tools +alpha
has "(no semantic differences)" "empty diff"
printf 'PASS: alpha diff reports empty output cleanly\n'

# 12. Validation errors refused cleanly without running zit
run_alpha '{"action":"blame","rev_a":"abc123"}' --tools +alpha
has "blame needs both rev_a and rev_b" "blame partial range"
run_alpha '{"action":"blame"}' --tools +alpha
has "blame needs path" "blame missing path"
run_alpha '{"action":"diff","rev_a":"abc123"}' --tools +alpha
has "diff needs both rev_a and rev_b" "diff partial range"
run_alpha '{"action":"diff","version":"abc123","branch":"feat"}' --tools +alpha
has "diff accepts at most one of rev_a/rev_b, version, or branch" "diff conflicting selectors"
run_alpha '{"action":"diff","path":"--brief"}' --tools +alpha
has "diff path cannot start with '-'" "diff dash path"
printf 'PASS: alpha validates blame and diff arguments\n'

# 13. Older zit binary lacking --semantic gives a clear actionable error
run_alpha_with "$T/old-zit" '{"action":"diff"}' --tools +alpha
has "is not supported by this zit binary" "old zit diff error"
has "PIC_ZIT_BIN" "old zit diff hint"
run_alpha_with "$T/old-zit" '{"action":"blame","path":"src/main.c"}' --tools +alpha
has "is not supported by this zit binary" "old zit blame error"
has "PIC_ZIT_BIN" "old zit blame hint"
printf 'PASS: alpha reports clear error when zit lacks --semantic\n'
