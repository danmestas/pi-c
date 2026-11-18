#!/bin/sh
# Integration contract for the isolated current-context storage probe.
set -eu
ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
LOG=$(mktemp "${TMPDIR:-/tmp}/context-driver.XXXXXX")
trap 'rm -f "$LOG"' 0
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
if sh "$ROOT/tools/test-context.sh" "$@" >"$LOG" 2>&1; then
    :
else
    status=$?
    /bin/cat "$LOG" >&2
    exit "$status"
fi
/bin/cat "$LOG"
grep -Fx 'PASS: context commit survives reopen' "$LOG" >/dev/null
grep -Fx 'PASS: context rollback survives reopen' "$LOG" >/dev/null
grep -Fx 'PASS: context statement failure explicitly rolled back across reopen' "$LOG" >/dev/null
grep -Fx 'PASS: rollback oracle rejects commit mutant' "$LOG" >/dev/null
