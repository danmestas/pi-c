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

# ---- Sparse declaration slice (action: "slice") ----

not_has() {
    if grep -qF -- "$1" "$T/out"; then
        cat "$T/out" >&2
        fail "$2: unexpected '$1'"
    fi
}

# Stub zit for slice tests: reads JSON response from $SLICE_JSON_FILE, optionally exits $SLICE_RC.
cat > "$T/slice-zit" <<'EOF'
#!/bin/sh
if [ -n "${SLICE_ARGV_LOG:-}" ]; then
    printf '%s\n' "$@" > "$SLICE_ARGV_LOG"
fi
if [ -n "${SLICE_JSON_FILE:-}" ] && [ -f "$SLICE_JSON_FILE" ]; then
    cat "$SLICE_JSON_FILE"
fi
exit "${SLICE_RC:-0}"
EOF
chmod +x "$T/slice-zit"

run_slice_in() {
    ws_dir=$1
    json_input=$2
    shift 2
    n=$((n + 1))
    DB="$T/$n.sqlite"
    printf 'tool raw alpha %s\ntext done\n' "$json_input" > "$T/script"
    "$PIC" --db "$DB" --workspace "$ws_dir" submit job alpha > /dev/null
    PIC_ZIT_BIN="${SLICE_BIN:-$T/slice-zit}" "$PIC" --db "$DB" --workspace "$ws_dir" "$@" run --script "$T/script" > /dev/null 2>&1 || :
    "$PIC" --db "$DB" --workspace "$ws_dir" dump | awk '/^entry [0-9]+ [0-9]+ tool_result/ { on = 1; sub(/^[^|]*\| ?/, ""); print; next }
        /^(entry|effect|generation|submission) / { on = 0 } on { print }' > "$T/out"
}

# 14. C sparse slice: renamed clones across 2 files, read-only header closure once per file,
#     no unrelated function bodies, works in read-only permission mode.
SWS="$T/slice_ws"
mkdir -p "$SWS/src"
cat > "$SWS/src/a.c" <<'EOF'
#include <stdint.h>
#include "local.h"

#define SCALE 10
#define ADD_SCALED(a, b) \
    ((a) + (b) * SCALE)

typedef int64_t score_t;

struct Config {
    int limit;
    int (*cb)(int x);
};

enum Mode {
    MODE_FAST = 0,
    MODE_SAFE = 1
};

union TagVal {
    int i;
    double d;
};

static const int BASE_OFFSET = 4;
extern int global_seed;
static const char *unrelated_proto(int x);

static const char *unrelated_static_const_fn(int x) {
    return x ? "UNRELATED_STATIC_CONST_BODY" : "NONE";
}

static int unrelated_c_fn(int k) {
    int secret_marker = k * 999;
    return secret_marker;
}

score_t compute_alpha(int val) {
    int tmp = val + SCALE;
    return tmp * BASE_OFFSET;
}

score_t compute_alpha_dup(int input_n) {
    int acc = input_n + SCALE;
    return acc * BASE_OFFSET;
}
EOF

cat > "$SWS/src/b.c" <<'EOF'
#include <stdint.h>
#define SCALE_B 10
static const int BASE_B = 4;

int unrelated_other_c(void) {
    return 1234567;
}

int64_t compute_beta(int x) {
    int res = x + SCALE_B;
    return res * BASE_B;
}
EOF

cat > "$T/slice_c.json" <<'EOF'
{"cmd":"locate","target":"aabbccdd1122","matches":3,"query_us":15,"sites":[
  {"path":"src/a.c","start_line":38,"end_line":41,"kind":"EXACT","tokens":18,"alpha_hash":"aabbccdd1122334455667788","alpha_val_hash":"111111111111111111111111"},
  {"path":"src/b.c","start_line":9,"end_line":12,"kind":"VARIANT","tokens":18,"alpha_hash":"aabbccdd1122334455667788","alpha_val_hash":"222222222222222222222222"},
  {"path":"src/a.c","start_line":43,"end_line":46,"kind":"VARIANT","tokens":18,"alpha_hash":"aabbccdd1122334455667788","alpha_val_hash":"333333333333333333333333"}
]}
EOF

SLICE_JSON_FILE="$T/slice_c.json" SLICE_ARGV_LOG="$T/argv_c" \
    run_slice_in "$SWS" '{"action":"slice","hash":"aabbccdd1122"}' --tools +alpha --permission-mode read-only
grep -qxF -- "locate" "$T/argv_c" || fail "slice did not invoke locate"
grep -qxF -- "--json" "$T/argv_c" || fail "slice did not pass --json"
grep -qxF -- "aabbccdd1122" "$T/argv_c" || fail "slice did not forward hash target"
has "alpha slice: aabbccdd1122 (3 matches across 2 files, alpha_hash=aabbccdd1122334455667788)" "C slice summary"
has "[read-only header: src/a.c]" "C header a.c"
has "[read-only header: src/b.c]" "C header b.c"
[ "$(grep -cF '[read-only header: src/a.c]' "$T/out")" -eq 1 ] || fail "src/a.c header should appear once"
has "#include <stdint.h>" "C include"
has "#define SCALE 10" "C define"
has "#define ADD_SCALED(a, b)" "C multiline define"
has "typedef int64_t score_t;" "C typedef"
has "struct Config {" "C struct"
has "enum Mode {" "C enum"
has "union TagVal {" "C union"
has "static const int BASE_OFFSET = 4;" "C static const"
has "extern int global_seed;" "C extern"
has "=== src/a.c:38-41 (EXACT) ===" "C slice a.c #1 header"
has "score_t compute_alpha(int val)" "C slice a.c #1 body"
has "=== src/a.c:43-46 (VARIANT) ===" "C slice a.c #2 header"
has "score_t compute_alpha_dup(int input_n)" "C slice a.c #2 body"
has "=== src/b.c:9-12 (VARIANT) ===" "C slice b.c header"
has "int64_t compute_beta(int x)" "C slice b.c body"
not_has "UNRELATED_STATIC_CONST_BODY" "C static const fn body excluded"
not_has "unrelated_proto" "C prototype excluded"
not_has "secret_marker" "C unrelated fn body excluded"
not_has "1234567" "C unrelated b.c fn body excluded"
printf 'PASS: alpha slice returns C renamed clones with compact read-only headers\n'

# 15. C sparse slice with include_headers: false omits headers completely
SLICE_JSON_FILE="$T/slice_c.json" \
    run_slice_in "$SWS" '{"action":"slice","target":"src/a.c","include_headers":false}' --tools +alpha
not_has "[read-only header:" "C include_headers=false omits header"
not_has "#define SCALE 10" "C include_headers=false omits defines"
has "=== src/a.c:38-41 (EXACT) ===" "C include_headers=false keeps slice a"
has "=== src/b.c:9-12 (VARIANT) ===" "C include_headers=false keeps slice b"
printf 'PASS: alpha slice respects include_headers=false on C files\n'

# 16. Zig sparse slice: @import, const/var, pub const/pub var, struct/enum/union without method bodies
cat > "$SWS/src/alpha.zig" <<'EOF'
const std = @import("std");
pub const SCALE: i64 = 10;
var local_count: usize = 0;
pub var pub_flag: bool = false;

pub const Vec2 = struct {
    x: i64,
    y: i64,

    pub fn unrelatedMethod(self: Vec2) i64 {
        const zig_method_secret = self.x + self.y;
        return zig_method_secret;
    }
};

pub const Kind = enum {
    fast,
    safe,

    pub fn isFast(self: Kind) bool {
        const zig_enum_secret = self == .fast;
        return zig_enum_secret;
    }
};

pub fn unrelatedHelper(v: i64) i64 {
    const zig_unrelated_secret = v * 77;
    return zig_unrelated_secret;
}

pub fn computeA(val: i64) i64 {
    const tmp = val + SCALE;
    return tmp * 3;
}
EOF

cat > "$SWS/src/beta.zig" <<'EOF'
const std = @import("std");
const FACTOR: i64 = 10;

fn privateUnrelated(z: i64) i64 {
    return z - 888;
}

pub fn computeB(num: i64) i64 {
    const acc = num + FACTOR;
    return acc * 3;
}
EOF

cat > "$T/slice_zig.json" <<'EOF'
{"cmd":"locate","target":"src/alpha.zig","matches":2,"query_us":9,"sites":[
  {"path":"src/alpha.zig","start_line":31,"end_line":34,"kind":"EXACT","tokens":14,"alpha_hash":"ffeeddcc0011223344556677","alpha_val_hash":"aaaaaaaaaaaaaaaaaaaaaaaa"},
  {"path":"src/beta.zig","start_line":8,"end_line":11,"kind":"VARIANT","tokens":14,"alpha_hash":"ffeeddcc0011223344556677","alpha_val_hash":"bbbbbbbbbbbbbbbbbbbbbbbb"}
]}
EOF

SLICE_JSON_FILE="$T/slice_zig.json" \
    run_slice_in "$SWS" '{"action":"slice","path":"src/alpha.zig","line":32}' --tools +alpha --permission-mode read-only
has "[read-only header: src/alpha.zig]" "Zig header alpha.zig"
has "[read-only header: src/beta.zig]" "Zig header beta.zig"
has 'const std = @import("std");' "Zig @import"
has "pub const SCALE: i64 = 10;" "Zig pub const"
has "var local_count: usize = 0;" "Zig var"
has "pub var pub_flag: bool = false;" "Zig pub var"
has "pub const Vec2 = struct {" "Zig struct"
has "x: i64," "Zig struct field"
has "pub const Kind = enum {" "Zig enum"
has "=== src/alpha.zig:31-34 (EXACT) ===" "Zig slice alpha"
has "pub fn computeA(val: i64) i64" "Zig slice alpha body"
has "=== src/beta.zig:8-11 (VARIANT) ===" "Zig slice beta"
has "pub fn computeB(num: i64) i64" "Zig slice beta body"
not_has "zig_method_secret" "Zig struct method body excluded"
not_has "zig_enum_secret" "Zig enum method body excluded"
not_has "zig_unrelated_secret" "Zig top-level unrelated fn excluded"
not_has "888" "Zig beta unrelated fn excluded"
printf 'PASS: alpha slice returns Zig renamed clones with clean read-only headers\n'

SLICE_JSON_FILE="$T/slice_zig.json" \
    run_slice_in "$SWS" '{"action":"slice","symbol":"src/alpha.zig","include_headers":false}' --tools +alpha
not_has "[read-only header:" "Zig include_headers=false omits headers"
has "pub fn computeB(num: i64) i64" "Zig include_headers=false keeps clones"
printf 'PASS: alpha slice respects include_headers=false on Zig files\n'

# 17. Per-file header closure capped at 4 KB while keeping matched slice intact
{
    k=1
    while [ "$k" -le 180 ]; do
        printf '#define LONG_HEADER_CONSTANT_%03d 0x12345678u\n' "$k"
        k=$((k + 1))
    done
    printf 'int big_hdr_target(int x) {\n    return x + 1;\n}\n'
} > "$SWS/src/big.c"
cat > "$T/slice_big.json" <<'EOF'
{"cmd":"locate","target":"src/big.c","matches":1,"query_us":4,"sites":[
  {"path":"src/big.c","start_line":181,"end_line":183,"kind":"EXACT","tokens":10,"alpha_hash":"123456781234567812345678"}
]}
EOF
SLICE_JSON_FILE="$T/slice_big.json" \
    run_slice_in "$SWS" '{"action":"slice","path":"src/big.c"}' --tools +alpha
has "[read-only header: src/big.c]" "big header section"
has "[header truncated at 4096 bytes]" "4 KB header cap"
has "int big_hdr_target(int x)" "slice kept after header truncation"
printf 'PASS: alpha slice caps per-file header closure at 4 KB\n'

# 18. Multi-hash path+line disambiguation picks the declaration enclosing `line` and its clone
cat > "$T/slice_multi.json" <<'EOF'
{"cmd":"locate","target":"src/a.c","matches":3,"query_us":7,"sites":[
  {"path":"src/a.c","start_line":33,"end_line":36,"kind":"EXACT","tokens":10,"alpha_hash":"000000000000000000000001"},
  {"path":"src/a.c","start_line":38,"end_line":41,"kind":"EXACT","tokens":18,"alpha_hash":"aabbccdd1122334455667788"},
  {"path":"src/b.c","start_line":9,"end_line":12,"kind":"VARIANT","tokens":18,"alpha_hash":"aabbccdd1122334455667788"}
]}
EOF
SLICE_JSON_FILE="$T/slice_multi.json" \
    run_slice_in "$SWS" '{"action":"slice","path":"src/a.c","line":39,"include_headers":false}' --tools +alpha
has "compute_alpha(int val)" "line picks matching block"
has "compute_beta(int x)" "line keeps clone sharing alpha_hash"
not_has "unrelated_c_fn" "line drops other alpha_hash"
printf 'PASS: alpha slice uses line to disambiguate multi-hash locate results\n'

# 19. Security: path traversal and symlink escapes are refused cleanly
printf 'TOP_SECRET_OUTSIDE_FILE\n' > "$T/outside.c"
ln -s "$T/outside.c" "$SWS/src/escape_link.c"

run_slice_in "$SWS" '{"action":"slice","path":"../outside.c"}' --tools +alpha
has "refused unsafe path" "input .. path refused"
not_has "TOP_SECRET_OUTSIDE_FILE" "input .. path not read"

run_slice_in "$SWS" '{"action":"slice","target":"../outside.c"}' --tools +alpha
has "refused unsafe path" "input .. target refused"

cat > "$T/slice_trav.json" <<'EOF'
{"cmd":"locate","target":"src/a.c","matches":1,"sites":[
  {"path":"../outside.c","start_line":1,"end_line":1,"kind":"EXACT"}
]}
EOF
SLICE_JSON_FILE="$T/slice_trav.json" \
    run_slice_in "$SWS" '{"action":"slice","target":"src/a.c"}' --tools +alpha
has "refused unsafe path" "site .. traversal refused"
not_has "TOP_SECRET_OUTSIDE_FILE" "site .. traversal not read"

cat > "$T/slice_abs.json" <<'EOF'
{"cmd":"locate","target":"src/a.c","matches":1,"sites":[
  {"path":"/etc/passwd","start_line":1,"end_line":1,"kind":"EXACT"}
]}
EOF
SLICE_JSON_FILE="$T/slice_abs.json" \
    run_slice_in "$SWS" '{"action":"slice","target":"src/a.c"}' --tools +alpha
has "refused unsafe path" "site absolute path refused"

cat > "$T/slice_sym.json" <<'EOF'
{"cmd":"locate","target":"src/a.c","matches":1,"sites":[
  {"path":"src/escape_link.c","start_line":1,"end_line":1,"kind":"EXACT"}
]}
EOF
SLICE_JSON_FILE="$T/slice_sym.json" \
    run_slice_in "$SWS" '{"action":"slice","target":"src/a.c"}' --tools +alpha
has "refused unsafe path" "symlink escape refused"
not_has "TOP_SECRET_OUTSIDE_FILE" "symlink escape not read"
printf 'PASS: alpha slice blocks .. traversal, absolute paths, and symlink escapes\n'

# 20. Clean error handling: invalid args, zero matches, index error, missing zit binary
run_slice_in "$SWS" '{"action":"slice"}' --tools +alpha
has "slice needs target, path, hash, or symbol" "slice missing target"
run_slice_in "$SWS" '{"action":"slice","path":"src/a.c","line":0}' --tools +alpha
has "slice line must be a positive integer" "slice zero line"
run_slice_in "$SWS" '{"action":"slice","path":"src/a.c","line":-5}' --tools +alpha
has "slice line must be a positive integer" "slice negative line"

cat > "$T/slice_zero.json" <<'EOF'
{"cmd":"locate","target":"deadbeef1234","matches":0,"query_us":3,"sites":[]}
EOF
SLICE_JSON_FILE="$T/slice_zero.json" SLICE_RC=1 \
    run_slice_in "$SWS" '{"action":"slice","hash":"deadbeef1234"}' --tools +alpha
has "slice found 0 matches" "zero matches exit 1"
SLICE_JSON_FILE="$T/slice_zero.json" SLICE_RC=0 \
    run_slice_in "$SWS" '{"action":"slice","hash":"deadbeef1234"}' --tools +alpha
has "slice found 0 matches" "zero matches exit 0"

cat > "$T/slice_noindex.txt" <<'EOF'
zit alpha locate: no indexed block found for 'src/missing.c'
EOF
SLICE_JSON_FILE="$T/slice_noindex.txt" SLICE_RC=1 \
    run_slice_in "$SWS" '{"action":"slice","path":"src/missing.c"}' --tools +alpha
has "no indexed block found" "index error surfaced"

SLICE_BIN="$T/no-such-zit" \
    run_slice_in "$SWS" '{"action":"slice","target":"src/a.c"}' --tools +alpha
has "failed to run" "missing zit binary"
printf 'PASS: alpha slice handles invalid args, zero matches, index errors, and missing zit cleanly\n'

# 21. Deduplication, first-appearance ordering, no-trailing-newline, empty file, and out-of-range lines
printf 'line_one\nline_two_no_nl' > "$SWS/src/nonl.c"
: > "$SWS/src/empty.c"
cat > "$T/slice_edges.json" <<'EOF'
{"cmd":"locate","target":"edgecase","matches":6,"sites":[
  {"path":"src/nonl.c","start_line":2,"end_line":2,"kind":"EXACT"},
  {"path":"src/empty.c","start_line":1,"end_line":1,"kind":"EXACT"},
  {"path":"src/nonl.c","start_line":2,"end_line":2,"kind":"EXACT"},
  {"path":"src/nonl.c","start_line":3,"end_line":3,"kind":"EXACT"},
  {"path":"src/empty.c","start_line":2,"end_line":2,"kind":"EXACT"},
  {"path":"src/nonl.c","start_line":1,"end_line":5,"kind":"EXACT"}
]}
EOF
SLICE_BIN= SLICE_RC=0 SLICE_JSON_FILE="$T/slice_edges.json" \
    run_slice_in "$SWS" '{"action":"slice","target":"edgecase","include_headers":false}' --tools +alpha
has "=== src/nonl.c:2-2 (EXACT) ===" "no-nl line 2 header"
has "line_two_no_nl" "no-nl line 2 body"
has "[lines 3-3 out of range for src/nonl.c]" "no-nl line 3 out of range"
has "=== src/nonl.c:1-5 (EXACT) ===" "no-nl clamped end_line header"
has "=== src/empty.c:1-1 (EXACT) ===" "empty file line 1 ok"
has "[lines 2-2 out of range for src/empty.c]" "empty file line 2 out of range"
# Duplicate src/nonl.c:2-2 appears only once in the formatted output.
cnt=$(grep -cF -- '=== src/nonl.c:2-2 (EXACT) ===' "$T/out")
[ "$cnt" = "1" ] || fail "duplicate site emitted $cnt times"
printf 'PASS: alpha slice deduplicates interleaved ranges and handles EOF edge cases\n'
