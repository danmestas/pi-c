#!/bin/sh
# The bundled alpha tool: runs `zit alpha <action> --json` through pic_platform.run_program,
# off by default (enabled via --tools +alpha), read-only (allowed in read-only permission mode),
# and validates action arguments before spawning.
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

n=0
run_alpha() {
    n=$((n + 1))
    DB="$T/$n.sqlite"
    WS="$T/ws$n"
    mkdir -p "$WS"
    printf 'tool raw alpha %s\ntext done\n' "$1" > "$T/script"
    shift
    "$PIC" --db "$DB" --workspace "$WS" submit job alpha > /dev/null
    PIC_ZIT_BIN="$T/fake-zit" "$PIC" --db "$DB" --workspace "$WS" "$@" run --script "$T/script" > /dev/null 2>&1 || :
    "$PIC" --db "$DB" --workspace "$WS" dump | awk '/^entry [0-9]+ [0-9]+ tool_result/ { on = 1; sub(/^[^|]*\| ?/, ""); print; next }
        /^(entry|effect|generation|submission) / { on = 0 } on { print }' > "$T/out"
}
has() { grep -qF -- "$1" "$T/out" || { cat "$T/out" >&2; fail "$2: missing '$1'"; }; }

# 1. Off by default unless chosen via --tools +alpha
run_alpha '{"action":"index"}'
has "Tool alpha not found" "default off"
printf 'PASS: alpha is off by default\n'

# 2. locate with target, repo, and limit
run_alpha '{"action":"locate","target":"src/a.zig","repo":"/tmp/repo","limit":5}' --tools +alpha
has '"alpha","-R","/tmp/repo","locate","--json","--limit=5","--","src/a.zig"' "locate argv"
printf 'PASS: alpha locate forwards --json, -R, --limit, and target\n'

# 3. log with --no-noise and --lang=c inside read-only permission mode
run_alpha '{"action":"log","path":"althttpd.c","no_noise":true,"lang":"c"}' --tools +alpha --permission-mode read-only
has '"alpha","log","--json","--lang=c","--no-noise","--","althttpd.c"' "log read-only"
printf 'PASS: alpha log passes --no-noise and is allowed in read-only mode\n'

# 4. blame with rev_a, rev_b, path
run_alpha '{"action":"blame","rev_a":"abc123","rev_b":"def456","path":"src/main.zig"}' --tools +alpha
has '"alpha","blame","--json","--","abc123","def456","src/main.zig"' "blame argv"
printf 'PASS: alpha blame forwards rev_a, rev_b, and path\n'

# 5. Missing required args refused cleanly without running zit
run_alpha '{"action":"blame","rev_a":"abc123"}' --tools +alpha
has "blame needs rev_a, rev_b, and path" "blame validation"
printf 'PASS: alpha validates required arguments\n'
