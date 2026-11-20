#!/bin/sh
# The sqlite3 command pic's tests use is built from the vendored shell.c and
# sqlite3.c: it must be the same SQLite as sqlite3.h, and carry the sqlar
# functions the journal's compressed rows need.
set -eu
SQLITE3=${1:?usage: sqlite3.sh SQLITE3 SQLITE3_H}
HEADER=${2:?usage: sqlite3.sh SQLITE3 SQLITE3_H}
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
want=$(sed -n 's/^#define SQLITE_SOURCE_ID *"\(.*\)"$/\1/p' "$HEADER")
[ -n "$want" ] || fail "no SQLITE_SOURCE_ID in $HEADER"
got=$("$SQLITE3" :memory: 'SELECT sqlite_source_id()')
[ "$got" = "$want" ] || fail "source id: shell has $got, header has $want"
printf 'PASS: sqlite3 reports the vendored source id\n'
out=$("$SQLITE3" :memory: "SELECT CAST(sqlar_uncompress(sqlar_compress('abcabcabcabcabcabcabcabcabcabc'), 30) AS TEXT)")
[ "$out" = abcabcabcabcabcabcabcabcabcabc ] || fail "sqlar round trip: $out"
printf 'PASS: sqlite3 has sqlar_compress and sqlar_uncompress\n'
