#!/bin/sh
# Usage: run-logged.sh LOGDIR NAME [VAR=value ...] COMMAND [ARGS...]
# Runs the command with its output in LOGDIR/NAME.log. Prints one line with
# the result and the time taken; prints the whole log only when it fails, so
# parallel jobs keep their output apart. Exits with the command's status.
# PIC_TEST_PRIVATE_HOME: a pic the command runs with HOME left at the account's own home directory
# refuses to start, so no test reaches the real ~/.pic.
dir=$1
name=$2
shift 2
mkdir -p "$dir"
log=$dir/$name.log
start=$(date +%s)
env PIC_TEST_PRIVATE_HOME=1 "$@" > "$log" 2>&1
rc=$?
# macOS's sh (bash 3.2) exits 0 when set -u stops a script that has an EXIT trap; dash exits 2.
if [ "$rc" = 0 ] && grep -qE '^[^ ]*\.sh: (line )?[0-9]+: [A-Za-z_][A-Za-z0-9_]*: (unbound variable|parameter not set)$' "$log"; then
    rc=1
fi
secs=$(($(date +%s) - start))
if [ "$rc" = 0 ]; then
    printf 'ok   %-16s %3ss\n' "$name" "$secs"
else
    printf 'FAIL %-16s %3ss (exit %s), log %s:\n' "$name" "$secs" "$rc" "$log"
    cat "$log"
    # The forge shows a log's end: repeat what failed there.
    grep -E '^(FAIL|not ok)' "$log" | tail -5 | sed "s/^/$name: /"
fi
exit "$rc"
