#!/bin/sh
# Crash at every commit and effect boundary, reopen, finish, and check that the
# journal and the outside world agree. --no-faults runs only the paths that need
# no crash hooks (the release build has none).
set -eu
PIC=${PIC:?set PIC to the pic binary}
FAULTS=yes
[ "${1:-}" = --no-faults ] && FAULTS=no
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-crash.XXXXXX")
# pic keeps user state under HOME: never the real one.
export HOME="$T/home"
mkdir -p "$HOME"
trap 'rm -rf -- "$T"' EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
# Timing is never assumed: a throttled machine (the CI runner is a launchd
# agent) can stretch any fixed sleep. A test's command signals with a file
# (`await` FILE, up to 60s), and holds until the test signals back: HOLD is a
# command fragment that waits for "release" in the workspace, up to 120s so a
# broken test cannot hang.
await() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "timed out waiting for $1"; sleep 0.1; done; }
HOLD='i=0; while [ ! -e release ] && [ $i -lt 1200 ]; do sleep 0.1; i=$((i + 1)); done'

# The exec appends one line to a ledger OUTSIDE the workspace: the external
# effect whose count proves whether a replay-unsafe tool ran twice.
cat > "$T/script" <<EOF
tool write notes.txt hello from pic
tool exec printf 'ran\n' >> "$T/ledger"
text done
EOF

fresh() { # fresh NAME: a new, empty database, workspace, and ledger
    DB="$T/$1.sqlite"
    WS="$T/$1-ws"
    mkdir "$WS"
    : > "$T/ledger"
}
pic() { "$PIC" --db "$DB" --workspace "$WS" "$@"; }
lines() { wc -l < "$T/ledger" | tr -d ' '; }

verify() { # verify CASE EXPECTED_LEDGER_LINES EXPECTED_EXEC_STATE [FAILED_GENERATIONS]
    pic check > /dev/null || fail "$1: integrity check"
    out=$(pic dump)
    [ "$(printf '%s\n' "$out" | grep -c '^submission ')" = 1 ] || fail "$1: submission count"
    printf '%s\n' "$out" | grep -q '^submission 1 job-1 answered ' || fail "$1: not answered"
    [ "$(printf '%s\n' "$out" | grep -c ' answer | \[{"type":"text","text":"done"}\]$')" = 1 ] ||
        fail "$1: answer count"
    [ "$(cat "$WS/notes.txt")" = "hello from pic" ] || fail "$1: written file"
    printf '%s\n' "$out" | grep -q "^effect 2 .* bash $3 safe=0 " || fail "$1: exec effect not $3"
    [ "$(lines)" = "$2" ] || fail "$1: ledger has $(lines) lines, expected $2"
    failed=$(printf '%s\n' "$out" | grep -c '^generation .* failed' || true)
    [ "$failed" = "${4:-0}" ] || fail "$1: $failed failed generations, expected ${4:-0}"
    [ "$(pic submit job-1 'make notes')" = "duplicate: already admitted" ] || fail "$1: resubmit"
    if pic submit job-1 'different text' 2>/dev/null; then fail "$1: key reuse accepted"; fi
    printf 'PASS: %s (ledger=%s exec=%s failed-generations=%s)\n' "$1" "$2" "$3" "${4:-0}"
}

# Clean run.
fresh clean
pic submit job-1 'make notes' > /dev/null
pic run --script "$T/script"
verify clean 1 done

# A second pic beside a running one leaves the running request to its owner:
# it neither runs it too nor takes its unfinished call for abandoned.
fresh fence
pic submit job-1 'make notes' > /dev/null
printf 'tool exec touch holding; echo ran >> "%s"; %s\ntext done\n' "$T/ledger" "$HOLD" > "$T/slow"
pic run --script "$T/slow" &
holder=$!
await "$WS/holding"
pic run --script "$T/slow" > "$T/fence.out" 2> "$T/fence.err" || { touch "$WS/release"; fail "second pic beside a running one: $(cat "$T/fence.err")"; }
grep -q 'request job-1 is being run by another pic process (pid [0-9]*); left to it' "$T/fence.err" ||
    { touch "$WS/release"; fail "second pic did not say what it left: $(cat "$T/fence.err")"; }
pic dump | grep -q '^effect 1 .* bash started safe=0 ' || { touch "$WS/release"; fail "fence: the running call was disturbed: $(pic dump | grep '^effect')"; }
pic check > /dev/null || { touch "$WS/release"; fail "fence: integrity check beside a running pic"; }
touch "$WS/release"
wait "$holder"
pic dump | grep -q '^effect 1 .* bash done safe=0 ' || fail "fence: effect not done"
pic dump | grep -q '^submission 1 job-1 answered ' || fail "fence: not answered"
[ "$(lines)" = 1 ] || fail "fence: command ran $(lines) times"
printf 'PASS: a second pic leaves a running request to its owner\n'

# A pic from before journals were shared holds the journal lock exclusively
# for its whole run: beside one, this pic is refused.
fresh oldpic
pic submit job-1 'make notes' > /dev/null
perl -e 'use Fcntl qw(:flock); open(my $f, ">>", $ARGV[0]) or die; flock($f, LOCK_EX) or die; open(my $g, ">", $ARGV[1]); close $g; sleep 1 while !-e $ARGV[2]' \
    "$DB.pic-lock" "$WS/holding" "$WS/release" &
holder=$!
await "$WS/holding"
if pic dump > /dev/null 2> "$T/oldpic.err"; then touch "$WS/release"; fail "oldpic: opened beside an exclusive owner"; fi
touch "$WS/release"
wait "$holder"
grep -q 'owned by another pic process' "$T/oldpic.err" || fail "oldpic error: $(cat "$T/oldpic.err")"
pic check > /dev/null || fail "oldpic: check after the owner left"
printf 'PASS: refused beside an exclusive owner of the journal lock\n'

effect_result() { pic dump | grep '^effect 1 ' | sed 's/^[^|]*| //'; }
run_one() { # run_one NAME SCRIPT_LINE [pic options]: fresh db, run one exec, then answer
    script="$T/$1.script"
    fresh "$1"
    printf '%s\ntext done\n' "$2" > "$script"
    shift 2
    pic submit job-1 'make notes' > /dev/null
    "$PIC" --db "$DB" --workspace "$WS" "$@" run --script "$script"
}

# The deadline is enforced even though the command keeps running.
start=$(date +%s)
run_one deadline 'tool exec sleep 30' --exec-timeout 1
[ $(( $(date +%s) - start )) -lt 10 ] || fail "deadline: exec ran past its timeout"
pic dump | grep -q '^Command timed out after 1 seconds$' || fail "deadline: result $(effect_result)"
printf 'PASS: exec deadline enforced\n'

# Closing or redirecting stdout must not end (or kill) the command early.
run_one redirect 'tool exec exec >/dev/null 2>&1; sleep 1; touch finished'
[ -f "$WS/finished" ] || fail "redirect: command was cut short"
[ "$(effect_result)" = '(no output)' ] || fail "redirect: result $(effect_result)"
printf 'PASS: exec waits for the command, not its output\n'

# A background child holding the output pipe neither hangs pic nor outlives it.
# The child waits for "release", which comes only after pic has returned, so
# pic returning at all proves it did not wait for the child (perl's alarm
# bounds a regression to a minute); a surviving child would then touch bgdone.
fresh background
printf 'tool exec (%s; touch bgdone) & echo started\ntext done\n' "$HOLD" > "$T/background.script"
pic submit job-1 'make notes' > /dev/null
perl -e 'alarm 60; exec @ARGV or die' "$PIC" --db "$DB" --workspace "$WS" run --script "$T/background.script" ||
    fail "background: pic waited for a background child"
touch "$WS/release"
sleep 2
[ ! -f "$WS/bgdone" ] || fail "background: descendant outlived the command"
printf 'PASS: background descendants are killed with the command\n'

# If pic dies mid-command, the command dies too, before any restarted pic
# records its outcome as unknown.
fresh orphan
printf 'tool exec touch running; %s; touch late\ntext done\n' "$HOLD" > "$T/orphan.script"
pic submit job-1 'make notes' > /dev/null
# The binary itself, not the pic() function: $! of a backgrounded function is a
# subshell, and killing that would leave pic running.
"$PIC" --db "$DB" --workspace "$WS" run --script "$T/orphan.script" &
victim=$!
await "$WS/running"
kill -9 "$victim"
wait "$victim" 2>/dev/null || true
pic run --script "$T/orphan.script"
pic dump | grep -q '^effect 1 .* bash unknown safe=0 ' || fail "orphan: effect not unknown"
touch "$WS/release" # a command that survived would now touch late
sleep 2
[ ! -f "$WS/late" ] || fail "orphan: command outlived a crashed pic"
printf 'PASS: crashed pic takes its running command with it\n'

# A Ctrl-C (SIGINT to pic's whole process group, as a terminal sends it) must
# not orphan the command either. perl starts pic as its own group leader so the
# signal does not also hit this script, and restores SIGINT: a non-interactive
# shell starts background jobs with SIGINT ignored.
fresh interrupt
printf 'tool exec touch running; %s; touch late\ntext done\n' "$HOLD" > "$T/interrupt.script"
pic submit job-1 'make notes' > /dev/null
perl -e '$SIG{INT} = "DEFAULT"; setpgrp(0, 0); exec @ARGV or die' "$PIC" --db "$DB" --workspace "$WS" \
    run --script "$T/interrupt.script" 2>/dev/null &
leader=$!
await "$WS/running"
kill -INT -"$leader"
wait "$leader" 2>/dev/null || true
pic run --script "$T/interrupt.script"
# The first Ctrl-C cancels the request: the command is aborted and recorded.
pic dump | grep -q '^effect 1 .* bash done safe=0 ' && pic dump | grep -q '^Command aborted$' ||
    fail "interrupt: command not recorded as aborted"
pic dump | grep -q '^submission 1 job-1 failed | .* error=cancelled' || fail "interrupt: request not cancelled"
pic check > /dev/null || fail "interrupt: integrity"
touch "$WS/release" # a command that survived would now touch late
sleep 2
[ ! -f "$WS/late" ] || fail "interrupt: command outlived a Ctrl-C"
printf 'PASS: Ctrl-C to the group aborts the running command and cancels the request\n'

# A symlink to a running pic's database is the same database: its request is
# seen to be running there, and left.
printf 'tool exec touch holding; %s\ntext done\n' "$HOLD" > "$T/slower"
fresh alias
pic submit job-1 'make notes' > /dev/null
ln -s "$DB" "$T/alias-link.sqlite"
pic run --script "$T/slower" &
holder=$!
await "$WS/holding"
"$PIC" --db "$T/alias-link.sqlite" --workspace "$WS" run --script "$T/slower" 2> "$T/alias.err" ||
    { touch "$WS/release"; fail "alias: $(cat "$T/alias.err")"; }
grep -q 'is being run by another pic process' "$T/alias.err" || { touch "$WS/release"; fail "alias: $(cat "$T/alias.err")"; }
pic dump | grep -q '^effect 1 .* bash started safe=0 ' || { touch "$WS/release"; fail "alias: the running call was disturbed"; }
touch "$WS/release"
wait "$holder"
pic dump | grep -q '^submission 1 job-1 answered ' || fail "alias: not answered"
printf 'PASS: a symlinked path reaches the same running request\n'

# Provider failures: transient ones are retried as new journaled attempts, up
# to three per turn; others fail the submission at once with the error kept.
outcome() { # outcome NAME SCRIPT_LINE WANT: run one turn; check status and failed generations
    fresh "$1"
    printf '%s\n' "$2" > "$T/$1.script"
    pic submit job-1 'make notes' > /dev/null
    pic run --script "$T/$1.script" 2> "$T/$1.err" || true
    pic check > /dev/null || fail "$1: integrity check"
    got="$(pic dump | sed -n 's/^submission 1 job-1 \([a-z]*\) .*/\1/p') $(pic dump | grep -c '^generation .* failed' || true)"
    [ "$got" = "$3" ] || fail "$1: got $got, expected $3"
}
outcome flaky 'flaky 2 text done' 'answered 2'
outcome exhausted 'flaky 9 text done' 'failed 3'
grep -q 'gave up after 3 provider attempts' "$T/exhausted.err" || fail "exhausted: $(cat "$T/exhausted.err")"
outcome reject 'reject bad request' 'failed 1'
pic dump | grep -q '^submission 1 job-1 failed .* error=scripted rejection: bad request$' || fail "reject: error lost"
outcome refuse 'refuse' 'failed 0'
pic dump | grep -q '^entry 2 1 assistant | \[\]$' || fail "refuse: refusal not journaled"
printf 'PASS: provider failures are retried, capped and recorded\n'

# Several tool calls in one assistant turn run once each, their results in call order.
printf 'tool write notes.txt hello from pic\texec printf '"'"'ran\\n'"'"' >> "%s/ledger"\ntext done\n' "$T" \
    > "$T/parallel.script"
fresh parallel
pic submit job-1 'make notes' > /dev/null
pic run --script "$T/parallel.script"
pic dump | grep -q '^effect 1 2\.0 write done' || fail "parallel: first call"
pic dump | grep -q '^effect 2 2\.1 bash done' || fail "parallel: second call"
verify parallel 1 done

# A setting is one statement in a write-ahead-logged database with full sync:
# pic killed at any point of a run of writes leaves the old value or the new
# one, always one the settings list allows, and the database whole.
k=0
while [ "$k" -lt 30 ]; do
    k=$((k + 1))
    "$PIC" settings compaction.reserveTokens "$((1000 + k))" 2> /dev/null &
    victim=$!
    [ $((k % 3)) = 0 ] || sleep "0.0$((k % 10))"
    kill -9 "$victim" 2> /dev/null || :
    wait "$victim" 2> /dev/null || :
    v=$("$PIC" settings compaction.reserveTokens 2> /dev/null || :)
    case $v in "" | 10[0-9][0-9]) ;; *) fail "settings crash: compaction.reserveTokens is $v after a kill" ;; esac
    [ "$("$PIC" settings compaction)" = "" ] || "$PIC" settings compaction | grep -qE '^\{"reserveTokens":10[0-9][0-9]\}$' ||
        fail "settings crash: compaction is $("$PIC" settings compaction)"
done
[ "$(sqlite3 "$HOME/.pic/pic.sqlite" 'PRAGMA integrity_check')" = ok ] || fail "settings crash: pic.sqlite is damaged"
"$PIC" settings compaction.reserveTokens 4242 && [ "$("$PIC" settings compaction.reserveTokens)" = 4242 ] ||
    fail "settings crash: cannot write after the kills"
printf 'PASS: pic killed during setting writes leaves an allowed value and a whole database\n'

[ "$FAULTS" = yes ] || exit 0

# point:n  expected-ledger-lines  expected-exec-state  failed-generations
# A crash after the exec is marked started but before its result commits leaves
# its outcome unknown: it is never run again (ledger 0 or 1, never 2). A crash
# while a generation is outstanding fails that attempt; the turn is asked again.
crash_matrix() { # crash_matrix SCRIPT LABEL < cases
    while read -r point ledger state generations; do
        name=$(printf '%s-%s' "$2" "$point" | tr ':' '-')
        fresh "$name"
        if [ "$point" = after-admit:1 ]; then
            # env, not a prefix assignment: POSIX lets an assignment before a shell
            # function persist, which would crash every later command.
            if env PIC_CRASH_AT="$point" "$PIC" --db "$DB" --workspace "$WS" submit job-1 'make notes' \
                > /dev/null 2>&1; then fail "$point: no crash"; fi
        else
            pic submit job-1 'make notes' > /dev/null
            if env PIC_CRASH_AT="$point" "$PIC" --db "$DB" --workspace "$WS" run --script "$1" \
                2>/dev/null; then fail "$name: no crash"; fi
        fi
        pic submit job-1 'make notes' > /dev/null
        pic run --script "$1"
        verify "$name" "$ledger" "$state" "$generations"
    done
}
crash_matrix "$T/script" serial <<'EOF'
after-admit:1 1 done 0
after-generation-started:1 1 done 1
after-generation-started:2 1 done 1
after-generation-started:3 1 done 1
after-reply:1 1 done 1
after-reply:2 1 done 1
after-reply:3 1 done 1
after-assistant:1 1 done 0
after-assistant:2 1 done 0
after-started:1 1 done 0
after-started:2 0 unknown 0
after-exec:1 1 done 0
after-exec:2 1 unknown 0
after-result:1 1 done 0
after-result:2 1 done 0
after-answer:1 1 done 0
EOF
# One turn's two calls, one after the other (parallel.sh crashes them running
# at once, where which call starts first is not fixed).
"$PIC" settings toolExecution sequential
crash_matrix "$T/parallel.script" parallel <<'EOF'
after-reply:1 1 done 1
after-assistant:1 1 done 0
after-started:1 1 done 0
after-started:2 0 unknown 0
after-exec:2 1 unknown 0
after-result:1 1 done 0
after-result:2 1 done 0
EOF
"$PIC" settings --unset toolExecution

# A truncated command that crashes after it ran, before its result commits:
# its outcome is unknown, nothing of its output is journaled, and no temp file
# is left (the full output lives only in the journal).
fresh trunc
mkdir "$T/trunc-tmp"
printf 'tool bash seq 1 3000\ntext done\n' > "$T/trunc.script"
pic submit job-1 'make notes' > /dev/null
if TMPDIR="$T/trunc-tmp" PIC_CRASH_AT=after-exec:1 "$PIC" --db "$DB" --workspace "$WS" run --script "$T/trunc.script" 2>/dev/null; then
    fail 'trunc: no crash'
fi
TMPDIR="$T/trunc-tmp" pic run --script "$T/trunc.script"
pic check > /dev/null || fail 'trunc: integrity check'
pic dump | grep -q '^effect 1 .* bash unknown ' || fail 'trunc: effect not unknown'
[ -z "$(ls -A "$T/trunc-tmp")" ] || fail "trunc: temp files left: $(ls "$T/trunc-tmp")"
[ "$(sqlite3 "$DB" 'SELECT count(*) FROM pic_output')" = 0 ] || fail 'trunc: output journaled without its result'
printf 'PASS: trunc: crash after a truncated exec leaves it unknown and no temp file\n'

# Steering and follow-ups (--commands) are journaled as they arrive and
# delivered exactly once: a crash after one is queued, after a steer becomes
# a user entry, or after a follow-up becomes the next request loses nothing
# and repeats nothing when the run resumes (without --commands).
printf 'tool exec touch started; %s\ntext done\n' "$HOLD" > "$T/steer.script"
steer_crash() { # steer_crash POINT SUBMISSIONS
    fresh "steer-$(printf '%s' "$1" | tr ':' '-')"
    pic submit job-1 'make notes' > /dev/null
    rm -f "$T/in"
    mkfifo "$T/in"
    env PIC_CRASH_AT="$1" "$PIC" --db "$DB" --workspace "$WS" --json --commands run --script "$T/steer.script" \
        < "$T/in" > "$T/steer.ev" 2>/dev/null &
    spid=$!
    exec 3> "$T/in"
    await "$WS/started"
    printf '%s\n' '{"type":"steer","message":"steer now"}' >&3
    if [ "$1" != after-enqueue:1 ]; then
        i=0
        until grep -q '"command":"steer","success":true' "$T/steer.ev"; do
            i=$((i + 1)); [ "$i" -lt 600 ] || fail "$1: no steer response"; sleep 0.1
        done
        printf '%s\n' '{"type":"follow_up","message":"and then"}' >&3
        if [ "$1" != after-enqueue:2 ]; then
            i=0
            until grep -q '"command":"follow_up","success":true' "$T/steer.ev"; do
                i=$((i + 1)); [ "$i" -lt 600 ] || fail "$1: no follow_up response"; sleep 0.1
            done
            touch "$WS/release"
        fi
    fi
    rc=0
    wait "$spid" || rc=$?
    exec 3>&-
    [ "$rc" = 77 ] || fail "$1: expected a crash, got $rc"
    touch "$WS/release"
    pic run --script "$T/steer.script" > /dev/null
    pic check > /dev/null || fail "$1: integrity check"
    out=$(pic dump)
    [ "$(printf '%s\n' "$out" | grep -c ' user | steer now$')" = 1 ] || fail "$1: steer entries: $(printf '%s\n' "$out" | grep '^entry')"
    [ "$(printf '%s\n' "$out" | grep -c '^submission .* answered ')" = "$2" ] || fail "$1: submissions: $(printf '%s\n' "$out" | grep '^submission')"
    [ "$(printf '%s\n' "$out" | grep -c '^queued .* delivered entry=')" = "$2" ] || fail "$1: queued: $(printf '%s\n' "$out" | grep '^queued')"
    [ "$(printf '%s\n' "$out" | grep -c '^queued .* queued |')" = 0 ] || fail "$1: left queued"
    if [ "$2" = 2 ]; then
        [ "$(printf '%s\n' "$out" | grep -c ' user | and then$')" = 1 ] || fail "$1: follow-up entries"
    fi
    printf 'PASS: steer: crash at %s, resumed: delivered once (%s requests)\n' "$1" "$2"
}
steer_crash after-enqueue:1 1
steer_crash after-enqueue:2 2
steer_crash after-steer:1 2
steer_crash after-answer:1 2

# Steer mode all, crashing right after both steers became entries together:
# the resumed run delivers neither again.
fresh steer-all
pic submit job-1 'make notes' > /dev/null
rm -f "$T/in"
mkfifo "$T/in"
env PIC_CRASH_AT=after-steer:1 "$PIC" --db "$DB" --workspace "$WS" --json --commands run --script "$T/steer.script" \
    < "$T/in" > "$T/steer.ev" 2>/dev/null &
spid=$!
exec 3> "$T/in"
await "$WS/started"
printf '%s\n' '{"type":"set_steering_mode","mode":"all"}' '{"type":"steer","message":"one"}' '{"type":"steer","message":"two"}' >&3
i=0
until grep -q '"steering":\["one","two"\]' "$T/steer.ev"; do
    i=$((i + 1)); [ "$i" -lt 600 ] || fail "steer-all: not queued"; sleep 0.1
done
touch "$WS/release"
rc=0
wait "$spid" || rc=$?
exec 3>&-
[ "$rc" = 77 ] || fail "steer-all: expected a crash, got $rc"
pic run --script "$T/steer.script" > /dev/null
pic check > /dev/null || fail "steer-all: integrity check"
pic dump > "$T/steer.dump"
[ "$(grep -c '^entry .* 1 user | one$' "$T/steer.dump")" = 1 ] && [ "$(grep -c '^entry .* 1 user | two$' "$T/steer.dump")" = 1 ] ||
    fail "steer-all: $(grep '^entry' "$T/steer.dump")"
[ "$(grep -c '^submission ' "$T/steer.dump")" = 1 ] || fail "steer-all: an extra request"
grep -q '^submission 1 job-1 answered' "$T/steer.dump" || fail "steer-all: not answered"
printf 'PASS: steer: mode all, crash after delivery, resumed: each delivered once\n'

# A request killed mid-reply finishes with the model, provider and thinking
# level it was admitted with, whatever the next pic run is started with
# (field test #3: pic run resumed with the default model).
if [ -n "${SERVER:-}" ]; then
    S=$(cd "$(dirname "$0")/streams" && pwd)
    fresh admitted-model
    export PIC_MODELS_FILE="$T/models.json" ANTHROPIC_API_KEY=pic-crash-test-key PIC_MODEL_CATALOG=offline
    mkdir "$T/mlog"
    # 1: the reply pic is killed in; 2: the resumed reply.
    "$SERVER" "$T/mport" "$T/mlog" 60 "hang:$S/text.sse:200" "sse:$S/text.sse" &
    mspid=$!
    i=0
    while [ ! -s "$T/mport" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "admitted-model: server"; sleep 0.05; done
    printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$ANTHROPIC_API_KEY","models":[{"id":"a","contextWindow":200000,"reasoning":true},{"id":"b","contextWindow":200000,"reasoning":true}]}}}' \
        "$(cat "$T/mport")" > "$T/models.json"
    "$PIC" --db "$DB" --workspace "$WS" --model fake/a --thinking high ask 'which model?' > /dev/null 2>&1 &
    victim=$!
    await "$T/mlog/1.req"
    kill -9 "$victim"
    wait "$victim" 2>/dev/null || true
    pic --model fake/b --thinking low run > "$T/admitted.out" 2>&1 || fail "admitted-model: run: $(cat "$T/admitted.out")"
    kill "$mspid" 2>/dev/null || true
    wait "$mspid" 2>/dev/null || true
    pic dump | grep -q '^submission 1 .* answered ' || fail "admitted-model: not answered: $(pic dump | grep '^submission')"
    grep -q '"model":"a"' "$T/mlog/2.req" || fail "admitted-model: resumed with another model: $(grep -o '"model":"[^"]*"' "$T/mlog/2.req")"
    t1=$(grep -o '"thinking":{[^}]*}' "$T/mlog/1.req" || true)
    t2=$(grep -o '"thinking":{[^}]*}' "$T/mlog/2.req" || true)
    [ -n "$t1" ] && [ "$t1" = "$t2" ] || fail "admitted-model: thinking was '$t1', resumed with '$t2'"
    pic check > /dev/null || fail "admitted-model: integrity"
    printf 'PASS: a killed request resumes with its own model and thinking level\n'
fi

# A request whose own model cannot be had here (gone from the registry, or no
# key in this shell) is neither run with another nor failed: it stays
# admitted, its unfinished tool call untouched, the journal opens and passes
# pic check, and a later run that has the key finishes it.
if [ -n "${SERVER:-}" ] && [ "$FAULTS" = yes ]; then
    fresh skip-model
    mkdir "$T/slog"
    "$SERVER" "$T/sport" "$T/slog" 60 "sse:$S/text.sse" &
    sspid=$!
    i=0
    while [ ! -s "$T/sport" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "skip-model: server"; sleep 0.05; done
    printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$PIC_SKIP_KEY","models":[{"id":"a","contextWindow":200000,"reasoning":true}]}}}' \
        "$(cat "$T/sport")" > "$T/models.json"
    pic submit job-1 'make notes' > /dev/null
    rc=0
    env PIC_CRASH_AT=after-started:1 "$PIC" --db "$DB" --workspace "$WS" run --script "$T/script" 2>/dev/null || rc=$?
    [ "$rc" = 77 ] || fail "skip-model: expected a crash, got $rc"
    sqlite3 "$DB" "UPDATE pic_submission SET model = 'gone/x', thinking = 'medium'"
    rc=0
    env -u PIC_SKIP_KEY "$PIC" --db "$DB" --workspace "$WS" --model anthropic/claude-opus-5-5 run 2> "$T/skip1.err" || rc=$?
    [ "$rc" != 0 ] || fail "skip-model: a gone model reported success"
    grep -q 'request 1 of conversation .* left unfinished: .*gone' "$T/skip1.err" || fail "skip-model: $(cat "$T/skip1.err")"
    pic check > /dev/null || fail "skip-model: gone model: integrity"
    pic dump | grep -q '^submission 1 job-1 admitted ' || fail "skip-model: gone model failed the request"
    sqlite3 "$DB" "UPDATE pic_submission SET model = 'fake/a', thinking = 'high'"
    rc=0
    env -u PIC_SKIP_KEY "$PIC" --db "$DB" --workspace "$WS" --model anthropic/claude-opus-5-5 run 2> "$T/skip2.err" || rc=$?
    [ "$rc" != 0 ] || fail "skip-model: a missing key reported success"
    grep -q 'its model fake/a needs a key: set PIC_SKIP_KEY' "$T/skip2.err" || fail "skip-model: $(cat "$T/skip2.err")"
    pic check > /dev/null || fail "skip-model: no key: integrity"
    pic dump | grep -q '^submission 1 job-1 admitted ' || fail "skip-model: no key failed the request"
    [ ! -e "$T/slog/1.req" ] || fail "skip-model: a request went out"
    env PIC_SKIP_KEY=pic-skip-key "$PIC" --db "$DB" --workspace "$WS" --model anthropic/claude-opus-5-5 run > /dev/null 2> "$T/skip3.err" ||
        fail "skip-model: with the key: $(cat "$T/skip3.err")"
    pic dump | grep -q '^submission 1 job-1 answered ' || fail "skip-model: not finished with the key"
    [ "$(cat "$WS/notes.txt")" = "hello from pic" ] || fail "skip-model: the pending write did not run"
    grep -q '"model":"a"' "$T/slog/1.req" || fail "skip-model: not its own model"
    pic check > /dev/null || fail "skip-model: integrity after"
    kill "$sspid" 2>/dev/null || true
    wait "$sspid" 2>/dev/null || true
    printf 'PASS: a request whose model cannot be had is left unfinished, not failed, and finished later\n'
fi

# A pic ask runs its own conversation's requests only: another conversation's
# crashed request is left for that conversation (pic tui -c offers it), not
# finished or failed by a message elsewhere.
if [ -n "${SERVER:-}" ]; then
    fresh scoped-ask
    mkdir "$T/alog"
    # 1: A's reply, killed; 2: B's reply; 3: A's, resumed.
    "$SERVER" "$T/aport" "$T/alog" 60 "hang:$S/text.sse:200" "sse:$S/text.sse" "sse:$S/text.sse" &
    aspid=$!
    i=0
    while [ ! -s "$T/aport" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "scoped-ask: server"; sleep 0.05; done
    printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$ANTHROPIC_API_KEY","models":[{"id":"a","contextWindow":200000}]}}}' \
        "$(cat "$T/aport")" > "$T/models.json"
    "$PIC" --db "$DB" --workspace "$WS" --model fake/a ask 'conversation A' > /dev/null 2>&1 &
    victim=$!
    await "$T/alog/1.req"
    kill -9 "$victim"
    wait "$victim" 2>/dev/null || true
    pic --model fake/a ask 'conversation B' > /dev/null 2> "$T/scoped.err" || fail "scoped-ask: B: $(cat "$T/scoped.err")"
    pic dump | grep -q '^submission 1 .* admitted | conversation A' || fail "scoped-ask: A was touched: $(pic dump | grep '^submission')"
    pic dump | grep -q '^submission 2 .* answered | conversation B' || fail "scoped-ask: B not answered"
    grep -q 'conversation A' "$T/alog/2.req" && fail "scoped-ask: B's request carried A"
    a=$(sqlite3 "$DB" "SELECT session_id FROM pic_submission WHERE id = 1")
    pic --model fake/a run --session "$a" > /dev/null 2>&1 || fail "scoped-ask: A not resumable"
    pic dump | grep -q '^submission 1 .* answered | conversation A' || fail "scoped-ask: A not finished"
    pic check > /dev/null || fail "scoped-ask: integrity"
    kill "$aspid" 2>/dev/null || true
    wait "$aspid" 2>/dev/null || true
    printf 'PASS: a pic ask leaves another conversation'"'"'s unfinished request alone\n'
fi


# A tool calling tools (pic_tool_hooks.call; PIC_TEST_NESTED's "nest", replay-unsafe): its inner
# calls are journaled under it (pic_nested_effect), and a crash at any nested boundary leaves the
# calling call unknown with its inner calls listed, never run again. Round 1: an unsafe command
# that counts in the ledger, then a read; round 2: another counted command. One after another,
# so which call a crash point meets is fixed.
printf 'tool raw nest {"rounds":[[{"tool":"bash","input":{"command":"echo one >> %s/ledger; echo one"}},{"tool":"read","input":{"path":"notes.txt"}}],[{"tool":"bash","input":{"command":"echo two >> %s/ledger2; echo two"}}]]}\ntext done\n' \
    "$T" "$T" > "$T/nest.script"
"$PIC" settings toolExecution sequential
nested_case() { # nested_case POINT LEDGER LEDGER2 PARENT_STATE NESTED_STATES [LISTING]
    name=nest-$(printf '%s' "$1" | tr ':' '-')
    fresh "$name"
    : > "$T/ledger2"
    printf 'hello\n' > "$WS/notes.txt"
    pic submit job-1 'make notes' > /dev/null
    if [ "$1" = none ]; then
        PIC_TEST_NESTED=1 pic run --script "$T/nest.script" || fail "$name: run"
    else
        if env PIC_TEST_NESTED=1 PIC_CRASH_AT="$1" "$PIC" --db "$DB" --workspace "$WS" run --script "$T/nest.script" \
            2>/dev/null; then fail "$name: no crash"; fi
        PIC_TEST_NESTED=1 pic run --script "$T/nest.script" || fail "$name: resume"
    fi
    pic check > /dev/null || fail "$name: integrity check"
    pic dump | grep -q '^submission 1 job-1 answered ' || fail "$name: not answered"
    pic dump | grep -q "^effect 1 .* nest $4 safe=0 " || fail "$name: calling effect not $4: $(pic dump | grep '^effect')"
    got=$(sqlite3 "$DB" "SELECT group_concat(state, ' ') FROM (SELECT state FROM pic_nested_effect ORDER BY position)")
    [ "$got" = "$5" ] || fail "$name: inner calls '$got', expected '$5'"
    [ "$(lines)" = "$2" ] || fail "$name: first command ran $(lines) times, expected $2"
    [ "$(wc -l < "$T/ledger2" | tr -d ' ')" = "$3" ] || fail "$name: second command ran, expected $3"
    if [ -n "${6:-}" ]; then
        sqlite3 "$DB" "SELECT result FROM pic_effect WHERE id = 1" | grep -qF "$6" ||
            fail "$name: result does not list '$6': $(sqlite3 "$DB" 'SELECT result FROM pic_effect WHERE id = 1')"
        sqlite3 "$DB" "SELECT body FROM pic_entry WHERE kind = 'tool_result'" | grep -qF "$6" || fail "$name: tool_result does not list '$6'"
    fi
    printf 'PASS: %s\n' "$name"
}
nested_case none 1 1 done 'done done done'
nested_case after-started:1 0 0 unknown '' 'outcome unknown'
nested_case after-nested-intent:1 0 0 unknown 'skipped skipped' '1. bash: not run'
nested_case after-nested-gate:1 0 0 unknown 'skipped skipped' '2. read: not run'
nested_case after-nested-started:1 0 0 unknown 'unknown skipped' '1. bash: outcome unknown, not re-run'
nested_case after-nested-exec:1 1 0 unknown 'unknown skipped' '1. bash: outcome unknown, not re-run'
nested_case after-nested-result:1 1 0 unknown 'done skipped' '1. bash: finished'
nested_case after-nested-started:2 1 0 unknown 'done unknown' '2. read: outcome unknown'
nested_case after-nested-result:2 1 0 unknown 'done done' '2. read: finished'
nested_case after-nested-intent:2 1 0 unknown 'done done skipped' '3. bash: not run'
nested_case after-nested-started:3 1 0 unknown 'done done unknown' '3. bash: outcome unknown'
nested_case after-nested-exec:3 1 1 unknown 'done done unknown' '3. bash: outcome unknown'
nested_case after-nested-result:3 1 1 unknown 'done done done' '3. bash: finished'
nested_case after-exec:1 1 1 unknown 'done done done' '3. bash: finished'
nested_case after-result:1 1 1 done 'done done done'
"$PIC" settings --unset toolExecution

# The calling call in a reply's parallel batch runs in a forked child, which asks pic to run its
# inner calls (toolpar's C frame); a crash in pic while one runs settles it the same way.
fresh nest-par
printf 'tool raw nest {"rounds":[[{"tool":"bash","input":{"command":"echo one >> %s/ledger; echo one"}}]]}\tbash echo top\ntext done\n' \
    "$T" > "$T/nestpar.script"
pic submit job-1 'make notes' > /dev/null
if env PIC_TEST_NESTED=1 PIC_CRASH_AT=after-nested-exec:1 "$PIC" --db "$DB" --workspace "$WS" run --script "$T/nestpar.script" \
    2>/dev/null; then fail "nest-par: no crash"; fi
PIC_TEST_NESTED=1 pic run --script "$T/nestpar.script" || fail "nest-par: resume"
pic check > /dev/null || fail "nest-par: integrity check"
pic dump | grep -q '^submission 1 job-1 answered ' || fail "nest-par: not answered"
pic dump | grep -q '^effect 1 .* nest unknown safe=0 ' || fail "nest-par: calling effect: $(pic dump | grep '^effect')"
pic dump | grep -q '^nested 1 1.1 bash unknown safe=0 ' || fail "nest-par: inner call: $(pic dump | grep '^nested')"
[ "$(lines)" = 1 ] || fail "nest-par: the inner command ran $(lines) times"
printf 'PASS: nest-par: an inner call of a call in a parallel batch\n'

# Hooks: PreToolUse fires for each inner call with the caller's id as parent_tool_use_id and may
# deny it; ordinary PostToolUse hooks fire for each inner call too; a required PostToolUse hook
# runs on the calling call's own result only.
fresh nest-hooks
printf 'hello\n' > "$WS/notes.txt"
mkdir -p "$HOME/.pic"
cat > "$T/pre.sh" <<HOOK
#!/bin/sh
in=\$(cat); printf '%s\n' "\$in" >> "$T/pre.log"
case \$in in *'"tool_name":"Bash"'*denyme*) echo 'not that one' >&2; exit 2 ;; esac
exit 0
HOOK
cat > "$T/post.sh" <<HOOK
#!/bin/sh
in=\$(cat); printf '%s %s\n' "\$1" "\$in" >> "$T/post.log"
HOOK
chmod +x "$T/pre.sh" "$T/post.sh"
cat > "$HOME/.pic/hooks.json" <<HOOK
{"hooks": {"PreToolUse": [{"hooks": [{"type": "command", "command": "$T/pre.sh"}]}],
 "PostToolUse": [{"hooks": [{"type": "command", "command": "$T/post.sh ordinary"},
                            {"type": "command", "command": "$T/post.sh required", "required": true}]}]}}
HOOK
printf 'tool raw nest {"rounds":[[{"tool":"bash","input":{"command":"echo denyme"}},{"tool":"read","input":{"path":"notes.txt"}}]]}\ntext done\n' \
    > "$T/nesthooks.script"
pic submit job-1 'make notes' > /dev/null
PIC_TEST_NESTED=1 pic run --script "$T/nesthooks.script" || fail "nest-hooks: run"
pic check > /dev/null || fail "nest-hooks: integrity check"
[ "$(grep -c '"parent_tool_use_id":"toolu_fake_0_0"' "$T/pre.log")" = 2 ] || fail "nest-hooks: PreToolUse without the parent id: $(cat "$T/pre.log")"
[ "$(sqlite3 "$DB" "SELECT state || ' ' || result FROM pic_nested_effect WHERE position = 1")" = 'skipped not that one' ] ||
    fail "nest-hooks: the deny did not skip the inner call: $(sqlite3 "$DB" 'SELECT * FROM pic_nested_effect')"
sqlite3 "$DB" "SELECT result FROM pic_effect WHERE id = 1" | grep -q '^1.1 bash error: not that one' || fail "nest-hooks: the caller did not get the deny"
[ "$(grep -c '^ordinary .*"tool_name":"Read".*"parent_tool_use_id":"toolu_fake_0_0"' "$T/post.log")" = 1 ] ||
    fail "nest-hooks: no ordinary PostToolUse for the inner read: $(cat "$T/post.log")"
[ "$(grep -c '^required ' "$T/post.log")" = 1 ] && grep -q '^required .*"tool_name":"nest"' "$T/post.log" ||
    fail "nest-hooks: the required PostToolUse hook did not run on the caller's result alone: $(cat "$T/post.log")"
rm -f "$HOME/.pic/hooks.json"
printf 'PASS: inner calls get PreToolUse and ordinary PostToolUse with their parent; required hooks the caller only\n'
