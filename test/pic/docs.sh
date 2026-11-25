#!/bin/sh
# The reference in docs/reference/ against the code: every flag, setting,
# environment variable, slash command, RPC command, JSON event and hook event
# named in src/ has a row (or a line in test/pic/docs.allow), and every row
# names something the code has. Also the README's budget, relative links, and
# the key table in docs/reference/keys.md, which is generated from
# src/tui/keymap.c, that docs/README.md links every manual, dev and design page, and that every
# provider and subcommand is documented somewhere.
#
#   sh test/pic/docs.sh          check
#   sh test/pic/docs.sh --keys   print the generated key table
set -eu
cd "$(dirname -- "$0")/../.."
REF=docs/reference
ALLOW=test/pic/docs.allow
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-docs.XXXXXX")
trap 'rm -rf -- "$T"' EXIT HUP INT TERM
export HOME="$T/home" PIC_TEST_PRIVATE_HOME=1 # pic --help below: never the real ~/.pic
mkdir "$HOME"
failed=0
err() { printf 'docs: %s\n' "$*" >&2; failed=1; }

# The bindings in keymap.c's defs[]: action, default keys, description.
# A macro's keys are its first #define (the macOS one).
keys_table() {
    awk '
    /^#define [A-Z_]+ \{/ && !($2 in mac) { v = $0; sub(/^#define [A-Z_]+ /, "", v); mac[$2] = v }
    /static const action_def defs\[\] = \{/ { on = 1; next }
    on && /^\};/ { on = 0 }
    on && /^    \{"/ {
        line = $0
        sub(/^    \{"/, "", line); name = line; sub(/".*/, "", name)
        sub(/^[^"]*", /, "", line)
        if (line ~ /^\{/) { keys = line; sub(/\}.*/, "", keys); sub(/^\{/, "", keys); line = substr(line, index(line, "}") + 3) }
        else { m = line; sub(/,.*/, "", m); keys = mac[m]; gsub(/[{}]/, "", keys); line = substr(line, length(m) + 3) }
        desc = line; sub(/^"/, "", desc); sub(/", [A-Z_]+, [A-Z_0-9]+\},?$/, "", desc)
        inert = line ~ /", NO_KIND, /
        gsub(/"/, "", keys); gsub(/, /, ", ", keys)
        if (keys == "NULL") keys = "none"
        if (inert) desc = desc " (accepted; pic has no view for it)"
        printf "| `%s` | %s | %s |\n", name, keys, desc
    }' src/tui/keymap.c
}

if [ "${1:-}" = --keys ]; then
    printf '| Action | Default keys | What it does |\n|---|---|---|\n'
    keys_table
    exit 0
fi

# The names in the first column of FILE's tables (backticked tokens), one per
# line; header rows (those followed by |---) are skipped.
rows() {
    awk '
    /^\|/ { if (prev != "" && $0 !~ /^\|[-| ]+$/) emit(prev); prev = ($0 ~ /^\|[-| ]+$/) ? "" : $0; next }
    { if (prev != "") emit(prev); prev = "" }
    END { if (prev != "") emit(prev) }
    function emit(r,   cell, t) {
        cell = r; sub(/^\| */, "", cell); sub(/ *\|.*/, "", cell)
        while (match(cell, /`[^`]+`/)) { t = substr(cell, RSTART + 1, RLENGTH - 2); print t; cell = substr(cell, RSTART + RLENGTH) }
    }' "$1" | LC_ALL=C sort -u
}

allowed() { awk -v n="$1" '$1 == n { f = 1 } END { exit !f }' "$ALLOW"; }

# check KIND FILE CODE-LIST: each name the code has needs a row or an allow
# line; each row must name something the code has.
check() {
    kind=$1 file=$2 code=$3
    rows "$file" > "$T/rows"
    while IFS= read -r n; do
        grep -qxF -- "$n" "$T/rows" || allowed "$n" || err "$kind $n has no row in $file (or line in $ALLOW)"
    done < "$code"
    while IFS= read -r n; do
        grep -qxF -- "$n" "$code" || code_has_row "$kind" "$n" || err "$file names $kind $n, which src/ does not have"
    done < "$T/rows"
}

# A row the code-side search cannot list but the code still has: a dotted
# setting whose parent is a setting and whose parts appear in src/, or a
# variable pic sets (PIC_HOOK=1).
code_has_row() {
    case "$1:$2" in
    setting:*.*)
        grep -qxF -- "${2%%.*}" "$T/settings" || return 1
        grep -rqF -- "\"${2#*.}\"" src || grep -rqF -- "\$.${2#*.}" src || grep -rqF -- "\"\$.${2#*.}\"" src ;;
    env:*) grep -rqF -- "\"$2=" src ;;
    *) return 1 ;;
    esac
}

grep -ohE '"--?[a-z][a-z0-9-]*"' src/main.c src/procs.c | tr -d '"' | LC_ALL=C sort -u > "$T/flags"
{
    grep -rhoE '(^|[^a-z_])((pic|cl)_setting(_set(_json)?)?|set_setting|setting|fs_setting)\("[A-Za-z][A-Za-z.]*"' src |
        sed -E 's/.*\("//; s/"$//'
    grep -hoE 'bench_value\([a-z_]+, "[A-Z_]+", "[A-Za-z]+"' src/main.c | sed -E 's/.*, "//; s/"$//'
    grep -rhoE '"thinkingLevel:%s"' src | sed 's/%s"/MODEL/; s/^"//'
    grep -rhoE '"activeKey:%s"' src | sed 's/%s"/PROVIDER/; s/^"//'
    grep -rhoE '"keyFor:%s"' src | sed 's/%s"/PATTERN/; s/^"//'
    grep -rhoE '"profile:%s"' src | sed 's/%s"/NAME/; s/^"//'
    grep -rhoE '#define [A-Z_]+_KEY "[a-z._]+"' src | sed -E 's/.* "//; s/"$//'
    sed -n 's/^    {"\([A-Za-z.]*\)", "[^"]*", .*/\1/p' src/settings.c
} | LC_ALL=C sort -u > "$T/settings"
# The settings list (src/settings.c): each row's id and default; the default
# must be the one settings.md gives (a worked-out default, "", is not compared).
sed -n 's/^    {"\([A-Za-z.]*\)", "\([^"]*\)", .*/\1	\2/p' src/settings.c > "$T/list"
{
    grep -rhoE 'getenv\("[A-Za-z_0-9]+"\)' src | sed -E 's/getenv\("//; s/"\)//'
    grep -rhoE '"PIC?_[A-Z_0-9]+"' src | tr -d '"'
    grep -rhoE '"[A-Z][A-Z0-9_]*_API_KEY"|"HF_TOKEN"' src | tr -d '"'
} | LC_ALL=C sort -u > "$T/env"
{
    awk '/\} commands\[\] = \{/ { on = 1; next } on && /^\};/ { on = 0 } on && /^    \{"/ { s = $0; sub(/^    \{"/, "", s); sub(/".*/, "", s); print "/" s }' src/tui/app.c
    grep -ohE 'strcmp\(line, "/[a-z-]+"' src/tui/app.c | sed -E 's/.*"(\/[a-z-]+)"/\1/'
    grep -qF 'strncmp(line, "/skill:"' src/tui/app.c && echo '/skill:NAME'
} | LC_ALL=C sort -u > "$T/slash"
{
    grep -ohE 'strcmp\(type, "[a-z_]+"' src/rpc.c | sed -E 's/.*"([a-z_]+)"/\1/'
    # The components' commands (rpc.h's pic_rpc_command).
    grep -rhoE 'pic_rpc_command [a-z_]+ = \{"[a-z_]+"' src | sed -E 's/.*\{"([a-z_]+)"/\1/'
} | LC_ALL=C sort -u > "$T/rpc"
{
    grep -hoE '\\"type\\":\\"[a-z_]+' src/events.c src/rpc.c | sed 's/.*\\"//'
    grep -rhoE "json_object\('type', ?'[a-z_]+_(update|returned)'" src | sed -E "s/.*'([a-z_]+)'$/\1/"
} | LC_ALL=C sort -u > "$T/events"
grep -rhoE '(is\(event, |fire_init\(&f, |pic_hooks_has\([a-z>.-]+, |pic_hooks_ask\(s, |f\.event = )"[A-Z][A-Za-z]+"' src |
    sed -E 's/.*"([A-Za-z]+)"$/\1/' | LC_ALL=C sort -u > "$T/hooks"

for f in "$T/flags" "$T/settings" "$T/env" "$T/slash" "$T/rpc" "$T/events" "$T/hooks"; do
    [ -s "$f" ] || err "found no names for $(basename "$f") in src/: the search is out of date"
done
check flag "$REF/cli.md" "$T/flags"
check setting "$REF/settings.md" "$T/settings"
check env "$REF/env.md" "$T/env"
check "slash command" "$REF/slash.md" "$T/slash"
check "RPC command" "$REF/rpc-commands.md" "$T/rpc"
check event "$REF/events.md" "$T/events"
check "hook event" "$REF/hook-events.md" "$T/hooks"
[ "$(wc -l < "$T/list" | tr -d ' ')" -ge 30 ] || err "found no settings list in src/settings.c: the search is out of date"
while IFS='	' read -r n def; do
    [ -n "$def" ] || continue
    doc=$(awk -F' [|] ' -v n="$n" 'index($1, "| `" n "`") == 1 && length($1) == length(n) + 4 { print $3 }' "$REF/settings.md")
    [ "$doc" = "$def" ] || err "$REF/settings.md gives $n the default '$doc'; the settings list (src/settings.c) has '$def'"
done < "$T/list"

# An allow line must name something src/ still has, and give a reason.
while read -r n reason; do
    case "$n" in ''|'#'*) continue ;; esac
    [ -n "$reason" ] || err "$ALLOW: $n has no reason"
    grep -rqF -- "$n" src || err "$ALLOW: $n is not in src/ any more"
done < "$ALLOW"

# The key table is generated: docs/reference/keys.md holds keys_table's output
# between its markers.
awk '/<!-- keys:begin -->/ { on = 1; next } /<!-- keys:end -->/ { on = 0 } on' "$REF/keys.md" | sed '1,2d' > "$T/keys.doc"
keys_table > "$T/keys.gen"
if ! cmp -s "$T/keys.doc" "$T/keys.gen"; then
    err "$REF/keys.md's key table differs from src/tui/keymap.c; regenerate it with: sh test/pic/docs.sh --keys"
    diff "$T/keys.doc" "$T/keys.gen" >&2 || true
fi
# The hand-written rows of keys.md name actions keymap.c has.
awk '/<!-- keys:begin -->/ { exit } { print }' "$REF/keys.md" > "$T/keys.hand"
rows "$T/keys.hand" | grep -E '^(app|tui)\.' | while IFS= read -r n; do
    grep -qF -- "\"$n\"" src/tui/keymap.c || printf '%s\n' "$n"
done > "$T/keys.stale"
[ ! -s "$T/keys.stale" ] || err "$REF/keys.md names actions keymap.c does not have: $(tr '\n' ' ' < "$T/keys.stale")"

# The README is the front door, not the manual.
lines=$(wc -l < README.md | tr -d ' ')
bytes=$(wc -c < README.md | tr -d ' ')
[ "$lines" -le 90 ] || err "README.md is $lines lines; the budget is 90 (move text to docs/manual/)"
[ "$bytes" -le 6000 ] || err "README.md is $bytes bytes; the budget is 6000 (move text to docs/manual/)"
awk 'length($0) > 300 { printf "docs: README.md:%d is %d characters; the budget is 300\n", NR, length($0); bad = 1 } END { exit bad }' README.md >&2 || failed=1
! grep -n '^ *|' README.md >&2 || err "README.md has a table; tables go in docs/reference/"

# Relative links resolve. Links into reference/pi/ (a local checkout, not in
# the repository) and outside the repository are not checked.
find README.md AGENTS.md docs -name '*.md' -type f | LC_ALL=C sort | while IFS= read -r f; do
    grep -oE '\]\([^)[:space:]]+\)' "$f" | sed -E 's/^\]\(//; s/\)$//; s/#.*//' | while IFS= read -r t; do
        case "$t" in ''|*:*|/*) continue ;; esac
        # The target relative to the repository root, resolved lexically.
        p=$(printf '%s/%s\n' "$(dirname -- "$f")" "$t" | awk -F/ '{
            n = 0
            for (i = 1; i <= NF; i++) {
                if ($i == "" || $i == ".") continue
                if ($i == "..") { if (n == 0) { print "OUTSIDE"; exit } n--; continue }
                part[++n] = $i
            }
            s = ""; for (i = 1; i <= n; i++) s = s (i > 1 ? "/" : "") part[i]; print s
        }')
        case "$p" in OUTSIDE|reference/pi|reference/pi/*) continue ;; esac
        [ -e "$p" ] || printf '%s: %s\n' "$f" "$t"
    done
done > "$T/links"
[ ! -s "$T/links" ] || err "broken relative links:
$(cat "$T/links")"

# Every page under docs/manual/, docs/dev/ and docs/design/ is linked from docs/README.md.
for f in docs/manual/*.md docs/dev/*.md docs/design/*.md; do
    rel=${f#docs/}
    grep -qE "\]\($rel(#[^)]*)?\)" docs/README.md || err "docs/README.md does not link $rel"
done

# Every provider pic supports (the table in src/models.c) is named in README.md or
# docs/manual/models.md, and every top-level subcommand in `pic --help` is named in README.md,
# docs/manual/ or docs/reference/cli.md as `pic NAME`. The manual and reference count, so the
# README need not carry them.
sed -n '/provider_def providers\[\] = {/,/^};/p' src/models.c | sed -n 's/^ *{"\([a-z0-9_-]*\)", "http.*/\1/p' > "$T/providers"
[ -s "$T/providers" ] || err "found no providers in src/models.c: the search is out of date"
while IFS= read -r n; do
    grep -qiw -- "$n" README.md docs/manual/models.md || err "provider $n is named in neither README.md nor docs/manual/models.md"
done < "$T/providers"

PIC=${PIC:-build/pic/release/pic}
if [ -x "$PIC" ]; then
    # The synopsis lines (before "options:"): drop the description after two spaces, the
    # bracketed parts, and take the first word of each "|" alternative.
    "$PIC" --help 2>&1 | awk '/^options:/ { exit } /^  pic [^ ]/' |
        sed -E 's/^  pic +//; s/ {2,}.*//; s/\[[^]]*\]//g; s/\|/ | /g' |
        awk -F' [|] ' '{ for (i = 1; i <= NF; i++) { w = $i; sub(/^ +/, "", w); sub(/ .*/, "", w); if (w ~ /^[a-z][a-z-]*$/) print w } }' |
        LC_ALL=C sort -u > "$T/subs"
    [ -s "$T/subs" ] || err "found no subcommands in pic --help: the search is out of date"
    while IFS= read -r n; do
        grep -qE "pic $n([^a-z-]|$)" README.md docs/reference/cli.md docs/manual/*.md ||
            err "subcommand pic $n is named nowhere in README.md, docs/manual/ or docs/reference/cli.md"
    done < "$T/subs"
    # No test reaches the real ~/.pic: with PIC_TEST_PRIVATE_HOME (test/run-logged.sh sets it) a pic
    # whose HOME is the account's own refuses to start, before it opens anything.
    own=$(eval echo "~$(id -un)")
    rc=0
    HOME="$own" PIC_TEST_PRIVATE_HOME=1 "$PIC" --version > "$T/own.out" 2>&1 || rc=$?
    [ "$rc" = 70 ] && grep -qF 'a test must set a private HOME' "$T/own.out" ||
        err "a pic under PIC_TEST_PRIVATE_HOME with HOME=$own started (exit $rc): $(cat "$T/own.out")"
    PIC_TEST_PRIVATE_HOME=1 "$PIC" --version > /dev/null 2>&1 || err "a pic under PIC_TEST_PRIVATE_HOME with a private HOME refused"
else
    err "$PIC is not built, so pic --help cannot be checked (make pic)"
fi
# Every test script that runs pic gives it a HOME of its own.
for f in test/pic/*.sh test/tui/*.sh; do
    if grep -qE '"\$PIC"|\$PIC ' "$f" && ! grep -qE '(^|[ ;(])(export )?HOME=' "$f"; then
        err "$f runs pic without setting a private HOME"
    fi
done

[ "$failed" -eq 0 ] || exit 1
printf 'PASS: docs reference matches src/ (%s flags, %s settings, %s variables, %s slash, %s RPC, %s events, %s hook events), README budget, links, key table\n' \
    "$(wc -l < "$T/flags" | tr -d ' ')" "$(wc -l < "$T/settings" | tr -d ' ')" "$(wc -l < "$T/env" | tr -d ' ')" \
    "$(wc -l < "$T/slash" | tr -d ' ')" "$(wc -l < "$T/rpc" | tr -d ' ')" "$(wc -l < "$T/events" | tr -d ' ')" \
    "$(wc -l < "$T/hooks" | tr -d ' ')"
