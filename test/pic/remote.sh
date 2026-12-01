#!/bin/sh
# Remote control through a relay (docs/design/remote-protocol.md): pic remote pair and pic remote
# against the test relay (test/pic/fake_relay.c, section 6 with the deployed Worker's deviations)
# and a scripted phone (test/pic/fake_phone.c, the initiator on pic's own Noise module). Pairing:
# the happy path, a wrong secret, a no, an expired offer, an offer used twice, and the phone that
# was not reading when paired was posted. Sessions: an unknown key, the wrong channel, a replayed
# and a reordered record, reconnecting and catching up from a cursor, a steer, an idle prompt, an
# abort, unpairing at the terminal and from the phone, pic remote killed at any moment, and two
# phones at once. The reply as it streams, images from the phone, and notifications to a test push
# service. Pairing from a paired phone: its approval, a rival, a wrong code, another phone's
# approval, the setting, and unpairing one device or every device from a phone, and every device at
# the terminal.
# Usage: test/pic/remote.sh [--no-faults]
set -eu
PIC=${PIC:?set PIC to the pic binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
RELAY=${RELAY:?set RELAY to the fake_relay binary}
PHONE=${PHONE:?set PHONE to the fake_phone binary}
SQLITE3=${SQLITE3:-sqlite3}
FAULTS=1
[ "${1:-}" = --no-faults ] && FAULTS=0
here=$(cd "$(dirname "$0")" && pwd)
S=$here/streams
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-remote.XXXXXX")
# pic keeps user state under HOME: never the real one.
export HOME="$T/home"
mkdir -p "$HOME/.pic"
unset PIC_KEY_FD OPENROUTER_API_KEY # a provider with no key here: the phone is told how to give pic remote one
export ANTHROPIC_API_KEY=pic-remote-test-key PIC_PI_EXPORT=0
export PIC_NO_NATIVE_CLIPBOARD=1 # /rc copies its link: never the real clipboard
# Every wait below is for an event, a record or a state, with a deadline only a failure waits out:
# 120 s at 50 ms a try, here and in the phone and the pty driver (PIC_TEST_SLOW), since the suite
# runs beside others on a loaded machine.
TRIES=2400
export PIC_TEST_SLOW=1
pids=
cleanup() {
    exec 2> /dev/null # the shell's notes on the jobs it kills
    "$PIC" remote stop > /dev/null 2>&1 || : # one /rc started, detached, if a case failed before stopping it
    for p in $pids; do kill -9 "$p" 2>/dev/null || true; done
    rm -rf -- "$T"
}
trap cleanup EXIT HUP INT TERM
# and a pic remote this run starts ends by itself (dev builds) should the run be killed before cleanup
export PIC_TEST_RC_DEADLINE_S=1800
fail() {
    printf 'FAIL: %s\n' "$*" >&2
    for f in "$T"/*.out "$T"/*.err "$T"/*.run "$HOME/.pic/remote.log"; do [ -s "$f" ] && { printf -- '--- %s\n' "$f" >&2; tail -20 "$f" >&2; }; done
    exit 1
}
bg() { pids="$pids $1"; }
await() { # FILE PATTERN [TRIES]: wait for the fixed string PATTERN in FILE (50 ms a try, 120 s by default)
    i=0
    until grep -qF -- "$2" "$1" 2>/dev/null; do
        i=$((i + 1))
        [ "$i" -lt "${3:-$TRIES}" ] || fail "timed out waiting for $2 in $1"
        sleep 0.05
    done
}
gone() { # PID: wait for it to exit; its status in rc
    rc=0
    wait "$1" || rc=$?
}
uq() { "$SQLITE3" -cmd ".timeout 10000" "$HOME/.pic/pic.sqlite" "$1"; }

if [ "$FAULTS" = 0 ]; then
    # The release build: pic remote with no store yet says to pair first, and pairs nothing. The
    # rest needs PIC_TEST_PASSPHRASE, a dev build's seam.
    if "$PIC" remote < /dev/null > "$T/notty.out" 2> "$T/notty.err"; then fail "release: pic remote ran with no terminal"; fi
    [ -s "$T/notty.err" ] || fail "release: no message"
    printf 'PASS: release: pic remote without a terminal exits with a message\n'
    exit 0
fi
export PIC_TEST_PASSPHRASE=remote-test-pass
# The conversations here are a person's (PIC_ORIGIN), and their workspaces under $T are listed: the
# temporary directories pic remote leaves out are, for this run, $T/tmp alone (a dev build's seam).
export PIC_ORIGIN=person PIC_TEST_RC_TEMP="$T/tmp"
# Notifications go to the test push service on loopback, as often as a test asks.
export PIC_TEST_RC_PUSH_HTTP=1 PIC_TEST_RC_PUSH_GAP_MS=0

# One relay for the whole run; its deadline outlives the script.
"$RELAY" "$T/relay.port" 3600 test-invite > "$T/relay.out" 2> "$T/relay.err" &
bg $!
i=0
while [ ! -s "$T/relay.port" ]; do
    i=$((i + 1))
    [ "$i" -lt $TRIES ] || fail "relay did not start"
    sleep 0.05
done
BASE="http://127.0.0.1:$(cat "$T/relay.port")"
"$PIC" settings remote.relay "$BASE" > /dev/null
state() { curl -s -X POST "$BASE/_test/state"; }
ctl() { curl -s -X POST "$BASE/_test/$1" > /dev/null; }

np=0
offer() { # start pic remote pair --pipe; its output in $PO, its stdin the fifo $PI (fd 3)
    np=$((np + 1))
    PO="$T/pair$np.out"
    PI="$T/pair$np.in"
    mkfifo "$PI"
    "$PIC" remote pair --pipe < "$PI" > "$PO" 2> "$T/pair$np.err" &
    PP=$!
    bg $PP
    exec 3> "$PI"
    await "$PO" '"type":"offer"'
    URL=$(sed -n 's/.*"url":"\([^"]*\)".*/\1/p' "$PO" | head -1)
    [ -n "$URL" ] || fail "offer: no address in $(cat "$PO")"
}
phone_pair() { # DIR NAME [ARGS]: the phone pairs in the background; its output in DIR.out
    mkdir -p "$1"
    "$PHONE" "$1" pair "$URL" "$2" ${3:-} > "$1.out" 2>&1 &
    PH=$!
    bg $PH
}

# ---- pairing -------------------------------------------------------------------------------
# Without the invite the relay refuses a new mailbox (403), and pairing says which setting to set.
if "$PIC" remote pair --pipe < /dev/null > "$T/noinv.out" 2> "$T/noinv.err"; then fail "invite: paired without one"; fi
grep -qF 'remote.invite' "$T/noinv.err" || fail "invite: message: $(cat "$T/noinv.err")"
"$PIC" settings remote.invite test-invite > /dev/null
printf 'PASS: a relay that wants an invite: pairing names the setting\n'

# The happy path: the two codes match, a yes commits one sealed device row, the phone hears paired,
# and the pairing channel is gone at the relay afterwards.
offer
case "$URL" in "$BASE/#p1."*) ;; *) fail "offer: address $URL" ;; esac
phone_pair "$T/ph1" "Phone One"
await "$PO" '"type":"code"'
await "$T/ph1.out" 'code '
want=$(sed -n 's/^code //p' "$T/ph1.out")
grep -qF "\"code\":\"$want\"" "$PO" || fail "pair: the codes differ: $(cat "$PO") / $want"
grep -qF '"name":"Phone One"' "$PO" || fail "pair: name: $(cat "$PO")"
[ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 0 ] || fail "pair: a row before the yes"
echo y >&3
gone $PH
[ "$rc" = 0 ] || fail "pair: phone exit $rc"
grep -qx paired "$T/ph1.out" || fail "pair: phone: $(cat "$T/ph1.out")"
gone $PP
exec 3>&-
[ "$rc" = 0 ] || fail "pair: pic exit $rc"
[ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 1 ] || fail "pair: rows"
[ "$(uq 'SELECT count(*) FROM picu_remote_key')" = 3 ] || fail "pair: keys"
uq "SELECT sealed FROM picu_remote_device" | grep -qF 'Phone One' && fail "pair: the device row is not sealed"
state | grep -qF 'channels 1 ' || fail "pair: relay channels: $(state)"
"$PIC" remote devices > "$T/devices.out" || fail "devices"
grep -qF 'Phone One' "$T/devices.out" || fail "devices: $(cat "$T/devices.out")"
grep -qF 'not running' "$T/devices.out" || fail "devices: running: $(cat "$T/devices.out")"
printf 'PASS: pairing: matching codes, a yes, one sealed row, the pairing channel deleted\n'

# The same address again: the offer was spent, its channel deleted; the phone hears it is gone.
phone_pair "$T/ph1b" "Phone Again"
gone $PH
[ "$rc" = 4 ] || fail "reused: phone exit $rc: $(cat "$T/ph1b.out")"
[ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 1 ] || fail "reused: rows"
printf 'PASS: a used pairing address is refused by the relay\n'

# A no at the terminal: the phone hears pair_refused and nothing is written.
offer
phone_pair "$T/ph2" "Phone No"
await "$PO" '"type":"code"'
echo n >&3
gone $PH
[ "$rc" = 3 ] || fail "no: phone exit $rc: $(cat "$T/ph2.out")"
gone $PP
exec 3>&-
[ "$rc" != 0 ] || fail "no: pic exit 0"
grep -qF '"type":"refused"' "$PO" || fail "no: $(cat "$PO")"
[ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 1 ] || fail "no: rows"
state | grep -qF 'channels 1 ' || fail "no: relay channels: $(state)"
printf 'PASS: a no at the terminal: the phone is refused, nothing is written\n'

# The wrong secret: a first message that does not verify is ignored (the phone hears nothing), and
# five end the offer.
offer
for k in 1 2 3 4 5; do phone_pair "$T/bad$k" "Bad $k" wrong-psk; done
await "$PO" 'too many pairing attempts failed'
gone $PP
exec 3>&-
[ "$rc" != 0 ] || fail "wrong psk: pic exit 0"
grep -qF '"type":"code"' "$PO" && fail "wrong psk: a code was shown"
[ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 1 ] || fail "wrong psk: rows"
for k in 1 2 3 4 5; do grep -qF 'paired' "$T/bad$k.out" && fail "wrong psk: phone $k paired"; done
printf 'PASS: a first message under the wrong secret is ignored; five end the offer\n'

# An offer that expires: a phone past its time refuses it itself; one that got as far as the code
# hears pair_refused when it ends, and the channel goes.
PIC_TEST_PAIR_TTL=3 offer
phone_pair "$T/ph3" "Phone Slow"
await "$PO" '"type":"code"'
gone $PH
[ "$rc" = 3 ] || fail "expired: phone exit $rc: $(cat "$T/ph3.out")"
gone $PP
exec 3>&-
grep -qF '"type":"expired"' "$PO" || fail "expired: $(cat "$PO")"
sleep 1
phone_pair "$T/ph3b" "Phone Late"
gone $PH
[ "$rc" = 5 ] || fail "expired: late phone exit $rc: $(cat "$T/ph3b.out")"
state | grep -qF 'channels 1 ' || fail "expired: relay channels: $(state)"
[ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 1 ] || fail "expired: rows"
printf 'PASS: an expired offer: refused to a phone mid-pairing, and by a phone that comes late\n'

# The phone is reconnecting when paired is posted (the relay says Pic-Peer: 0): the pairing channel
# stays until the phone reads again, so paired is not lost with it.
offer
phone_pair "$T/ph4" "Phone Away" "late 2500"
await "$T/ph4.out" away
echo y >&3
gone $PH
[ "$rc" = 0 ] || fail "away: phone exit $rc: $(cat "$T/ph4.out")"
gone $PP
exec 3>&-
[ "$rc" = 0 ] || fail "away: pic exit $rc"
[ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 2 ] || fail "away: rows"
state | grep -qF 'channels 2 ' || fail "away: relay channels: $(state)"
printf 'PASS: paired reaches a phone that was reconnecting; the pairing channel goes after\n'

# ---- pic remote ------------------------------------------------------------------------------
n=0
spid=
serve() { # SPEC...: a fresh scripted model, journal and workspace
    [ -n "$spid" ] && kill "$spid" 2>/dev/null
    n=$((n + 1))
    mkdir "$T/log$n" "$T/ws$n"
    DB="$T/j$n.sqlite"
    WS="$T/ws$n"
    LOG="$T/log$n"
    "$SERVER" "$T/sport$n" "$LOG" 3600 "$@" &
    spid=$!
    bg $spid
    i=0
    while [ ! -s "$T/sport$n" ]; do
        i=$((i + 1))
        [ "$i" -lt $TRIES ] || fail "model server did not start"
        sleep 0.05
    done
    printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$ANTHROPIC_API_KEY","models":[{"id":"m"}]}}}' \
        "$(cat "$T/sport$n")" > "$T/models$n.json"
    export PIC_MODELS_FILE="$T/models$n.json"
}
pic() { "$PIC" --db "$DB" --workspace "$WS" --model fake/m "$@"; }
q() { "$SQLITE3" -cmd ".timeout 10000" "$DB" "$1"; }
until_sql() { # SQL VALUE: wait up to 120 s for the query to print VALUE
    i=0
    until [ "$(q "$1")" = "$2" ]; do
        i=$((i + 1))
        [ "$i" -lt $TRIES ] || fail "timed out waiting for [$1] = $2: $(q "$1")"
        sleep 0.05
    done
}
nr=0
remote() { # start pic remote; its output in $RO
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
}
script() { # DIR: run the phone of DIR on the script on stdin, in the background; output in DIR.run
    cat > "$1.script"
    rm -f "$1"/go* "$1"/at*
    "$PHONE" "$1" run < "$1.script" > "$1.run" 2>&1 &
    PR=$!
    bg $PR
}
done_ok() { # PID WHAT: the phone's script ran to its end
    gone "$1"
    [ "$rc" = 0 ] || fail "$2: phone exit $rc"
}
DEV1=$(uq "SELECT lower(hex(id)) FROM picu_remote_device WHERE paired_ms = (SELECT min(paired_ms) FROM picu_remote_device)")
DEVJ=$("$PIC" remote devices --json)
DEV1B=$("$SQLITE3" :memory: "SELECT substr(json_extract(value, '\$.origin'), 8) FROM json_each(json_extract('$DEVJ', '\$.devices'))
    WHERE json_extract(value, '\$.id') = '$DEV1'")
[ -n "$DEV1B" ] || fail "devices --json: no origin for $DEV1: $DEVJ"

# A conversation to look at: one request, finished.
# Connections: the first ask, the phone's prompt, the steer's hold, its reply and the follow-up, the
# abort's hold, a fork's own request, the fork's command and hold, the cut's hold and reply, then
# each crash's hold, reply and follow-up.
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/bash_hold.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/bash_hold.sse" \
    "sse:$S/text.sse" "sse:$S/bash_out.sse" "sse:$S/bash_hold.sse" "sse:$S/bash_hold.sse" "sse:$S/text.sse" "sse:$S/bash_hold.sse" \
    "sse:$S/text.sse" "sse:$S/text.sse" \
    "sse:$S/bash_hold.sse" "sse:$S/text.sse" "sse:$S/text.sse"
pic ask 'first question' > /dev/null 2> "$T/ask.err" || fail "ask: $(cat "$T/ask.err")"
SID=$(q "SELECT id FROM pic_session ORDER BY updated_ms DESC LIMIT 1")
SESS="$DB/$SID"
export PIC_TEST_RC_SEEN_MS=200 # a connected phone's "last seen" is written again after 0.2 s, not 30
remote
unset PIC_TEST_RC_SEEN_MS
grep -qF '2 devices' "$RO" || fail "remote: $(cat "$RO")"
"$PIC" remote devices > "$T/devices2.out"
grep -qF 'pic remote is running' "$T/devices2.out" || fail "devices: running: $(cat "$T/devices2.out")"
"$PIC" remote > "$T/second.out" 2> "$T/second.err" && fail "a second pic remote ran"
grep -qF 'already running' "$T/second.err" || fail "second: $(cat "$T/second.err")"
printf 'PASS: pic remote: serves the paired phones; a second one refuses; devices says it runs\n'

# Version hello: pic's first message on each confirmed session carries protocol version and build;
# an older phone answering hello with error/unknown_type gets no error back, and a mismatched
# protocol or build string with quotes encodes cleanly.
VER=$("$PIC" --version | awk '{print $2}')
[ -n "$VER" ] || fail "hello: no pic --version"
script "$T/ph1" <<EOS
expect {"type":"hello","payload":{"protocol":1,"build":"$VER"}}
send {"type":"error","payload":{"code":"unknown_type"}}
send {"type":"ping"}
expect {"type":"pong"}
expectnot "unknown_type" 500
newsession
expect {"type":"hello","payload":{"protocol":1,"build":"$VER"}}
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR hello
first_down=$(grep '^<- ' "$T/ph1.run" | head -1)
want="<- {\"type\":\"hello\",\"payload\":{\"protocol\":1,\"build\":\"$VER\"}}"
[ "$first_down" = "$want" ] ||
    fail "hello: first message down was not hello: $first_down"
[ "$(grep -cF -- "$want" "$T/ph1.run")" = 2 ] ||
    fail "hello: expected hello on both sessions: $(cat "$T/ph1.run")"
kill "$RP"
gone "$RP"
nr=$((nr + 1))
RO="$T/remote$nr.out"
PIC_TEST_RC_PROTOCOL=2 PIC_TEST_RC_BUILD='2026-12-01 "rc"' "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
script "$T/ph1" <<EOS
expect {"type":"hello","payload":{"protocol":2,"build":"2026-12-01 \"rc\""}}
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR hello-mismatch
first_down=$(grep '^<- ' "$T/ph1.run" | head -1)
[ "$first_down" = '<- {"type":"hello","payload":{"protocol":2,"build":"2026-12-01 \"rc\""}}' ] ||
    fail "hello-mismatch: first message down: $first_down"
kill "$RP"
gone "$RP"
export PIC_TEST_RC_SEEN_MS=200
remote
unset PIC_TEST_RC_SEEN_MS
printf 'PASS: version hello: protocol and build first on every session, error ignored, mismatched version encoded\n'

# The list, ping and pong, following from the start, the journal's events with their seq and a
# mark; get_state and get_messages answered from the journal.
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$SESS"
send {"type":"ping"}
expect {"type":"pong"}
send {"type":"sync","session":"$SESS","seq":0}
expect "type":"agent_start"
expect "type":"agent_end"
expect {"type":"sync","session":"$SESS"
keyed
cmd k-state-0000000001 {"type":"command","session":"$SESS","key":"k-state-0000000001","payload":{"type":"get_state","id":"s1"}}
expect "command":"get_state"
cmd k-msgs-00000000001 {"type":"command","session":"$SESS","key":"k-msgs-00000000001","payload":{"type":"get_messages"}}
expect "first question"
send {"type":"bogus"}
expect "unknown_type"
EOS
done_ok $PR follow
grep -qF '"running":false' "$T/ph1.run" || fail "follow: no idle mark: $(cat "$T/ph1.run")"
grep -qF '"origin":"local","payload":{"type":"message_start","message":{"role":"user","content":[{"type":"text","text":"first question"' "$T/ph1.run" ||
    fail "follow: the terminal's message has no origin local: $(grep -F 'first question' "$T/ph1.run")"
grep -qF '"sessionId":"'"$SID"'"' "$T/ph1.run" || fail "follow: get_state: $(grep get_state "$T/ph1.run")"
grep -qF '"session":"'"$SESS"'",' "$T/ph1.run" && grep -F '"session":"'"$SESS"'",' "$T/ph1.run" |
    grep -qF '"title":"first question","preview":"Hello, \"world\"","state":"idle"' ||
    fail "list: title, preview, state: $(grep -F '"type":"sessions"' "$T/ph1.run")"
printf 'PASS: a phone lists conversations, follows one from the journal (its sync'"'"'s key on each event and mark, the terminal'"'"'s message local), and asks for its state\n'

# A phone connected all along is seen now, not when its session began.
if [ "$FAULTS" = 1 ]; then
    script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
mark go-seen
waitfor at-seen
sleep 300
send {"type":"ping"}
expect {"type":"pong"}
EOS
    i=0; until [ -e "$T/ph1/go-seen" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "seen: $(cat "$T/ph1.run")"; sleep 0.05; done
    uq "UPDATE picu_remote_device SET seen_ms = 1000"
    touch "$T/ph1/at-seen" # the next ping is 0.3 s on, past PIC_TEST_RC_SEEN_MS
    done_ok $PR seen
    [ "$(uq "SELECT count(*) FROM picu_remote_device WHERE seen_ms > 1000")" -ge 1 ] || fail "seen: a connected phone's last seen did not move"
    printf 'PASS: a connected phone'"'"'s last seen follows its messages\n'
fi

# Replayed and reordered records are dropped before decryption and change nothing.
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "type":"sessions"
replay
send {"type":"ping"}
expect {"type":"pong"}
swapsend {"type":"sessions"}
expect {"type":"pong"}
send {"type":"ping"}
expect {"type":"pong"}
count "type":"sessions" 1
EOS
done_ok $PR replay
printf 'PASS: a replayed record and one that arrives after a later one are dropped\n'

# Records a confirmed session cannot open, three in a row, reset it, so the phone makes a new one
# instead of waiting; a stream that keeps its keepalive while records stop is opened again once a
# phone on screen has been quiet that long (PIC_TEST_RC_QUIET_MS); and each line of the log says
# when, and why it reconnected, dropped or reset. (The phone takes a reset 5 s after its handshake.)
if [ "$FAULTS" = 1 ]; then
    kill "$RP"
    gone "$RP"
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_RC_QUIET_MS=1500 PIC_TEST_RC_STALL_MS=1500 PIC_TEST_RC_STALL_FILE="$T/stall" PIC_TEST_RC_PAGE=2 \
        PIC_TEST_RC_SLOW_PHASE="answering Phone One's command get_wakes:2500" \
        "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
sleep 5500
garble 3
expectreset
send {"type":"ping"}
expect {"type":"pong"}
EOS
    done_ok $PR garble
    [ "$(grep -c '^session$' "$T/ph1.run")" -ge 2 ] || fail "garble: no new session: $(cat "$T/ph1.run")"
    cat "$RO" "$T/remote$nr.err" > "$T/garble.log"
    grep -qF 'did not open (2 in a row)' "$T/garble.log" || fail "garble: no drop line: $(cat "$T/garble.log")"
    grep -qF '3 records in a row did not open' "$T/garble.log" || fail "garble: no reset line: $(cat "$T/garble.log")"
    printf 'PASS: records a session cannot open, three in a row, reset it, and the phone starts a new one\n'

    script "$T/ph1" <<EOS
send {"type":"presence","payload":{"visible":true}}
send {"type":"ping"}
expect {"type":"pong"}
mark go-deaf
waitfor at-deaf
send {"type":"ping"}
expect {"type":"pong"}
EOS
    i=0; until [ -e "$T/ph1/go-deaf" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "deaf: $(cat "$T/ph1.run")"; sleep 0.05; done
    ctl deaf
    touch "$T/ph1/at-deaf"
    done_ok $PR deaf
    cat "$RO" "$T/remote$nr.err" > "$T/deaf.log"
    grep -qF 'reconnecting' "$T/deaf.log" || fail "deaf: no reconnect line: $(cat "$T/deaf.log")"
    grep -qF 'the stream ended (asked to reconnect)' "$T/deaf.log" || fail "deaf: no reason: $(cat "$T/deaf.log")"
    stamp='^[0-9]\{4\}-[0-9][0-9]-[0-9][0-9]T[0-9][0-9]:[0-9][0-9]:[0-9][0-9]Z pic remote: '
    [ "$(grep -vc "$stamp" "$T/deaf.log")" = 0 ] || fail "log: a line without its time: $(grep -v "$stamp" "$T/deaf.log")"
    printf 'PASS: a stream that brings keepalives but no records is opened again; each log line has its time\n'

    # Another pic holding the journal's write lock (a loop round, a running request) does not stop
    # pic remote: a command that must write is answered busy at once, and everything else goes on.
    rm -f "$T/hold.in"
    mkfifo "$T/hold.in"
    "$SQLITE3" "$DB" < "$T/hold.in" > "$T/hold.out" 2>&1 &
    HOLD=$!
    bg $HOLD
    exec 4> "$T/hold.in"
    printf 'BEGIN IMMEDIATE; UPDATE pic_session SET updated_ms = updated_ms;\nSELECT 1;\n' >&4
    await "$T/hold.out" 1
    t0=$(date +%s)
    script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
send {"type":"command","session":"$SESS","key":"k-held-0000000001","payload":{"type":"follow_up","message":"held"}}
expect "code":"busy"
send {"type":"sync","session":"$SESS","seq":-1}
expect {"type":"sync","session":"$SESS"
send {"type":"ping"}
expect {"type":"pong"}
EOS
    done_ok $PR held
    t1=$(date +%s)
    printf 'COMMIT;\n' >&4
    exec 4>&-
    gone $HOLD
    grep -qF 'busy on the computer' "$T/ph1.run" || fail "held: $(cat "$T/ph1.run")"
    [ $((t1 - t0)) -lt 15 ] || fail "held: the phone waited $((t1 - t0)) s"
    # held for the whole script, a loop that waited on the lock would be stuck seconds on end; a
    # second's hiccup on a loaded machine (the stall seam is 1.5 s here) is not that
    if grep -Eq '(moving again after|stuck for) ([5-9]|[1-9][0-9]+) s' "$RO"; then fail "held: the loop stalled: $(grep -F stall "$RO")"; fi
    printf 'PASS: a journal another pic is writing: a command is answered busy and pic remote goes on\n'

    # A long history goes a page at a time (PIC_TEST_RC_PAGE=2 entries), each page with its mark,
    # and arrives whole: every entry once, in order.
    script "$T/ph1" <<EOS
send {"type":"sync","session":"$SESS","seq":0}
expect "type":"agent_end"
sleep 2000
EOS
    done_ok $PR pages
    last=$(q "SELECT max(e.seq) FROM pic_entry e JOIN pic_submission u ON u.id = e.submission_id WHERE u.session_id = '$SID'")
    marks=$(grep -c '^<- {"type":"sync","session":"'"$SESS"'"' "$T/ph1.run")
    [ "$marks" -ge 2 ] || fail "pages: $marks marks: $(cat "$T/ph1.run")"
    grep -qF '"type":"sync","session":"'"$SESS"'","seq":'"$last"',' "$T/ph1.run" || fail "pages: no mark at $last: $(grep '"type":"sync"' "$T/ph1.run")"
    seqs=$(grep -o '"payload":{"type":"message_end","seq":[0-9]*' "$T/ph1.run" | grep -o '[0-9]*$')
    [ "$(printf '%s\n' "$seqs" | sort -n | uniq -d)" = "" ] || fail "pages: an entry twice"
    [ "$(printf '%s\n' "$seqs" | sort -n)" = "$seqs" ] || fail "pages: out of order"
    [ "$(printf '%s\n' "$seqs" | wc -l | tr -d ' ')" = "$(q "SELECT count(*) FROM pic_entry e JOIN pic_submission u ON u.id = e.submission_id WHERE u.session_id = '$SID' AND e.kind IN ('user', 'assistant', 'answer')")" ] ||
        fail "pages: messages: $seqs"
    printf 'PASS: a long history goes in pages, each with its mark, every message once and in order\n'

    # A loop that does not come back is logged by the watchdog, and pic remote status says stalled;
    # once it moves again, both say so.
    touch "$T/stall"
    await "$RO" 'stalled: the loop has been stuck'
    i=0
    until PIC_TEST_RC_STALL_MS=1500 "$PIC" remote status > "$T/stalled.out" 2>&1 && grep -qF 'stalled for' "$T/stalled.out"; do
        i=$((i + 1))
        [ "$i" -lt "$TRIES" ] || fail "stall: status: $(cat "$T/stalled.out")"
        sleep 0.05
    done
    rm -f "$T/stall"
    await "$RO" 'the loop is moving again'
    i=0
    until PIC_TEST_RC_STALL_MS=1500 "$PIC" remote status > "$T/stalled.out" 2>&1 && grep -qF ': connected' "$T/stalled.out"; do
        i=$((i + 1))
        [ "$i" -lt "$TRIES" ] || fail "stall: status after: $(cat "$T/stalled.out")"
        sleep 0.05
    done
    printf 'PASS: a stuck loop is logged with what it was doing, and status says stalled until it moves\n'

    # A command that reads the journal is a job on a worker: one held 2.5 s inside it
    # (PIC_TEST_RC_SLOW_PHASE sleeps there) is logged as slow with the phone and the command, while
    # the loop answers a ping at once and does not stall; the command's answer comes after.
    before=$(wc -l < "$RO")
    script "$T/ph1" <<EOS
cmd k-wakes-000000001 {"type":"command","session":"$SESS","key":"k-wakes-000000001","payload":{"type":"get_wakes"}}
ping 2000
expect "command":"get_wakes"
EOS
    done_ok $PR "slow job"
    grep -q '^pong [0-9]* ms$' "$T/ph1.run" || fail "slow job: no pong while the job ran: $(cat "$T/ph1.run")"
    [ "$(grep -n 'pong\|"command":"get_wakes"' "$T/ph1.run" | head -1 | grep -c pong)" = 1 ] || fail "slow job: the answer came before the pong: $(cat "$T/ph1.run")"
    await "$RO" "slow: answering Phone One's command get_wakes has run"
    if tail -n +$((before + 1)) "$RO" | grep -q 'stalled: the loop has been stuck'; then fail "slow job: the loop stalled: $(tail -n +$((before + 1)) "$RO" | grep stalled)"; fi
    printf 'PASS: a slow command is logged as a slow job with the phone and the command, and the loop goes on\n'
    kill "$RP"
    gone "$RP"

    # Every job slow (a slow disk: PIC_TEST_RC_JOB_MS sleeps in each get_state, and in each tick of
    # the journal) and 200 phone messages queued at once: the loop answers pings within a second
    # throughout (a late one or two allowed on a loaded machine), every command gets one answer,
    # and the answers of one journal come in the order sent. A command whose job runs far past its
    # budget is answered busy by the loop while it runs.
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_RC_JOB_MS="command get_state:20" PIC_TEST_RC_STALL_MS=1500 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    {
        i=1
        while [ $i -le 200 ]; do
            printf 'send {"type":"command","session":"%s","key":"k-many-%010d","payload":{"type":"get_state"}}\n' "$SESS" $i
            i=$((i + 1))
        done
        i=0
        while [ $i -lt 10 ]; do printf 'ping 1000\nsleep 300\n'; i=$((i + 1)); done
        printf 'waitcount "key":"k-many- 200\n'
    } > "$T/many.script"
    script "$T/ph1" < "$T/many.script"
    done_ok $PR "many"
    late=$(grep -c '^late pong$' "$T/ph1.run" || :)
    [ "$late" -le 2 ] || fail "many: $late of 10 pings went unanswered for a second: $(grep pong "$T/ph1.run")"
    for k in $(grep -o '"key":"k-many-[0-9]*"' "$T/ph1.run" | sort | uniq -d); do fail "many: two answers for $k"; done
    got=$(grep '"type":"response"' "$T/ph1.run" | grep -o 'k-many-[0-9]*' | sed 's/k-many-0*//')
    [ "$(printf '%s\n' "$got" | sort -n)" = "$got" ] || fail "many: answers out of order: $(printf '%s ' $got)"
    [ "$(printf '%s\n' "$got" | wc -l | tr -d ' ')" -ge 100 ] || fail "many: only $(printf '%s\n' "$got" | wc -l) answered, the rest busy"
    if grep -q 'stalled: the loop has been stuck' "$RO"; then fail "many: the loop stalled: $(grep stalled "$RO")"; fi
    printf 'PASS: 200 messages queued behind slow jobs: pings answered within a second, every command once, in order\n'
    kill "$RP"
    gone "$RP"

    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_RC_JOB_MS="command get_session_stats:6000" PIC_TEST_RC_STALL_MS=1500 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
send {"type":"command","session":"$SESS","key":"k-overrun-00000001","payload":{"type":"get_session_stats"}}
expect "code":"busy"
ping 1000
sleep 4000
EOS
    done_ok $PR "overrun"
    grep -q '^pong [0-9]* ms$' "$T/ph1.run" || fail "overrun: no pong: $(cat "$T/ph1.run")"
    [ "$(grep -c 'k-overrun-00000001' "$T/ph1.run")" = 1 ] || fail "overrun: answered twice: $(grep k-overrun "$T/ph1.run")"
    printf 'PASS: a command whose job runs past its budget is answered busy by the loop, once\n'
    kill "$RP"
    gone "$RP"

    # A busy answer is never a lie. A command whose job has committed when it runs past its budget
    # (PIC_TEST_RC_JOB_AFTER_MS holds the worker after the work) gets its own answer, not busy; one
    # held before its work is answered busy and commits nothing. An abort while nothing runs: its
    # row is written refused at once, so it changes nothing else.
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_RC_JOB_AFTER_MS="command abort:3500" "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
send {"type":"command","session":"$SESS","key":"k-late-0000000001","payload":{"type":"abort"}}
expect "key":"k-late-0000000001"
EOS
    done_ok $PR "committed, then late"
    grep -F 'k-late-0000000001' "$T/ph1.run" | grep -qF 'nothing to abort' ||
        fail "committed, then late: not its own answer: $(grep -F k-late "$T/ph1.run")"
    [ "$(q "SELECT count(*) FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-late-0000000001'")" = 1 ] || fail "committed, then late: no row"
    kill "$RP"
    gone "$RP"
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_RC_JOB_MS="command abort:6000" PIC_TEST_RC_STALL_MS=1500 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
send {"type":"command","session":"$SESS","key":"k-early-000000001","payload":{"type":"abort"}}
expect "code":"busy"
EOS
    done_ok $PR "late, then committing"
    await "$RO" "command abort ended after"
    [ "$(q "SELECT count(*) FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-early-000000001'")" = 0 ] ||
        fail "late, then committing: answered busy, yet its row was written"
    kill "$RP"
    gone "$RP"
    # a saved key goes to the user database, which the journal's hook does not see: told busy, it is not saved
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_RC_JOB_MS="command set_credential:6000" "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
send {"type":"command","session":"$SESS","key":"k-early-persist001","payload":{"type":"set_credential","provider":"fake","label":"env","persist":true}}
expect "code":"busy"
EOS
    done_ok $PR "a saved key, answered busy"
    sleep 7 # the held job (6 s) has run its work by now
    [ "$(uq "SELECT count(*) FROM picu_setting WHERE key = 'activeKey:fake'")" = 0 ] ||
        fail "a saved key, answered busy: it was saved"
    kill "$RP"
    gone "$RP"
    nr=$((nr + 1)) # the control: the same command, not held, saves the key
    RO="$T/remote$nr.out"
    "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
send {"type":"command","session":"$SESS","key":"k-late-persist0001","payload":{"type":"set_credential","provider":"fake","label":"env","persist":true}}
expect "command":"set_credential","success":true
EOS
    done_ok $PR "a saved key, in time"
    [ "$(uq "SELECT count(*) FROM picu_setting WHERE key = 'activeKey:fake'")" = 1 ] ||
        fail "a saved key, in time: it was not saved"
    uq "DELETE FROM picu_setting WHERE key = 'activeKey:fake'"
    printf 'PASS: a command that committed before its job ran late gets its answer; one answered busy commits nothing\n'
    kill "$RP"
    gone "$RP"
    remote
fi

# A key from another phone's static key on this phone's channel: no answer.
mkdir -p "$T/thief"
{ sed -n 1p "$T/ph4/pairing"; sed -n 2,4p "$T/ph4/pairing"; sed -n 5p "$T/ph1/pairing"; sed -n 6p "$T/ph4/pairing"; } > "$T/thief/pairing"
script "$T/thief" <<EOS
nosession 3000
EOS
done_ok $PR "wrong channel"
printf 'PASS: a known static key on another device'"'"'s channel gets no answer\n'

# A prompt while nothing runs is a keyed admission: one request under rc:DEVICE:KEY, in a process of
# its own, with the conversation's model; the same key again reports it and starts nothing more.
script "$T/ph1" <<EOS
send {"type":"sync","session":"$SESS","seq":-1}
expect "running":false
cmd k-prompt-000000001 {"type":"command","session":"$SESS","key":"k-prompt-000000001","payload":{"type":"prompt","message":"from the phone"}}
expect "command":"prompt","success":true
seen :k-prompt-000000001","status":"answered"
waitcount "text":"from the phone" 2
send {"type":"command","session":"$SESS","key":"k-prompt-000000001","payload":{"type":"prompt","message":"from the phone"}}
expect "command":"prompt","success":true
sleep 1000
EOS
done_ok $PR prompt
[ "$(q "SELECT count(*) FROM pic_submission WHERE request_key LIKE 'rc:%:k-prompt-000000001'")" = 1 ] ||
    fail "prompt: submissions: $(q 'SELECT request_key, status FROM pic_submission')"
[ "$(q "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%'")" = answered ] ||
    fail "prompt: $(q "SELECT status, error FROM pic_submission WHERE request_key LIKE 'rc:%'")"
[ -e "$LOG/2.req" ] || fail "prompt: the conversation's model was not asked"
[ "$(q "SELECT count(*) FROM pic_entry WHERE kind = 'user' AND body = 'from the phone'")" = 1 ] || fail "prompt: entries"
[ "$(q 'SELECT count(*) FROM pic_submission')" = 2 ] || fail "prompt: an extra request"
printf 'PASS: a prompt from the phone starts one request; its key again starts nothing\n'

# While a request runs: a steer goes through the inbox (ack once committed, the response once it is
# delivered, the sender the device); a prompt without streamingBehavior gets Pi's error, and with
# it becomes a follow-up.
rm -f "$WS/started" "$WS/release"
pic ask --session "$SID" 'hold on' > "$T/hold.out" 2> "$T/hold.err" &
HP=$!
bg $HP
i=0
until [ -e "$WS/started" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "hold: did not start"; sleep 0.05; done
script "$T/ph1" <<EOS
send {"type":"sync","session":"$SESS","seq":-1}
expect "running":true
cmd k-steer-0000000001 {"type":"command","session":"$SESS","key":"k-steer-0000000001","payload":{"type":"steer","message":"steer from the phone"}}
expect {"type":"ack","key":"k-steer-0000000001","payload":{"state":"pending"}}
cmd k-prompt-000000002 {"type":"command","session":"$SESS","key":"k-prompt-000000002","payload":{"type":"prompt","message":"too soon"}}
expect Agent is already processing
cmd k-prompt-000000003 {"type":"command","session":"$SESS","key":"k-prompt-000000003","payload":{"type":"prompt","message":"after that","streamingBehavior":"followUp"}}
expect {"type":"ack","key":"k-prompt-000000003"
mark go-release
expect "status":"answered"
waitcount "key":"k-steer-0000000001","payload":{"type":"response","command":"steer","success":true 1
waitcount "message":{"role":"user","content":[{"type":"text","text":"steer from the phone"}]},"origin":"remote:$DEV1B"} 2
sleep 500
count "key":"k-steer-0000000001","payload":{"type":"response","command":"steer","success":true 1
count "message":{"role":"user","content":[{"type":"text","text":"steer from the phone"}]},"origin":"remote:$DEV1B"} 2
EOS
i=0
until [ -e "$T/ph1/go-release" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "steer: the phone did not get its ack: $(cat "$T/ph1.run")"; sleep 0.05; done
touch "$WS/release"
done_ok $PR steer
gone $HP
[ "$rc" = 0 ] || fail "steer: the held request: exit $rc: $(cat "$T/hold.err")"
[ "$(q "SELECT count(*) FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-steer-0000000001' AND sender LIKE 'remote:%' AND state = 'delivered'")" = 1 ] ||
    fail "steer: inbox: $(q 'SELECT msg_key, sender, state FROM pic_inbox')"
[ "$(q "SELECT count(*) FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-prompt-000000003'")" = 1 ] || fail "follow-up: inbox"
[ "$(q "SELECT count(*) FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-prompt-000000002'")" = 0 ] || fail "too soon: a row"
[ "$(q "SELECT count(*) FROM pic_entry WHERE kind = 'user' AND body = 'steer from the phone'")" = 1 ] || fail "steer: entries"
"$PIC" --db "$DB" check > /dev/null || fail "steer: integrity"
printf 'PASS: a steer from the phone reaches the running request once; a prompt then follows Pi\n'

hold() { # a request in SESS whose bash call waits for $WS/release
    rm -f "$WS/started" "$WS/release"
    pic ask --session "$SID" 'hold on' > "$T/hold.out" 2> "$T/hold.err" &
    HP=$!
    bg $HP
    i=0
    until [ -e "$WS/started" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "hold: did not start: $(cat "$T/hold.err")"; sleep 0.05; done
}

# An abort from the phone cancels the running request.
hold
script "$T/ph1" <<EOS
cmd k-abort-0000000001 {"type":"command","session":"$SESS","key":"k-abort-0000000001","payload":{"type":"abort"}}
expect "key":"k-abort-0000000001","payload":{"type":"response","command":"abort","success":true
EOS
done_ok $PR abort
gone $HP
[ "$rc" != 0 ] || fail "abort: the request was not stopped"
[ "$(q "SELECT status || ' ' || error FROM pic_submission ORDER BY id DESC LIMIT 1")" = "failed cancelled" ] ||
    fail "abort: $(q 'SELECT status, error FROM pic_submission ORDER BY id DESC LIMIT 1')"
printf 'PASS: an abort from the phone stops the running request\n'

# fork_session (pic's own): a new conversation from the end of this one, or from an entry that ends a
# turn, answered with its W/C; listed next as a phone's; a resend of the key gets the same
# conversation and makes no second one; the key with another command is refused; a point that is
# not one is the response's error. While a request runs, the end is where its last finished request
# ended, and an entry of the running request is refused.
FHEAD=$(q "SELECT head_seq FROM pic_session WHERE id = '$SID'")
FSUB=$(q "SELECT min(id) FROM pic_submission WHERE session_id = '$SID'")
FAT=$(q "SELECT max(seq) FROM pic_entry WHERE submission_id = $FSUB")
FUSER=$(q "SELECT min(seq) FROM pic_entry WHERE submission_id = $FSUB AND kind = 'user'")
FWANT=$FHEAD # the end before the held request
script "$T/ph1" <<EOS
cmd k-fork-00000000001 {"type":"command","session":"$SESS","key":"k-fork-00000000001","payload":{"type":"fork_session"}}
expect "command":"fork_session","success":true,"data":{"session":"$DB/
send {"type":"command","session":"$SESS","key":"k-fork-00000000001","payload":{"type":"fork_session"}}
waitcount "key":"k-fork-00000000001","payload":{"id":null,"type":"response","command":"fork_session","success":true 2
send {"type":"command","session":"$SESS","key":"k-fork-00000000001","payload":{"type":"fork_session","at":$FAT}}
expect {"type":"error","key":"k-fork-00000000001","payload":{"code":"refused","message":"that key was used to fork another point or conversation"}}
cmd k-fork-00000000002 {"type":"command","session":"$SESS","key":"k-fork-00000000002","payload":{"type":"fork_session","at":$FAT}}
expect "command":"fork_session","success":true,"data":{"session":"$DB/
cmd k-fork-00000000003 {"type":"command","session":"$SESS","key":"k-fork-00000000003","payload":{"type":"fork_session","at":$FUSER}}
expect "command":"fork_session","success":false,"error":"entry $FUSER is not a point to fork from: it must be on this conversation and end a turn"
cmd k-fork-00000000004 {"type":"command","session":"$SESS","key":"k-fork-00000000004","payload":{"type":"fork_session","at":"x"}}
expect {"type":"error","key":"k-fork-00000000004","payload":{"code":"bad_command"
EOS
done_ok $PR "fork"
F1=$(sed -n 's/.*"key":"k-fork-00000000001".*"command":"fork_session","success":true,"data":{"session":"[^"]*\/\([0-9a-f]*\)".*/\1/p' "$T/ph1.run" | sort -u)
F2=$(sed -n 's/.*"key":"k-fork-00000000002".*"command":"fork_session","success":true,"data":{"session":"[^"]*\/\([0-9a-f]*\)".*/\1/p' "$T/ph1.run" | sort -u)
[ -n "$F1" ] && [ "$(printf '%s\n' "$F1" | wc -l)" -eq 1 ] || fail "fork: the resend named another conversation: [$F1] $(grep k-fork-00000000001 "$T/ph1.run")"
grep -qF "\"data\":{\"session\":\"$DB/$F1\",\"at\":$FHEAD}" "$T/ph1.run" || fail "fork: at the end: $(grep k-fork-00000000001 "$T/ph1.run")"
grep -qF "\"data\":{\"session\":\"$DB/$F2\",\"at\":$FAT}" "$T/ph1.run" || fail "fork: at $FAT: $(grep k-fork-00000000002 "$T/ph1.run")"
[ "$(q "SELECT count(*) FROM pic_session WHERE forked_from = '$SID'")" = 2 ] || fail "fork: forks: $(q "SELECT id, head_seq FROM pic_session WHERE forked_from = '$SID'")"
[ "$(q "SELECT head_seq FROM pic_session WHERE id = '$F1'")" = "$FHEAD" ] || fail "fork: head of $F1"
[ "$(q "SELECT head_seq FROM pic_session WHERE id = '$F2'")" = "$FAT" ] || fail "fork: head of $F2"
[ "$(q "SELECT origin FROM pic_session_origin WHERE session_id = '$F1'")" = phone ] || fail "fork: origin $(q "SELECT * FROM pic_session_origin WHERE session_id = '$F1'")"
script "$T/ph1" <<EOS
send {"type":"sessions"}
seen "session":"$DB/$F1"
seen "session":"$DB/$F2"
EOS
done_ok $PR "fork: listed"
# A fork reads as its path does (#124): a sync of it shows the entries it shares with the
# conversation it came from and marks its head, with earlier requests to page back to; a fetch
# pages back over them; pic attach shows them too.
script "$T/ph1" <<EOS
send {"type":"sync","session":"$DB/$F2","seq":-1}
expect "text":"first question"
expect {"type":"sync","session":"$DB/$F2","seq":$FAT,
send {"type":"sync","session":"$DB/$F1","seq":-1}
expect {"type":"sync","session":"$DB/$F1","seq":$FHEAD,
send {"type":"fetch","session":"$DB/$F1","key":"k-fork-fetch-00001","payload":{"before":$FHEAD,"limit":200}}
expect "key":"k-fork-fetch-00001","payload":{"done":true,"more":false}}
EOS
done_ok $PR "fork: followed"
grep -F '"key":"k-fork-fetch-00001"' "$T/ph1.run" | grep -qF '"text":"first question"' || fail "fork: the fetch did not page back over the shared entries: $(grep -F k-fork-fetch "$T/ph1.run" | cut -c1-200)"
grep -F "{\"type\":\"sync\",\"session\":\"$DB/$F1\",\"seq\":$FHEAD," "$T/ph1.run" | grep -qF '"earlier":' || fail "fork: the mark has no earlier: $(grep -F "$F1" "$T/ph1.run" | tail -2)"
"$PIC" --db "$DB" attach --session "$F2" --no-follow > "$T/fattach.out" 2> "$T/fattach.err" || fail "fork: attach: $(cat "$T/fattach.err")"
grep -qF '"text":"first question"' "$T/fattach.out" || fail "fork: pic attach shows nothing of the fork: $(head -c 300 "$T/fattach.out")"
grep -F '"type":"agent_start"' "$T/fattach.out" | grep -qF "\"conversation\":\"$F2\"" || fail "fork: a shared request is not named as the fork's: $(grep -F agent_start "$T/fattach.out" | head -2)"
grep -F '"type":"agent_start"' "$T/fattach.out" | grep -qF "\"conversation\":\"$SID\"" && fail "fork: a shared request is named as the source's"
# A fork with a request of its own reads its shared entries, then its own; a fork of it reads both.
script "$T/ph1" <<EOS
cmd k-fork-own-000001 {"type":"command","session":"$DB/$F2","key":"k-fork-own-000001","payload":{"type":"prompt","message":"in the fork"}}
expect "command":"prompt","success":true
EOS
done_ok $PR "fork: its own request"
until_sql "SELECT status || ' ' || coalesce(error, '') FROM pic_submission WHERE request_key LIKE 'rc:%:k-fork-own-000001'" 'answered '
script "$T/ph1" <<EOS
cmd k-fork-00000000008 {"type":"command","session":"$DB/$F2","key":"k-fork-00000000008","payload":{"type":"fork_session"}}
expect "command":"fork_session","success":true,"data":{"session":"$DB/
EOS
done_ok $PR "fork: a fork of a fork"
F3=$(sed -n 's/.*"key":"k-fork-00000000008".*"data":{"session":"[^"]*\/\([0-9a-f]*\)".*/\1/p' "$T/ph1.run" | head -1)
F2HEAD=$(q "SELECT head_seq FROM pic_session WHERE id = '$F2'")
[ "$(q "SELECT head_seq FROM pic_session WHERE id = '$F3'")" = "$F2HEAD" ] || fail "fork of a fork: head"
for f in "$F2" "$F3"; do
    script "$T/ph1" <<EOS
send {"type":"sync","session":"$DB/$f","seq":0}
expect "text":"first question"
expect "text":"in the fork"
expect {"type":"sync","session":"$DB/$f","seq":$F2HEAD,
EOS
    done_ok $PR "fork: $f followed whole"
done
# A fork of a fork is titled by the first prompt on its path until it has a name or a prompt of its
# own: the source's first, whether the fork between has requests of its own (F3, of F2) or none (F4, of F1).
script "$T/ph1" <<EOS
cmd k-fork-00000000009 {"type":"command","session":"$DB/$F1","key":"k-fork-00000000009","payload":{"type":"fork_session"}}
expect "key":"k-fork-00000000009","payload":{"id":null,"type":"response","command":"fork_session","success":true
EOS
done_ok $PR "fork: a fork of a fork with nothing of its own"
F4=$(sed -n 's/.*"key":"k-fork-00000000009".*"data":{"session":"[^"]*\/\([0-9a-f]*\)".*/\1/p' "$T/ph1.run" | head -1)
script "$T/ph1" <<EOS
send {"type":"sessions","payload":{"workspace":"$DB"}}
expect "session":"$DB/$F4"
EOS
done_ok $PR "fork: titles"
grep -F '{"type":"sessions","payload":{"workspace":"'"$DB"'"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/ftitles.json"
ftitle() { "$SQLITE3" :memory: "SELECT coalesce(json_extract(value, '\$.title'), '') FROM json_each(json(readfile('$T/ftitles.json')), '\$.payload.sessions') WHERE json_extract(value, '\$.session') = '$DB/$1'"; }
[ "$(ftitle "$F3")" = 'first question' ] || fail "fork: a fork of a fork with requests between: title [$(ftitle "$F3")]"
[ "$(ftitle "$F4")" = 'first question' ] || fail "fork: a fork of a fork: title [$(ftitle "$F4")]"
[ "$(ftitle "$F2")" = 'in the fork' ] || fail "fork: a fork with its own prompt: title [$(ftitle "$F2")]"
hold
HSUB=$(q "SELECT max(id) FROM pic_submission WHERE session_id = '$SID'")
HUSER=$(q "SELECT min(seq) FROM pic_entry WHERE submission_id = $HSUB")
# its first command's result ends a turn: only its request still running keeps it from being the end
HTOOL=$(q "SELECT max(seq) FROM pic_entry WHERE submission_id = $HSUB AND kind = 'tool_result'")
[ -n "$HTOOL" ] || fail "fork: the held request has no result yet: $(q "SELECT seq, kind FROM pic_entry WHERE submission_id = $HSUB")"
# pic fork at the terminal skips the running request as the phone does: a fork never shares one
FC=$(pic fork "$SID" 2> "$T/fcli.err") || fail "fork: pic fork while running: $(cat "$T/fcli.err")"
[ "$(q "SELECT head_seq FROM pic_session WHERE id = '$FC'")" = "$FWANT" ] || fail "fork: pic fork took the running request: head $(q "SELECT head_seq FROM pic_session WHERE id = '$FC'"), not $FWANT"
"$PIC" --db "$DB" attach --session "$FC" --no-follow > "$T/fcattach.out" 2> "$T/fcattach.err" || fail "fork: attach: $(cat "$T/fcattach.err")"
HKEY=$(q "SELECT request_key FROM pic_submission WHERE id = $HSUB")
grep -qF "\"request\":\"$HKEY\"" "$T/fcattach.out" && fail "fork: attach shows the source's running request: $(grep -F "$HKEY" "$T/fcattach.out" | head -2)"
grep -qF '"type":"agent_start"' "$T/fcattach.out" || fail "fork: attach shows nothing: $(head -c 200 "$T/fcattach.out")"
if pic fork "$SID" --at "$HTOOL" > /dev/null 2> "$T/fcli2.err"; then fail "fork: pic fork --at an entry of the running request"; fi
grep -qF "entry $HTOOL is in the request still running" "$T/fcli2.err" || fail "fork: pic fork --at: $(cat "$T/fcli2.err")"
script "$T/ph1" <<EOS
cmd k-fork-00000000005 {"type":"command","session":"$SESS","key":"k-fork-00000000005","payload":{"type":"fork_session"}}
expect "command":"fork_session","success":true,"data":{"session":"$DB/
cmd k-fork-00000000006 {"type":"command","session":"$SESS","key":"k-fork-00000000006","payload":{"type":"fork_session","at":$HUSER}}
expect "command":"fork_session","success":false,"error":"entry $HUSER is in the request still running: fork from an earlier entry, or once it ends"
cmd k-fork-00000000007 {"type":"command","session":"$SESS","key":"k-fork-00000000007","payload":{"type":"fork_session","at":$HTOOL}}
expect "command":"fork_session","success":false,"error":"entry $HTOOL is in the request still running: fork from an earlier entry, or once it ends"
cmd k-fork-abort-00001 {"type":"command","session":"$SESS","key":"k-fork-abort-00001","payload":{"type":"abort"}}
expect "key":"k-fork-abort-00001","payload":{"type":"response","command":"abort","success":true
EOS
done_ok $PR "fork: running"
gone $HP
F5=$(sed -n 's/.*"key":"k-fork-00000000005".*"data":{"session":"[^"]*\/\([0-9a-f]*\)".*/\1/p' "$T/ph1.run" | head -1)
[ "$(q "SELECT head_seq FROM pic_session WHERE id = '$F5'")" = "$FWANT" ] ||
    fail "fork: while running: head $(q "SELECT head_seq FROM pic_session WHERE id = '$F5'"), not $FWANT ($(q "SELECT seq, submission_id, kind FROM pic_entry ORDER BY seq DESC LIMIT 6"))"
"$PIC" --db "$DB" check > /dev/null || fail "fork: integrity"
printf 'PASS: the phone forks a conversation at its end or at an entry, once per key, and while a request runs\n'

# Two phones at once: each has its own session, its own followed conversation and its own answers.
script "$T/ph4" <<EOS
send {"type":"sync","session":"$SESS","seq":-1}
expect "running":false
send {"type":"ping"}
expect {"type":"pong"}
mark go-two
waitfor $T/ph1/go-one
EOS
P4=$PR
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "type":"sessions"
mark go-one
waitfor $T/ph4/go-two
EOS
done_ok $PR "two phones: one"
done_ok $P4 "two phones: four"
grep -qF '"type":"sync"' "$T/ph1.run" && fail "two phones: a mark reached the phone that follows nothing"
grep -qF '"type":"sync"' "$T/ph4.run" || fail "two phones: no mark: $(cat "$T/ph4.run")"
printf 'PASS: two phones at once, each with its own session and conversation\n'

# Mid-follow the relay ends every stream and pic remote is killed: started again, the phone's next
# session catches up from its cursor with no event twice and none missed.
hold
script "$T/ph1" <<EOS
send {"type":"sync","session":"$SESS","seq":-1}
expect "running":true
mark go-cut
waitfor at-cut
newsession
expect "type":"agent_end"
expect "running":false
EOS
i=0; until [ -e "$T/ph1/go-cut" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "cut: $(cat "$T/ph1.run")"; sleep 0.05; done
ctl cut
kill -9 "$RP"
gone "$RP"
touch "$WS/release"
gone $HP
remote
touch "$T/ph1/at-cut"
done_ok $PR "cut"
dups=$(grep -o '"seq":[0-9]*,"payload":{"type":"message_end"' "$T/ph1.run" | sort | uniq -d)
[ -z "$dups" ] || fail "cut: events twice: $dups"
grep -qF '"text":"Hello, \"world\"' "$T/ph1.run" || fail "cut: the reply was missed: $(cat "$T/ph1.run")"
printf 'PASS: a broken stream and a new session: caught up from the cursor, nothing twice or missed\n'

# pic remote killed at the inbox's commit, before and after it: the phone repeats the command until
# it is answered, and it is one row either way.
for at in 1 2; do
    hold
    kill "$RP"
    gone "$RP"
    PIC_CRASH_AT=inbox_accept:$at "$PIC" remote > "$T/crash$at.out" 2> "$T/crash$at.err" &
    RP=$!
    bg $RP
    await "$T/crash$at.out" 'pic remote: connected'
    script "$T/ph1" <<EOS
cmd k-crash-00000000$at {"type":"command","session":"$SESS","key":"k-crash-00000000$at","payload":{"type":"follow_up","message":"crash $at"}}
expect {"type":"ack","key":"k-crash-00000000$at"
EOS
    PC=$PR
    gone "$RP"
    [ "$rc" = 77 ] || fail "crash $at: exit $rc: $(cat "$T/crash$at.err")"
    [ "$(q "SELECT count(*) FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-crash-00000000$at'")" = $((at - 1)) ] ||
        fail "crash $at: rows before the retry"
    remote
    done_ok $PC "crash $at"
    [ "$(q "SELECT count(*) FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-crash-00000000$at'")" = 1 ] || fail "crash $at: rows"
    touch "$WS/release"
    gone $HP
    until_sql "SELECT state FROM pic_inbox WHERE msg_key LIKE 'rc:%:k-crash-00000000$at'" delivered
done
"$PIC" --db "$DB" check > /dev/null || fail "crash: integrity"
printf 'PASS: pic remote killed before or after a command'"'"'s commit: the phone'"'"'s retry makes it one row\n'

# pic remote status: running, connected, the phones counted without the passphrase.
env -u PIC_TEST_PASSPHRASE "$PIC" remote status > "$T/status.out" 2>&1 || fail "status: $(cat "$T/status.out")"
grep -qE "pic remote is running \(pid $RP\): connected to $BASE, stream open since [0-9]{2}:[0-9]{2}:[0-9]{2}, 0 recycles, last heard from it [0-9]+ s ago, (last record [0-9]+ s ago|no record yet); 2 phones paired" "$T/status.out" ||
    fail "status: $(cat "$T/status.out")"
env -u PIC_TEST_PASSPHRASE "$PIC" remote status --json > "$T/status.json"
grep -qF '"running":true' "$T/status.json" && grep -qF '"state":"connected"' "$T/status.json" && grep -qF '"devices":2' "$T/status.json" ||
    fail "status --json: $(cat "$T/status.json")"
printf 'PASS: pic remote status says it runs, connected, with the phones paired\n'

# A newer pic installed over a running pic remote: status says it is older, pic remote restart
# starts the new one in its place (the same pid), and on its own it does so once the file has kept
# still and nothing is under way; a phone is served again after.
kill "$RP"
gone "$RP"
mkdir -p "$T/bin"
cp "$PIC" "$T/bin/pic"
install_new() { cp "$PIC" "$T/bin/pic.new" && mv -f "$T/bin/pic.new" "$T/bin/pic"; } # a new file, as an install makes
nr=$((nr + 1))
RO="$T/remote$nr.out"
PIC_TEST_RC_SETTLE_MS=600000 "$T/bin/pic" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
"$PIC" remote status --json > "$T/stale0.json"
grep -qF '"stale":false' "$T/stale0.json" || fail "stale: a fresh one: $(cat "$T/stale0.json")"
install_new
"$PIC" remote status --json > "$T/stale1.json"
grep -qF '"stale":true' "$T/stale1.json" || fail "stale: after the install: $(cat "$T/stale1.json")"
"$PIC" remote status > "$T/stale1.out"
grep -qF 'older pic than the one installed now: pic remote restart' "$T/stale1.out" || fail "stale: status: $(cat "$T/stale1.out")"
"$PIC" remote restart > "$T/restart.out" 2>&1 || fail "restart: $(cat "$T/restart.out")"
grep -qF 'pic remote: restarted' "$T/restart.out" || fail "restart: $(cat "$T/restart.out")"
grep -qF 'pic remote: asked to restart' "$RO" || fail "restart: what it said: $(cat "$RO")"
"$PIC" remote status --json > "$T/stale2.json"
grep -qF '"stale":false' "$T/stale2.json" && grep -qF "\"pid\":$RP," "$T/stale2.json" || fail "restart: status: $(cat "$T/stale2.json")"
kill "$RP"
gone "$RP"
nr=$((nr + 1))
RO="$T/remote$nr.out"
"$T/bin/pic" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
install_new
await "$RO" 'pic remote: a newer pic was installed; starting /'
i=0
until [ "$(grep -c 'pic remote: connected' "$RO")" -ge 2 ]; do
    i=$((i + 1))
    [ "$i" -lt $TRIES ] || fail "restart: the new one did not connect: $(cat "$RO" "$T/remote$nr.err")"
    sleep 0.05
done
"$PIC" remote status --json > "$T/stale3.json"
grep -qF "\"pid\":$RP," "$T/stale3.json" && grep -qF '"stale":false' "$T/stale3.json" || fail "restart: status: $(cat "$T/stale3.json")"
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$SESS"
EOS
done_ok $PR "after the restart"
kill "$RP"
gone "$RP"
remote
printf 'PASS: a newer pic installed over pic remote: status says it is older; it restarts itself when quiet, or on pic remote restart, and serves again\n'

# Twenty restarts in a row while other processes ask whether pic remote runs (pic remote status
# tries its lock for an instant, as /rc and every terminal's footer do all the time). A probe that
# holds the lock across the restart's exec stands in for the unlucky one, holding it 100 ms
# whenever it gets it: the new pic waits it out rather than exiting as a second one, and it is
# running after each restart, in the same process.
rm -f "$T/probe.stop"
perl -e 'use Fcntl qw(:flock); use Time::HiRes qw(sleep); until (-e $ARGV[1]) { open(my $f, ">>", $ARGV[0]) or die;
    if (flock($f, LOCK_EX | LOCK_NB)) { sleep 0.1; } close $f; sleep 0.005; }' "$HOME/.pic/remote.lock" "$T/probe.stop" &
PROBE=$!
bg $PROBE
for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    before=$(grep -c 'pic remote: connected' "$RO")
    "$PIC" remote restart > "$T/restart$k.out" 2>&1 || { touch "$T/probe.stop"; fail "restart $k: $(cat "$T/restart$k.out" "$T/remote$nr.err")"; }
    i=0
    until [ "$(grep -c 'pic remote: connected' "$RO")" -gt "$before" ]; do
        i=$((i + 1))
        kill -0 "$RP" 2> /dev/null || { touch "$T/probe.stop"; fail "restart $k: pic remote exited: $(tail -5 "$RO" "$T/remote$nr.err")"; }
        [ "$i" -lt $TRIES ] || { touch "$T/probe.stop"; fail "restart $k: not connected again: $(tail -5 "$RO")"; }
        sleep 0.05
    done
done
touch "$T/probe.stop"
gone "$PROBE"
grep -qF 'one is already running' "$RO" "$T/remote$nr.err" && fail "restarts: refused itself: $(grep -F 'already running' "$RO" "$T/remote$nr.err")"
kill -0 "$RP" 2> /dev/null || fail "restarts: pic remote is not running"
printf 'PASS: twenty restarts while status is asked all along: pic remote is running after each\n'

# A newer pic waiting to migrate a journal pic remote has open (an older pic remote: the seam
# PIC_TEST_HOLDER_SCHEMA): it lets go of the journal, the migration goes ahead instead of failing,
# and it serves the workspace again after.
kill "$RP"
gone "$RP"
nr=$((nr + 1))
RO="$T/remote$nr.out"
PIC_TEST_HOLDER_SCHEMA=18 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
cur=$(q "SELECT value FROM pic_meta WHERE key='schema_version'")
q "DROP TABLE pic_verdict; UPDATE pic_meta SET value='18' WHERE key='schema_version'"
# A phone pinging all along over a slow link keeps a post on its way to the relay at every tick:
# that holds no journal, so it does not hold up the yield.
{
    printf 'send {"type":"ping"}\nexpect {"type":"pong"}\nmark yield-go\n'
    k=0
    while [ $k -lt 300 ]; do printf 'send {"type":"ping"}\nsleep 50\n'; k=$((k + 1)); done
} > "$T/yieldping.script"
rm -f "$T/ph1/yield-go"
script "$T/ph1" < "$T/yieldping.script"
YP=$PR
i=0; until [ -e "$T/ph1/yield-go" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "yield: the phone did not start"; sleep 0.05; done
ctl "slow?500"
pic check > /dev/null 2> "$T/yield.err" || { ctl "slow?0"; fail "yield: not migrated: $(cat "$T/yield.err")"; }
ctl "slow?0"
done_ok $YP "yield: the pinging phone"
[ "$(q "SELECT value FROM pic_meta WHERE key='schema_version'")" = "$cur" ] || fail "yield: version not $cur"
await "$RO" "pic remote: let go of "
await "$RO" "pic remote: serving "
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$SESS"
EOS
done_ok $PR "after the migration"
kill "$RP"
gone "$RP"
remote
printf 'PASS: pic remote lets go of a journal a newer pic waits to migrate, and serves it again after\n'

# The relay ends every stream after a while: a clean end of one that lasted (30 s; the seam makes it
# 1 s here, and the relay ends them after 1.5 s) is a recycle, reconnected at once with no line and
# no attempt counted, and pic remote status says when the stream opened and how many recycles. A
# stream that comes back after more than 10 s is logged.
kill "$RP"
gone "$RP"
export PIC_TEST_RC_RECYCLE_MS=1000
remote
unset PIC_TEST_RC_RECYCLE_MS
ctl 'life?1500'
i=0
until "$PIC" remote status --json > "$T/recycle.json" && [ "$("$SQLITE3" :memory: "SELECT json_extract(readfile('$T/recycle.json'), '\$.recycles') >= 2")" = 1 ]; do
    i=$((i + 1)); [ "$i" -lt 300 ] || fail "recycle: $(cat "$T/recycle.json")"; sleep 0.1
done
ctl 'life?0'
grep -qF 'the stream ended' "$RO" && fail "recycle: logged: $(grep -F 'the stream ended' "$RO")"
[ "$("$SQLITE3" :memory: "SELECT json_extract(readfile('$T/recycle.json'), '\$.attempts')")" = 0 ] || fail "recycle: attempts: $(cat "$T/recycle.json")"
await "$HOME/.pic/remote.status" '"state":"connected"'
"$PIC" remote status --json | grep -qE '"streamOpenedAt":"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z"' || fail "recycle: opened: $("$PIC" remote status --json)"
"$PIC" remote status | grep -qE 'connected to .*, stream open since [0-9]{2}:[0-9]{2}:[0-9]{2}, [0-9]+ recycles, last heard from it [0-9]+ s ago, (last record [0-9]+ s ago|no record yet);' || fail "recycle: status: $("$PIC" remote status)"
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$SESS"
EOS
done_ok $PR "recycle: the phone"
ctl 'down?11000'
await "$RO" 'the stream reopened '
grep -E '^[0-9]{4}-[0-9]{2}-[0-9]{2}.*pic remote: the stream reopened [0-9.]+ s after it ended' "$RO" > /dev/null || fail "recycle: slow: $(grep -F 'reopened' "$RO")"
grep -qF 'the stream ended' "$RO" || fail "recycle: the cut stream was not logged"
kill "$RP"
gone "$RP"
remote
printf 'PASS: a stream the relay ends after it lasted is reconnected quietly and counted; a slow way back is logged\n'

# A ghost stream (keepalives, every 300 ms here, and no records, as after a relay deploy): status
# says the relay was heard just now but tells the last record apart, so it does not read as a
# stream that works.
kill "$RP"
gone "$RP"
remote
ctl "beat?300"
script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR "ghost: a ping first"
ctl deaf
i=0
until "$PIC" remote status > "$T/ghost.out" && grep -qE 'connected to .*, last heard from it [0-5] s ago, last record ([7-9]|[1-9][0-9]) s ago;' "$T/ghost.out"; do
    i=$((i + 1)); [ "$i" -lt 300 ] || fail "ghost: status: $(cat "$T/ghost.out")"; sleep 0.1
done
"$PIC" remote status --json > "$T/ghost.json"
[ "$("$SQLITE3" :memory: "SELECT json_extract(readfile('$T/ghost.json'), '\$.recordAt') < json_extract(readfile('$T/ghost.json'), '\$.heardAt')")" = 1 ] ||
    fail "ghost: json: $(cat "$T/ghost.json")"
printf 'PASS: a stream bringing keepalives and no records reads as heard but with an old last record (%s)\n' \
    "$(head -1 "$T/ghost.out" | sed 's/.*last heard/last heard/; s/;.*//')"

# The same ghost with no phone on screen to notice: once it has brought no record for
# PIC_TEST_RC_QUIET_MS, however many keepalives came, pic remote opens it again quietly, so a phone
# that comes to it afterwards is heard; it is counted as a recycle and not logged.
kill "$RP"
gone "$RP"
export PIC_TEST_RC_QUIET_MS=1500
remote
unset PIC_TEST_RC_QUIET_MS
i=0
until "$PIC" remote status > "$T/heard.out" && grep -qE 'connected to .*, last heard from it [0-9]+ s ago, no record yet;' "$T/heard.out"; do
    i=$((i + 1)); [ "$i" -lt 300 ] || fail "heard: status: $(cat "$T/heard.out")"; sleep 0.1
done
"$PIC" remote status --json | grep -qE '"heardAt":"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z"' || fail "heard: json: $("$PIC" remote status --json)"
ctl deaf
script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR "deaf, no phone on screen"
grep -qF 'the stream ended' "$RO" && fail "deaf, no phone: logged: $(grep -F 'the stream ended' "$RO")"
ctl "beat?15000"
printf 'PASS: a stream that brings keepalives and no records is reopened quietly with no phone on screen\n'

# A path that dies both ways at once (pic's stream brings nothing more, not even a keepalive, and
# a post gets no answer): the failed post ends the stream's read at once, so the next ping is heard
# in seconds rather than after the 45 s idle timeout.
kill "$RP"
gone "$RP"
remote
ctl lost
script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
mark go-lost
send {"type":"ping"}
expect {"type":"pong"}
EOS
i=0; until [ -e "$T/ph1/go-lost" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "lost: $(cat "$T/ph1.run")"; sleep 0.05; done
t0=$(date +%s)
done_ok $PR "lost: a ping after a lost post"
t1=$(date +%s)
[ $((t1 - t0)) -lt 15 ] || fail "lost: the second ping took $((t1 - t0)) s"
grep -qF 'a post to the relay got no answer; reconnecting' "$RO" || fail "lost: no line: $(cat "$RO")"
grep -qF 'the stream ended (asked to reconnect)' "$RO" || fail "lost: the stream was not reopened: $(cat "$RO")"
kill "$RP"
gone "$RP"
remote
printf 'PASS: a post with no answer reopens a dead stream at once: the next ping answered in %d s\n' "$((t1 - t0))"

# A workspace an older pic last used and no pic has open: pic remote updates its journal itself when
# it starts, and serves it, with nothing for the phone to press.
kill "$RP"
gone "$RP"
q "DROP TABLE pic_verdict; UPDATE pic_meta SET value='18' WHERE key='schema_version'"
remote
WSR=$(cd "$WS" && pwd -P)
await "$RO" "pic remote: updated $DB"
[ "$(q "SELECT value FROM pic_meta WHERE key='schema_version'")" = "$cur" ] || fail "update at start: version not $cur"
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$SESS"
EOS
done_ok $PR "update at start"
grep -F '"unavailable":' "$T/ph1.run" | tail -1 | grep -qF '"unavailable":[]' || fail "update at start: still unavailable"
printf 'PASS: pic remote updates a journal an older pic last used when it starts, with no one asking\n'

# One an older pic has open (it holds the journal lock, and says nothing of itself): listed with a
# plain reason and no fix; that pic is never stopped, and the journal is not touched under it. When
# it lets go, pic remote updates the journal and serves it again; a phone's repair, which an older
# page may still send, then answers that it is done.
kill "$RP"
gone "$RP"
q "DROP TABLE pic_verdict; UPDATE pic_meta SET value='18' WHERE key='schema_version'"
rm -f "$T/held" "$T/release"
perl -e 'use Fcntl qw(:flock); open(my $f, ">>", $ARGV[0]) or die; flock($f, LOCK_SH) or die; open(my $g, ">", $ARGV[1]); close $g; sleep 1 while !-e $ARGV[2]' \
    "$DB.pic-lock" "$T/held" "$T/release" &
older=$!
bg $older
i=0
while [ ! -e "$T/held" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "held: the older pic did not start"; sleep 0.05; done
remote
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect {"workspace":"$WSR","reason":"open in an older pic; it updates when that pic closes","name":"$(basename "$WS")"}
send {"type":"repair","key":"k-repair-00000001","payload":{"workspace":"$T/nowhere"}}
expect {"type":"error","key":"k-repair-00000001","payload":{"code":"no_session"
send {"type":"repair","key":"k-repair-00000002","payload":{"workspace":"$WSR"}}
expect {"type":"repair","key":"k-repair-00000002","payload":{"workspace":"$WSR","ok":false,"message":"open in an older pic; it updates when that pic closes"}}
EOS
done_ok $PR "held by an older pic"
grep -qF '"fix"' "$T/ph1.run" && fail "held: a fix was offered: $(grep -F '"fix"' "$T/ph1.run")"
sleep 2
kill -0 "$older" 2>/dev/null || fail "held: the older pic was stopped"
[ "$(q "SELECT value FROM pic_meta WHERE key='schema_version'")" = 18 ] || fail "held: the journal was changed under the older pic"
script "$T/ph1" <<EOS
send {"type":"sessions"}
seen "reason":"open in an older pic; it updates when that pic closes"
mark listed-held
expect "session":"$SESS"
send {"type":"repair","key":"k-repair-00000003","payload":{"workspace":"$WSR"}}
expect {"type":"repair","key":"k-repair-00000003","payload":{"workspace":"$WSR","ok":true,"message":"
EOS
i=0
while [ ! -e "$T/ph1/listed-held" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "held: the phone did not list it"; sleep 0.05; done
touch "$T/release"
gone "$older"
done_ok $PR "the older pic closed"
await "$RO" "pic remote: updated $DB"
[ "$(q "SELECT value FROM pic_meta WHERE key='schema_version'")" = "$cur" ] || fail "held: version not $cur after the older pic closed"
printf 'PASS: an older pic holding a journal is left alone; the phone reads why in plain words, with no fix; pic remote updates it once that pic closes\n'

# A new conversation from the phone: every workspace is listed, even one with no conversation, and
# a prompt to +W starts one there; its key again names the same conversation and starts nothing.
SAVE_DB=$DB SAVE_WS=$WS SAVE_LOG=$LOG SAVE_SPID=$spid SAVE_MODELS=$PIC_MODELS_FILE
spid=
serve "sse:$S/text.sse" "sse:$S/text.sse"
pic ask 'another workspace' > /dev/null 2> "$T/ask2.err" || fail "ask: $(cat "$T/ask2.err")"
W2=$DB
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "workspaces":[{"id":"$W2","workspace":"
seen "unavailable":[
cmd k-newconv-00000001 {"type":"command","session":"+$W2","key":"k-newconv-00000001","payload":{"type":"prompt","message":"a new one"}}
expect "key":"k-newconv-00000001","session":"$W2/
send {"type":"command","session":"+$W2","key":"k-newconv-00000001","payload":{"type":"prompt","message":"a new one"}}
expect "key":"k-newconv-00000001","session":"$W2/
send {"type":"command","session":"+$T/nowhere","key":"k-newconv-00000002","payload":{"type":"prompt","message":"x"}}
expect "no such workspace"
send {"type":"sessions","payload":{"workspace":"$W2"}}
expect {"type":"sessions","payload":{"workspace":"$W2","sessions":[{"session":"$W2/
send {"type":"sessions","payload":{"workspace":"$T/nowhere"}}
expect "no such workspace"
EOS
done_ok $PR "new conversation"
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-newconv-00000001'" answered
[ "$(q "SELECT count(*) FROM pic_session")" = 2 ] || fail "new conversation: sessions: $(q 'SELECT id FROM pic_session')"
NEW=$(q "SELECT session_id FROM pic_submission WHERE request_key LIKE 'rc:%:k-newconv-00000001'")
named=$(grep -F '"key":"k-newconv-00000001"' "$T/ph1.run" | grep -o "\"session\":\"$W2/[a-z0-9]*\"" | sort -u)
[ "$named" = "\"session\":\"$W2/$NEW\"" ] || fail "new conversation: the responses name $named, not $NEW"
[ "$(q "SELECT count(*) FROM pic_submission WHERE request_key LIKE 'rc:%'")" = 1 ] || fail "new conversation: two requests"
[ "$(q "SELECT origin FROM pic_session_origin WHERE session_id = '$NEW'")" = phone ] || fail "new conversation: origin $(q "SELECT origin FROM pic_session_origin WHERE session_id = '$NEW'")"
printf 'PASS: a phone starts a new conversation in any workspace pic knows; its key again starts nothing; one workspace is listed on its own\n'

# A phone's prompt naming a skill or a prompt template reaches the model expanded, as pic ask
# expands it: in a conversation it continues and in one it starts, and the journal keeps the
# expanded text. An unknown /name is sent as typed, as Pi's.
W2_DB=$DB W2_WS=$WS W2_LOG=$LOG W2_MODELS=$PIC_MODELS_FILE W2_SPID=$spid
spid=
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
cp "$T/models1.json" "$T/models1.keep" # the file pic remote's runs read: this server, for now
cp "$PIC_MODELS_FILE" "$T/models1.json"
mkdir -p "$HOME/.pic/skills/bellard" "$HOME/.pic/prompts"
printf -- '---\nname: bellard\ndescription: Small and exact\n---\n\n# Bellard\nKeep it small.\n' > "$HOME/.pic/skills/bellard/SKILL.md"
printf -- '---\ndescription: Review a change\n---\nReview $1 with care.\n' > "$HOME/.pic/prompts/review.md"
pic ask 'skills here' > /dev/null 2> "$T/ask4.err" || fail "ask: $(cat "$T/ask4.err")"
W4=$DB
SESSK="$DB/$(q "SELECT id FROM pic_session")"
sleep 1.5 # pic remote reads the registry again within a second of a change
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "id":"$W4"
send {"type":"sync","session":"$SESSK","seq":-1}
expect "running":false
cmd k-skill-0000000001 {"type":"command","session":"$SESSK","key":"k-skill-0000000001","payload":{"type":"prompt","message":"/skill:bellard check this"}}
expect "command":"prompt","success":true
seen :k-skill-0000000001","status":"answered"
cmd k-skill-0000000002 {"type":"command","session":"+$W4","key":"k-skill-0000000002","payload":{"type":"prompt","message":"/review the diff"}}
expect "key":"k-skill-0000000002","session":"$W4/
EOS
done_ok $PR "skill"
# The / menu's list (#125): get_commands, answered as pic --mode rpc answers it, for a conversation
# and for a workspace before one is made there: the person's and that workspace's (not another's,
# and not an untrusted project's), each name, description and hint without control characters and
# cut at 200 bytes on a character, with an ellipsis; nothing is made.
mkdir -p "$W2_WS/.pic/prompts" "$WS/.pic/prompts"
printf -- '---\ndescription: From elsewhere\n---\nElsewhere.\n' > "$W2_WS/.pic/prompts/elsewhere.md"
printf -- '---\ndescription: Not trusted\n---\nNo.\n' > "$WS/.pic/prompts/untrusted.md"
"$PIC" --workspace "$W2_WS" trust yes > /dev/null 2>&1 || fail "commands: trusting another workspace"
"$PIC" --workspace "$WS" trust no > /dev/null 2>&1 || fail "commands: not trusting this one"
lpad=$(i=0; while [ $i -lt 300 ]; do printf 'é'; i=$((i + 1)); done)
printf -- '---\ndescription: a\007b\033]0;x\007c\342\200\256%s\n---\nLong.\n' "$lpad" > "$HOME/.pic/prompts/long.md"
LWANT="ab]0;xc$(printf '%s' "$lpad" | head -c 190)…"
script "$T/ph1" <<EOS
cmd k-commands-000001 {"type":"command","session":"$SESSK","key":"k-commands-000001","payload":{"type":"get_commands"}}
expect "key":"k-commands-000001","payload":{"type":"response","command":"get_commands","success":true,"data":{"commands":[
seen {"name":"review","description":"Review a change","source":"prompt"
seen {"name":"skill:bellard","description":"Small and exact","source":"skill"
cmd k-commands-000002 {"type":"command","session":"+$W4","key":"k-commands-000002","payload":{"type":"get_commands"}}
expect "key":"k-commands-000002","payload":{"type":"response","command":"get_commands","success":true,"data":{"commands":[
EOS
done_ok $PR "commands"
grep -F '"key":"k-commands-000002"' "$T/ph1.run" | grep -qF '"name":"skill:bellard"' || fail "commands: +W: $(grep -F k-commands-000002 "$T/ph1.run" | cut -c1-300)"
grep -F '"key":"k-commands-000001"' "$T/ph1.run" | sed 's/^<- //' > "$T/commands.json"
cq() { # WHAT [WHERE]: of the commands the phone got
    "$SQLITE3" :memory: "SELECT $1 FROM json_each(json(readfile('$T/commands.json')), '\$.payload.data.commands') ${2:+WHERE $2}"
}
[ "$(cq "count(*)" | head -1)" -ge 3 ] || fail "commands: $(cut -c1-300 "$T/commands.json")"
[ "$(cq "json_extract(value, '\$.description')" "json_extract(value, '\$.name') = 'long'")" = "$LWANT" ] ||
    fail "commands: the long description: $(cq "json_extract(value, '\$.description')" "json_extract(value, '\$.name') = 'long'")"
[ "$(cq "max(length(CAST(json_extract(value, '\$.description') AS BLOB)))")" -le 200 ] || fail "commands: a description over 200 bytes"
grep -qF 'elsewhere' "$T/commands.json" && fail "commands: another workspace's command"
grep -qF 'untrusted' "$T/commands.json" && fail "commands: an untrusted project's command"
grep -qF '\u001b' "$T/commands.json" && fail "commands: a control character reached the phone"
[ -e "$WS/.pic/journal.sqlite" ] && fail "commands: +W made a journal"
rm -rf "$W2_WS/.pic/prompts" "$WS/.pic/prompts" "$HOME/.pic/prompts/long.md"
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-skill-0000000002'" answered
grep -qF "<skill name=\\\"bellard\\\" location=\\\"$HOME/.pic/skills/bellard/SKILL.md\\\">\\nReferences are relative to $HOME/.pic/skills/bellard.\\n\\n# Bellard\\nKeep it small.\\n</skill>\\n\\ncheck this" "$LOG/2.req" ||
    fail "skill: the model got $(grep -o '"messages".*' "$LOG/2.req" | cut -c1-300)"
grep -qF '/skill:bellard' "$LOG/2.req" && fail "skill: the command reached the model as typed"
grep -qF 'Review the with care.' "$LOG/3.req" || fail "template: the model got $(grep -o '"messages".*' "$LOG/3.req" | cut -c1-300)"
[ "$(q "SELECT count(*) FROM pic_entry WHERE kind = 'user' AND body LIKE '<skill name=\"bellard\"%check this'")" = 1 ] ||
    fail "skill: the journal does not keep the expanded text: $(q "SELECT body FROM pic_entry WHERE kind = 'user'")"
script "$T/ph1" <<EOS
send {"type":"sync","session":"$SESSK","seq":-1}
expect "running":false
cmd k-skill-0000000003 {"type":"command","session":"$SESSK","key":"k-skill-0000000003","payload":{"type":"prompt","message":"/nosuch x"}}
expect "command":"prompt","success":true
seen :k-skill-0000000003","status":"answered"
EOS
done_ok $PR "unknown template"
grep -qF '"/nosuch x"' "$LOG/4.req" || fail "unknown: the model got $(grep -o '"messages".*' "$LOG/4.req" | cut -c1-300)"
rm -rf "$HOME/.pic/skills/bellard" "$HOME/.pic/prompts/review.md"
mv -f "$T/models1.keep" "$T/models1.json"
kill "$spid" 2> /dev/null
DB=$W2_DB WS=$W2_WS LOG=$W2_LOG PIC_MODELS_FILE=$W2_MODELS spid=$W2_SPID
printf 'PASS: a phone prompt naming a skill or a template reaches the model expanded, in a conversation and a new one\n'

# A phone starts a conversation in a folder pic has not run in yet, among the immediate subfolders
# of remote.folders (unset: the folders holding the workspaces pic knows, never the home folder or
# above it, nor a temporary one), and its journal is made then, as running pic there makes it. A
# hidden folder, a link out of the folder, a path through .. and anything else are never offered
# and never made; a folder that becomes a workspace is listed as one.
W5_DB=$DB W5_WS=$WS W5_LOG=$LOG W5_MODELS=$PIC_MODELS_FILE W5_SPID=$spid
spid=
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
sed 's/"models":\[{"id":"m"}\]/"models":[{"id":"m"},{"id":"m2","reasoning":true}]/' "$PIC_MODELS_FILE" > "$T/models-f.json"
export PIC_MODELS_FILE="$T/models-f.json"
cp "$T/models1.json" "$T/models1.keep" # the file pic remote's runs read: this server, for now
cp "$PIC_MODELS_FILE" "$T/models1.json"
RT=$(cd "$T" && pwd -P)
mkdir -p "$T/proj/alpha" "$T/proj/beta" "$T/proj/.hidden" "$T/outside" "$T/other/gamma"
ln -s "$T/outside" "$T/proj/away"
ln -s "$T/proj/beta" "$T/proj/beta-too"
"$PIC" --workspace "$T/proj/alpha" check > /dev/null 2>&1 || fail "folders: check in alpha"
"$PIC" settings defaultModel fake/m > /dev/null # a new journal's first request: no conversation to take a model from
sleep 1.5 # pic remote reads the registry again within a second of a change
folders() { # NAME: the folders of the last sessions the phone got, one id a line, in NAME.ids
    grep -F '"folders":[' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/$1.json"
    "$SQLITE3" :memory: "SELECT json_extract(value, '\$.id') || ' ' || json_extract(value, '\$.name') || ' ' ||
        json_extract(value, '\$.root') FROM json_each(json(readfile('$T/$1.json')), '\$.payload.folders')" > "$T/$1.ids"
}
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "folders":[
EOS
done_ok $PR "folders"
folders fl1
grep -qxF "$RT/proj/beta beta $RT/proj" "$T/fl1.ids" || fail "folders: beta not offered: $(cat "$T/fl1.ids")"
[ "$(grep -c "^$RT/proj/" "$T/fl1.ids")" = 1 ] || fail "folders: more than beta under proj: $(cat "$T/fl1.ids")"
grep -qF "$RT/outside" "$T/fl1.ids" && fail "folders: a link out offered: $(cat "$T/fl1.ids")"
grep -q "^$RT/[^/ ]* " "$T/fl1.ids" && fail "folders: the home folder's own folder offered: $(cat "$T/fl1.ids")"
# Before anything is made there (#123): a folder's models, levels and keys, with the model a new
# conversation there starts on (the saved default: the folder has no request to take one from); a
# choice that is not one is refused, and no journal is made.
script "$T/ph1" <<EOS
cmd k-choice-models-01 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-models-01","payload":{"type":"get_available_models"}}
expect "key":"k-choice-models-01","payload":{"type":"response","command":"get_available_models","success":true,"data":{"models":[
seen "model":{"id":"m","name":"m","api":"anthropic-messages","provider":"fake"
seen "thinkingLevel":null,"missing":[
cmd k-choice-levels-01 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-levels-01","payload":{"type":"get_available_thinking_levels"}}
expect "command":"get_available_thinking_levels","success":true,"data":{"levels":["off"],"model":{"provider":"fake","id":"m"}}
cmd k-choice-levels-02 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-levels-02","payload":{"type":"get_available_thinking_levels","provider":"fake","modelId":"m2"}}
expect "key":"k-choice-levels-02","payload":{"id":null,"type":"response","command":"get_available_thinking_levels","success":true,"data":{"levels":["off",
cmd k-choice-levels-03 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-levels-03","payload":{"type":"get_available_thinking_levels","provider":"fake","modelId":"nope"}}
expect "key":"k-choice-levels-03","payload":{"type":"response","command":"get_available_thinking_levels","success":false,"error":"Model not found: fake/nope"}
cmd k-choice-levels-04 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-levels-04","payload":{"type":"get_available_thinking_levels","provider":"fake"}}
expect {"type":"error","key":"k-choice-levels-04","payload":{"code":"bad_command","message":"provider and modelId must be strings"}}
cmd k-choice-creds-001 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-creds-001","payload":{"type":"get_credentials"}}
expect "command":"get_credentials","success":true,"data":{"credentials":[
cmd k-choice-stats-001 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-stats-001","payload":{"type":"get_session_stats"}}
expect {"type":"error","key":"k-choice-stats-001","payload":{"code":"bad_command"
cmd k-choice-bad-00001 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-bad-00001","payload":{"type":"prompt","message":"x","provider":"fake","modelId":"nope"}}
expect "key":"k-choice-bad-00001","payload":{"type":"response","command":"prompt","success":false,"error":"Model not found: fake/nope"}
cmd k-choice-bad-00002 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-bad-00002","payload":{"type":"prompt","message":"x","thinkingLevel":"loud"}}
expect "error":"Invalid thinking level: loud
cmd k-choice-bad-00006 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-bad-00006","payload":{"type":"prompt","message":"x","thinkingLevel":"low"}}
expect "error":"thinking level low is not supported by fake/m (supported: off)"
cmd k-choice-bad-00003 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-bad-00003","payload":{"type":"prompt","message":"x","provider":"fake","modelId":"m","credential":"nosuch"}}
expect "error":"fake has no key named \"nosuch\""
cmd k-choice-bad-00004 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-bad-00004","payload":{"type":"prompt","message":"x","credential":"env"}}
expect {"type":"error","key":"k-choice-bad-00004","payload":{"code":"bad_command","message":"a credential is chosen with its model: send provider and modelId with it"}}
cmd k-choice-bad-00005 {"type":"command","session":"+$RT/proj/beta","key":"k-choice-bad-00005","payload":{"type":"prompt","message":"x","provider":"fake"}}
expect {"type":"error","key":"k-choice-bad-00005","payload":{"code":"bad_command","message":"provider and modelId must be strings"}}
EOS
done_ok $PR "choices for a folder"
grep -F '"key":"k-choice-levels-02"' "$T/ph1.run" | grep -F '"high"' | grep -qF '"model":{"provider":"fake","id":"m2"}' || fail "choices: m2's levels: $(grep -F k-choice-levels-02 "$T/ph1.run" | cut -c1-300)"
[ -e "$RT/proj/beta/.pic" ] && fail "choices: a refused choice made beta's journal"
script "$T/ph1" <<EOS
send {"type":"command","session":"+$RT/proj/../outside","key":"k-folder-00000001","payload":{"type":"prompt","message":"x"}}
expect {"type":"error","key":"k-folder-00000001","payload":{"code":"no_session"
send {"type":"command","session":"+$RT/outside","key":"k-folder-00000002","payload":{"type":"prompt","message":"x"}}
expect {"type":"error","key":"k-folder-00000002","payload":{"code":"no_session"
send {"type":"command","session":"+$RT/proj/away","key":"k-folder-00000003","payload":{"type":"prompt","message":"x"}}
expect {"type":"error","key":"k-folder-00000003","payload":{"code":"no_session"
send {"type":"command","session":"+$RT/proj/.hidden","key":"k-folder-00000004","payload":{"type":"prompt","message":"x"}}
expect {"type":"error","key":"k-folder-00000004","payload":{"code":"no_session"
cmd k-folder-00000005 {"type":"command","session":"+$RT/proj/beta","key":"k-folder-00000005","payload":{"type":"prompt","message":"in a new folder"}}
expect "key":"k-folder-00000005","session":"$RT/proj/beta/.pic/journal.sqlite/
EOS
done_ok $PR "a new folder"
BJ="$RT/proj/beta/.pic/journal.sqlite"
for d in "$RT/outside" "$RT/proj/away" "$RT/proj/.hidden"; do [ -e "$d/.pic" ] && fail "folders: made $d/.pic"; done
i=0
until [ "$("$SQLITE3" -cmd ".timeout 10000" "$BJ" "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-folder-00000005'" 2> /dev/null)" = answered ]; do
    i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "folders: the request in beta: $("$SQLITE3" "$BJ" 'SELECT status, error FROM pic_submission' 2>&1)"; sleep 0.05
done
[ "$(cat "$RT/proj/beta/.pic/.gitignore")" = '*' ] || fail "folders: beta's .pic does not ignore itself"
[ "$(uq "SELECT count(*) FROM picu_workspace WHERE path = '$RT/proj/beta'")" = 1 ] || fail "folders: beta is not registered"
sleep 1.5
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "folders":[
send {"type":"command","session":"+$RT/proj/beta","key":"k-folder-00000005","payload":{"type":"prompt","message":"in a new folder"}}
expect "key":"k-folder-00000005","session":"$RT/proj/beta/.pic/journal.sqlite/
EOS
done_ok $PR "folders again"
[ "$("$SQLITE3" -cmd ".timeout 10000" "$BJ" "SELECT count(*) FROM pic_submission")" = 1 ] || fail "folders: the key again started another request"
grep -F '"folders":[' "$T/ph1.run" | tail -1 | grep -qF "\"id\":\"$BJ\",\"workspace\":\"$RT/proj/beta\"" ||
    fail "folders: beta is not a workspace now: $(grep -F '"folders":[' "$T/ph1.run" | tail -1)"
folders fl2
grep -qF "$RT/proj/beta" "$T/fl2.ids" && fail "folders: beta is still a folder: $(cat "$T/fl2.ids")"
# A new conversation in a workspace on the phone's choice (#123): the workspace's models say what one
# starts on (its last request's model); the prompt's model, level and key are its first request's,
# and its key again, even with another choice, starts nothing more. The key is an extra one of the
# provider's while the provider's own key is the one a request goes with by default, so the next
# request, with nothing chosen, going on with it is the conversation keeping its key. A model chosen
# without a level gets one it thinks at, not the workspace's last; a key of another provider is not
# the model's.
printf '%s\n' "$ANTHROPIC_API_KEY" | "$PIC" auth login fake --api-key > /dev/null 2> "$T/second.err" || fail "choices: fake's own key: $(cat "$T/second.err")"
printf '%s\n' "$ANTHROPIC_API_KEY" | "$PIC" auth login fake --api-key --as second > /dev/null 2> "$T/second.err" || fail "choices: a second key: $(cat "$T/second.err")"
printf '%s\n' "$ANTHROPIC_API_KEY" | "$PIC" auth login anthropic --api-key --as other > /dev/null 2> "$T/second.err" || fail "choices: another provider's key: $(cat "$T/second.err")"
script "$T/ph1" <<EOS
cmd k-choice-models-02 {"type":"command","session":"+$BJ","key":"k-choice-models-02","payload":{"type":"get_available_models"}}
expect "key":"k-choice-models-02","payload":{"type":"response","command":"get_available_models","success":true
seen "model":{"id":"m","name":"m","api":"anthropic-messages","provider":"fake"
cmd k-choice-bad-00007 {"type":"command","session":"+$BJ","key":"k-choice-bad-00007","payload":{"type":"prompt","message":"x","provider":"fake","modelId":"m","credential":"other"}}
expect "error":"fake has no key named \"other\""
cmd k-choice-bad-00008 {"type":"command","session":"+$BJ","key":"k-choice-bad-00008","payload":{"type":"prompt","message":"x","provider":"fake/m","modelId":"m2"}}
expect "error":"Model not found: fake/m/m2"
cmd k-choice-new-00001 {"type":"command","session":"+$BJ","key":"k-choice-new-00001","payload":{"type":"prompt","message":"on my choice","provider":"fake","modelId":"m2","thinkingLevel":"high","credential":"second"}}
expect "key":"k-choice-new-00001","session":"$BJ/
send {"type":"command","session":"+$BJ","key":"k-choice-new-00001","payload":{"type":"prompt","message":"on my choice","provider":"fake","modelId":"m","thinkingLevel":"off"}}
waitcount "key":"k-choice-new-00001","session":"$BJ/ 2
EOS
done_ok $PR "a choice for a new conversation"
bq() { "$SQLITE3" -cmd ".timeout 10000" "$BJ" "$1"; }
answered() { # KEY: wait for the phone's request under KEY to be answered
    i=0
    until [ "$(bq "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:$1'" 2> /dev/null)" = answered ]; do
        i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "choices: $1: $(bq 'SELECT request_key, status, error FROM pic_submission' 2>&1)"; sleep 0.05
    done
}
ran_on() { # KEY: the model, level and key its request went with
    bq "SELECT u.model || ' ' || coalesce(u.thinking, '') || ' ' || coalesce((SELECT group_concat(DISTINCT g.credential) FROM pic_generation g
        WHERE g.submission_id = u.id), '') FROM pic_submission u WHERE u.request_key LIKE 'rc:%:$1'"
}
answered k-choice-new-00001
[ "$(bq "SELECT count(*) FROM pic_submission WHERE request_key LIKE 'rc:%:k-choice-new-00001'")" = 1 ] || fail "choices: requests: $(bq 'SELECT request_key FROM pic_submission')"
[ "$(ran_on k-choice-new-00001)" = 'fake/m2 high fake:second' ] || fail "choices: the first request: $(ran_on k-choice-new-00001)"
[ "$(bq "SELECT count(*) FROM pic_submission WHERE request_key LIKE 'rc:%:k-choice-bad-%'")" = 0 ] || fail "choices: a refused prompt was admitted"
NEWC=$(bq "SELECT session_id FROM pic_submission WHERE request_key LIKE 'rc:%:k-choice-new-00001'")
script "$T/ph1" <<EOS
cmd k-choice-next-0001 {"type":"command","session":"$BJ/$NEWC","key":"k-choice-next-0001","payload":{"type":"prompt","message":"and then"}}
expect "key":"k-choice-next-0001","session":"$BJ/$NEWC","payload":{"type":"response","command":"prompt","success":true
cmd k-choice-clamp-001 {"type":"command","session":"+$BJ","key":"k-choice-clamp-001","payload":{"type":"prompt","message":"plain","provider":"fake","modelId":"m"}}
expect "key":"k-choice-clamp-001","session":"$BJ/
EOS
done_ok $PR "a choice carries on"
answered k-choice-next-0001
[ "$(ran_on k-choice-next-0001)" = 'fake/m2 high fake:second' ] || fail "choices: the next request: $(ran_on k-choice-next-0001)"
answered k-choice-clamp-001
[ "$(ran_on k-choice-clamp-001)" = 'fake/m off fake' ] || fail "choices: a model chosen without a level: $(ran_on k-choice-clamp-001)"
"$PIC" auth logout fake:second > /dev/null 2>&1 || fail "choices: removing the second key"
# the conversation's key gone: its next prompt is refused, never sent on another key, nothing admitted
script "$T/ph1" <<EOS
cmd k-choice-gone-0001 {"type":"command","session":"$BJ/$NEWC","key":"k-choice-gone-0001","payload":{"type":"prompt","message":"once more"}}
expect "key":"k-choice-gone-0001","payload":{"type":"response","command":"prompt","success":false,"error":"The key \"second\" this conversation went with is gone from fake: choose another with set_credential."}}
EOS
done_ok $PR "a conversation's key gone"
[ "$(bq "SELECT count(*) FROM pic_submission WHERE request_key LIKE 'rc:%:k-choice-gone-0001'")" = 0 ] || fail "choices: a prompt was admitted without its conversation's key"
"$PIC" auth logout fake > /dev/null 2>&1 || fail "choices: removing fake's own key"
"$PIC" auth logout anthropic:other > /dev/null 2>&1 || fail "choices: removing anthropic's key"
printf 'PASS: a phone chooses the model, level and key of a new conversation, which keeps them; models and keys answer for a workspace or folder; a bad choice makes nothing\n'
"$PIC" settings remote.folders "$T/other" > /dev/null || fail "folders: the setting"
sleep 1.5
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "folders":[
EOS
done_ok $PR "the setting"
folders fl3
[ "$(cat "$T/fl3.ids")" = "$RT/other/gamma gamma $RT/other" ] || fail "folders: remote.folders: $(cat "$T/fl3.ids")"
"$PIC" settings --unset remote.folders > /dev/null || fail "folders: unset"
"$PIC" settings --unset defaultModel > /dev/null
mv -f "$T/models1.keep" "$T/models1.json"
kill "$spid" 2> /dev/null
DB=$W5_DB WS=$W5_WS LOG=$W5_LOG PIC_MODELS_FILE=$W5_MODELS spid=$W5_SPID
printf 'PASS: a phone starts a conversation in a subfolder of remote.folders, its journal made then; nothing outside is offered or made\n'

# The phone's workspace list: a workspace whose directory is gone is not listed and its row is
# forgotten; a row naming the user database is mended to the workspace's own journal, or not
# listed; a file that is no journal is not listed; a journal at an older schema is updated and
# listed; two workspaces of one name are told apart by their parent's.
for d in "$T/a/proj" "$T/b/proj" "$T/nojournal"; do
    mkdir -p "$d"
    "$PIC" --workspace "$d" check > /dev/null 2>&1 || fail "workspaces: check in $d"
done
mkdir -p "$T/mend" "$T/old" "$T/home2"
for d in "$T/mend" "$T/old"; do # journals pic remote has not seen yet
    HOME="$T/home2" "$PIC" --workspace "$d" check > /dev/null 2>&1 || fail "workspaces: check in $d"
done
mkdir -p "$T/userdb-only" "$T/notj/.pic"
"$SQLITE3" -cmd ".timeout 10000" "$T/notj/.pic/journal.sqlite" "CREATE TABLE t(x)"
"$SQLITE3" -cmd ".timeout 10000" "$T/old/.pic/journal.sqlite" "UPDATE pic_meta SET value = '17' WHERE key = 'schema_version'"
rm -f "$T/nojournal/.pic/journal.sqlite"
RT=$(cd "$T" && pwd -P) # the registry keeps real paths
uq "INSERT INTO picu_workspace VALUES('$RT/gone/ws3', '$RT/gone/ws3/.pic/journal.sqlite', 1);
    INSERT OR REPLACE INTO picu_workspace VALUES('$RT/userdb-only', '$HOME/.pic/pic.sqlite', 2);
    INSERT OR REPLACE INTO picu_workspace VALUES('$RT/notj', '$RT/notj/.pic/journal.sqlite', 3);
    INSERT OR REPLACE INTO picu_workspace VALUES('$RT/mend', '$HOME/.pic/pic.sqlite', 4);
    INSERT OR REPLACE INTO picu_workspace VALUES('$RT/old', '$RT/old/.pic/journal.sqlite', 5)"
sleep 1.5 # pic remote reads the registry again within a second of a change
script "$T/ph1" <<EOS
send {"type":"sessions"}
seen "workspace":"$RT/old","name":"old"
seen "workspace":"$RT/a/proj","name":"a/proj"
EOS
done_ok $PR "workspace list"
last=$(grep -F '"unavailable":' "$T/ph1.run" | tail -1)
for want in "\"id\":\"$RT/mend/.pic/journal.sqlite\",\"workspace\":\"$RT/mend\",\"name\":\"mend\"" \
    "\"workspace\":\"$RT/a/proj\",\"name\":\"a/proj\"" "\"workspace\":\"$RT/b/proj\",\"name\":\"b/proj\""; do
    case $last in *"$want"*) ;; *) fail "workspaces: no $want in $last" ;; esac
done
for gone_ws in "$RT/gone/ws3" "$RT/userdb-only\"" "$RT/notj\"" "$RT/nojournal\"" "schema 18" "pic.sqlite"; do
    case $last in *"$gone_ws"*) fail "workspaces: $gone_ws is listed: $last" ;; esac
done
[ "$(uq "SELECT count(*) FROM picu_workspace WHERE path IN ('$RT/gone/ws3', '$RT/nojournal')")" = 0 ] || fail "workspaces: gone rows kept"
[ "$(uq "SELECT journal FROM picu_workspace WHERE path = '$RT/mend'")" = "$RT/mend/.pic/journal.sqlite" ] || fail "workspaces: not mended"
[ "$("$SQLITE3" "$T/old/.pic/journal.sqlite" "SELECT value FROM pic_meta WHERE key = 'schema_version'")" = "$cur" ] || fail "workspaces: old not updated"
case $last in *"\"workspace\":\"$RT/old\",\"reason\""*) fail "workspaces: old is unavailable: $last" ;; esac
printf 'PASS: the workspace list leaves out and forgets workspaces that are gone, mends or hides rows naming the user database, hides non-journals, updates an old journal, and tells two of one name apart\n'

# pic run with --db naming the user database (what registered it as a workspace's journal) is
# refused: the user database gains no journal tables and no workspace row.
mkdir "$T/ctxlike"
if (cd "$T/ctxlike" && "$PIC" --db "$HOME/.pic/pic.sqlite" usage --lapse > "$T/udb.out" 2> "$T/udb.err"); then
    fail "userdb as journal: ran: $(cat "$T/udb.out")"
fi
grep -qF "is pic's user database, not a journal" "$T/udb.err" || fail "userdb as journal: $(cat "$T/udb.err")"
[ "$(uq "SELECT count(*) FROM sqlite_master WHERE name LIKE 'pic\\_%' ESCAPE '\\'")" = 0 ] || fail "userdb as journal: journal tables made"
[ "$(uq "SELECT count(*) FROM picu_workspace WHERE path = '$T/ctxlike' OR journal = '$HOME/.pic/pic.sqlite'")" = 0 ] ||
    fail "userdb as journal: registered"
printf 'PASS: --db naming the user database is refused: no journal tables, no workspace row\n'
kill "$spid" 2> /dev/null
DB=$SAVE_DB WS=$SAVE_WS LOG=$SAVE_LOG spid=$SAVE_SPID PIC_MODELS_FILE=$SAVE_MODELS

# A large journal written while phones are served: 60 conversations over 50,000 entries, the most
# recent of them holding nearly all, and a worker adding entries all along. Each part of the list
# is built again only when its journal changes, with work that does not grow with the entries (its
# statements' steps: a walk of pic_entry would take millions; the clock of a loaded machine is no
# measure), and the loop keeps answering pings.
kill "$RP"
gone "$RP"
mkdir "$T/bigws"
BIG="$T/big.sqlite"
"$PIC" --db "$BIG" --workspace "$T/bigws" check > /dev/null 2>&1 || fail "big: check"
pad=$(head -c 600 /dev/zero | tr '\0' x)
"$SQLITE3" "$BIG" "BEGIN;
  INSERT INTO pic_session(id, created_ms, updated_ms) SELECT printf('b%04d', value), 1, 1 FROM generate_series(1, 60);
  INSERT INTO pic_submission(id, request_key, content, status, session_id)
    SELECT value, 'big-' || value, 'question ' || value, 'answered', printf('b%04d', value) FROM generate_series(1, 60);
  INSERT INTO pic_entry(submission_id, kind, body) SELECT 1 + (value % 59), 'user', 'early $pad' FROM generate_series(1, 2000);
  INSERT INTO pic_entry(submission_id, kind, body) SELECT 60, iif(value % 2, 'user', 'assistant'),
    iif(value % 2, 'late $pad', json_array(json_object('type', 'text', 'text', 'late $pad'))) FROM generate_series(1, 48000);
  INSERT INTO pic_generation(submission_id, turn, attempt, state, entry_seq, usage)
    SELECT 60, seq, 1, 'done', seq, json_object('input_tokens', 1000, 'output_tokens', 10, 'attribution', '$pad$pad$pad')
    FROM pic_entry WHERE submission_id = 60 AND kind = 'assistant';
  COMMIT" || fail "big: rows"
[ "$("$SQLITE3" "$BIG" "SELECT count(*) FROM pic_entry WHERE submission_id = 60")" -ge 48000 ] || fail "big: entries"
nr=$((nr + 1))
RO="$T/remote$nr.out"
PIC_TEST_RC_LIST_TIMES=1 PIC_TEST_RC_MESSAGE_STEPS=1 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
( i=0; while [ $i -lt 60 ] && [ ! -e "$T/big.stop" ]; do
    "$SQLITE3" -cmd ".timeout 10000" "$BIG" "INSERT INTO pic_entry(submission_id, kind, body) VALUES(60, 'user', 'more')" 2> /dev/null
    sleep 0.05; i=$((i + 1)); done ) &
bg $!
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$BIG/b0060"
send {"type":"ping"}
expect {"type":"pong"}
sleep 1000
send {"type":"ping"}
expect {"type":"pong"}
sleep 1000
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR "big journal"
touch "$T/big.stop"
await "$RO" "pic remote: listed $BIG in "
heavy=$(sed -n "s|^pic remote: listed $BIG in [0-9]* ms, \([0-9]*\) steps\$|\1|p" "$RO" | awk '$1 >= 100000' | head -3)
[ -z "$heavy" ] || fail "big: list parts took $heavy steps: $(grep -F 'listed' "$RO" | tail -5)"
grep -q "^pic remote: listed $BIG in [0-9]* ms, [0-9]* steps\$" "$RO" || fail "big: no step count: $(grep -F listed "$RO")"
# A phone's questions about its 48,000-entry conversation read only the newest of it: each takes
# work far below what reading the conversation whole would (the steps its statements ran), and the
# loop answers a ping right after.
BS="$BIG/b0060"
script "$T/ph1" <<EOS
cmd k-big-state-000001 {"type":"command","session":"$BS","key":"k-big-state-000001","payload":{"type":"get_state"}}
expect "command":"get_state","success":true
cmd k-big-stats-000001 {"type":"command","session":"$BS","key":"k-big-stats-000001","payload":{"type":"get_session_stats"}}
expect "command":"get_session_stats","success":true
seen "tokens":{"input":24000000,"output":240000,"cacheRead":0,"cacheWrite":0,"total":24240000}
cmd k-big-msgs-0000001 {"type":"command","session":"$BS","key":"k-big-msgs-0000001","payload":{"type":"get_messages"}}
expect "command":"get_messages","success":true
cmd k-big-wakes-000001 {"type":"command","session":"$BS","key":"k-big-wakes-000001","payload":{"type":"get_wakes"}}
expect "command":"get_wakes"
send {"type":"ping"}
expect {"type":"pong"}
send {"type":"sync","session":"$BS","seq":-1,"key":"k-big-sync-0000001"}
expect {"type":"sync","session":"$BS"
EOS
done_ok $PR "big: questions"
for what in "command get_state" "command get_session_stats" "command get_messages" "command get_wakes" "sync"; do
    n=$(sed -n "s|^pic remote: answered $what in \([0-9]*\) steps\$|\1|p" "$RO" | sort -n | tail -1)
    [ -n "$n" ] || fail "big: no step count for $what: $(grep -F answered "$RO" | tail -8)"
    [ "$n" -lt 2000000 ] || fail "big: $what took $n steps: $(grep -F answered "$RO" | tail -8)"
    printf '  %s: %s steps\n' "$what" "$n"
done
[ "$(grep -c "listed $BIG in " "$RO")" -ge 2 ] || fail "big: built once only, though the journal changed: $(grep -F listed "$RO")"
printf 'PASS: a large journal written all along: each list part a bounded amount of work, built again only on a change; the loop keeps answering (%s parts, at most %s steps)\n' \
    "$(grep -c "listed $BIG in " "$RO")" "$(sed -n "s|^pic remote: listed $BIG in [0-9]* ms, \([0-9]*\) steps\$|\1|p" "$RO" | sort -n | tail -1)"
# Its stats count the tokens of the whole conversation, not of the newest entries read: totals
# kept as replies are written. Without them (a journal from before) the entries' own usage is
# summed, to the same totals; a reply written after starts the totals again.
"$SQLITE3" "$BIG" "DELETE FROM pic_path_usage" || fail "big: totals not kept: $("$SQLITE3" "$BIG" "SELECT count(*) FROM pic_path_usage")"
# The sum over every entry is the slow path: on a slower machine, still working through the big
# journal, the computer may answer busy, which the protocol says to try again; the phone does.
for try in 2 3 4 5; do
    k=k-big-stats-00000$try
    script "$T/ph1" <<EOS
cmd $k {"type":"command","session":"$BS","key":"$k","payload":{"type":"get_session_stats"}}
seen "key":"$k"
EOS
    done_ok $PR "big: stats without the totals"
    grep -F "\"key\":\"$k\"" "$T/ph1.run" | grep -qF '"code":"busy"' || break
    sleep 2
done
grep -F "\"key\":\"$k\"" "$T/ph1.run" | grep -qF '"tokens":{"input":24000000,"output":240000,' ||
    fail "big: stats without the totals: $(grep -F "\"key\":\"$k\"" "$T/ph1.run" | cut -c1-400)"
"$SQLITE3" "$BIG" "BEGIN; INSERT INTO pic_entry(submission_id, kind, body) VALUES(60, 'assistant', '[]');
  INSERT INTO pic_generation(submission_id, turn, attempt, state, entry_seq, usage)
    VALUES(60, 999999, 1, 'done', last_insert_rowid(), json_object('input_tokens', 5, 'output_tokens', 1, 'attribution',
    json_object('items', json_object('fc_1', json_object('input_tokens', 5)))));
  COMMIT" || fail "big: a new reply"
[ "$("$SQLITE3" "$BIG" "SELECT input || ' ' || output FROM pic_path_usage ORDER BY seq DESC LIMIT 1")" = "24000005 240001" ] ||
    fail "big: the new reply's totals: $("$SQLITE3" "$BIG" "SELECT * FROM pic_path_usage")"
[ "$("$SQLITE3" "$BIG" "SELECT usage FROM pic_generation WHERE turn = 999999")" = '{"input_tokens":5,"output_tokens":1,"attribution":{}}' ] ||
    fail "big: the usage is not trimmed: $("$SQLITE3" "$BIG" "SELECT usage FROM pic_generation WHERE turn = 999999")"
printf 'PASS: a phone'"'"'s stats count the whole conversation from totals kept as replies are written, and without them\n'
# A phone asking get_state of 20 conversations at once (each asked twice, each 150 ms slow): the
# second asking of a question still queued is answered with the first, and a second phone's ping
# and get_state on the same journal are each answered within a second, its turn coming between
# the first phone's.
kill "$RP"
gone "$RP"
nr=$((nr + 1))
RO="$T/remote$nr.out"
PIC_TEST_RC_JOB_MS="command get_state:150" PIC_TEST_RC_MESSAGE_STEPS=1 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
{
    printf 'send {"type":"ping"}\nexpect {"type":"pong"}\n'
    for n in 02 03 04 05 06 07 08 09 10 11 12 13 14 15 16 17 18 19 20 21; do
        printf 'send {"type":"command","session":"%s/b00%s","key":"k-burst-a-000000%s","payload":{"type":"get_state"}}\n' "$BIG" $n $n
        printf 'send {"type":"command","session":"%s/b00%s","key":"k-burst-b-000000%s","payload":{"type":"get_state"}}\n' "$BIG" $n $n
    done
    printf 'mark burst-sent\nwaitcount "key":"k-burst- 40\n'
} > "$T/burst.script"
script "$T/ph1" < "$T/burst.script"
P1=$PR
script "$T/ph4" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
waitfor $T/ph1/burst-sent
ping 1000
timed 1000 k-burst-other-0001 {"type":"command","session":"$BIG/b0060","key":"k-burst-other-0001","payload":{"type":"get_state"}}
expect "key":"k-burst-other-0001"
EOS
P4=$PR
done_ok $P4 "burst: the other phone"
done_ok $P1 "burst"
grep -q '^pong [0-9]* ms$' "$T/ph4.run" || fail "burst: the other phone's ping waited: $(grep -i pong "$T/ph4.run")"
grep -q '^answered k-burst-other-0001 in [0-9]* ms$' "$T/ph4.run" || fail "burst: the other phone's get_state waited: $(grep -F k-burst-other "$T/ph4.run")"
for k in $(grep -o '"key":"k-burst-[ab]-[0-9]*"' "$T/ph1.run" | sort | uniq -d); do fail "burst: two answers for $k"; done
ran=$(grep -c '^pic remote: answered command get_state in' "$RO")
[ "$ran" -lt 40 ] || fail "burst: every repeat ran its own job ($ran)"
printf 'PASS: a burst of questions about 20 conversations: repeats answered together (%s jobs for 40 questions), another phone answered within a second\n' "$ran"
# Out of time (a budget of 0 ms, a dev build's seam): the part is given up, said once, and the
# phone is still answered at once.
kill "$RP"
gone "$RP"
nr=$((nr + 1))
RO="$T/remote$nr.out"
PIC_TEST_RC_LIST_BUDGET_MS=0 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "type":"sessions"
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR "big journal, no time"
await "$RO" "pic remote: listing $BIG took over"
[ "$(grep -c "listing $BIG took over" "$RO")" = 1 ] || fail "big: said more than once: $(grep -F 'took over' "$RO")"
printf 'PASS: a list part out of time is given up and said once; the phone is still answered\n'
kill "$RP"
gone "$RP"
remote

# Only what a person drives is listed. A conversation records what started it: a person (here, as
# PIC_ORIGIN says), a pic from inside another's tool call (an agent, its parent that conversation),
# or a pic with no one at a terminal (headless). The phone lists the person's alone, with how many
# helpers it has running, and no workspace under a temporary directory.
SAVE_DB=$DB SAVE_WS=$WS SAVE_LOG=$LOG SAVE_SPID=$spid SAVE_MODELS=$PIC_MODELS_FILE
spid=
sed 's/touch started; i=0; while \[ ! -e release \] \&\& \[ $i -lt 1200 \]; do sleep 0.05; i=$((i+1)); done; echo held/sh child.sh/' \
    "$S/bash_hold.sse" > "$T/child.sse"
grep -qF 'sh child.sh' "$T/child.sse" || fail "origin: child.sse"
serve "sse:$T/child.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/bash_hold.sse" "sse:$S/bash_hold.sse" \
    "sse:$S/text.sse" "sse:$S/text.sse"
printf '"%s" --db "%s" --workspace "%s" --model fake/m ask helper > child.out 2>&1\n' "$PIC" "$DB" "$WS" > "$WS/child.sh"
pic ask 'the parent' > /dev/null 2> "$T/askp.err" || fail "origin: parent: $(cat "$T/askp.err")"
PSID=$(q "SELECT id FROM pic_session WHERE id IN (SELECT session_id FROM pic_submission WHERE id = 1)")
RDB="$(cd "$(dirname "$DB")" && pwd -P)/$(basename "$DB")"
[ "$(q "SELECT origin FROM pic_session_origin WHERE session_id = '$PSID'")" = person ] || fail "origin: parent $(q "SELECT * FROM pic_session_origin")"
[ "$(q "SELECT origin || ' ' || parent FROM pic_session_origin WHERE session_id != '$PSID'")" = "agent $RDB/$PSID" ] ||
    fail "origin: child $(q "SELECT * FROM pic_session_origin") $(cat "$WS/child.out")"
env -u PIC_ORIGIN "$PIC" --db "$DB" --workspace "$WS" --model fake/m ask headless < /dev/null > /dev/null 2> "$T/askh.err" ||
    fail "origin: headless: $(cat "$T/askh.err")"
HSID=$(q "SELECT session_id FROM pic_submission ORDER BY id DESC LIMIT 1")
[ "$(q "SELECT origin FROM pic_session_origin WHERE session_id = '$HSID'")" = headless ] || fail "origin: headless $(q "SELECT * FROM pic_session_origin")"
rm -f "$WS/started" "$WS/release"
for k in 1 2; do
    PIC_ORIGIN=agent PIC_PARENT="$RDB/$PSID" "$PIC" --db "$DB" --workspace "$WS" --model fake/m ask "helper $k" > /dev/null 2>&1 &
    bg $!
done
until_sql "SELECT count(*) FROM pic_submission u JOIN pic_session_origin o ON o.session_id = u.session_id WHERE o.parent = '$RDB/$PSID' AND u.status = 'admitted'" 2
mkdir -p "$T/tmp/3f9a1c07" "$T/tmpx"
"$PIC" --workspace "$T/tmp/3f9a1c07" check > /dev/null 2>&1 || fail "origin: check in a temporary directory"
"$PIC" --workspace "$T/tmpx" check > /dev/null 2>&1 || fail "origin: check beside it"
RT=$(cd "$T" && pwd -P)
sleep 1.5 # pic remote reads the registry again within a second of a change
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "helpers":2
EOS
done_ok $PR "helpers"
grep -F '"helpers":2' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/last.json"
[ "$("$SQLITE3" :memory: "SELECT json_extract(value, '\$.helpers') FROM json_each(json_extract(CAST(readfile('$T/last.json') AS TEXT),
    '\$.payload.sessions')) WHERE json_extract(value, '\$.session') = '$DB/$PSID'")" = 2 ] || fail "helpers: not on the parent: $(cat "$T/last.json")"
for id in $(q "SELECT id FROM pic_session WHERE id != '$PSID'"); do
    grep -qF "/$id\"" "$T/last.json" && fail "helpers: $id is listed: $(cat "$T/last.json")"
done
grep -qF "$RT/tmp/3f9a1c07" "$T/last.json" && fail "temporary: listed: $(cat "$T/last.json")"
grep -qF "\"workspace\":\"$RT/tmpx\"" "$T/last.json" || fail "temporary: its neighbour is not listed: $(cat "$T/last.json")"
# get_state's helpers (pic's own, as its asks are): the parent's helpers, newest first, each its
# W/C, title and state, absent for none; a helper is followed like any conversation, though the
# list leaves it out.
hl() { "$SQLITE3" :memory: "SELECT $1 FROM json_each(json_extract(CAST(readfile('$T/helpers.json') AS TEXT), '\$.payload.data.helpers'))"; }
H1=$(q "SELECT session_id FROM pic_submission WHERE content = 'helper 1'")
script "$T/ph1" <<EOS
cmd k-helpers-0000000001 {"type":"command","session":"$DB/$PSID","key":"k-helpers-0000000001","payload":{"type":"get_state"}}
expect "key":"k-helpers-0000000001","payload":{"type":"response","command":"get_state","success":true
cmd k-helpers-0000000002 {"type":"command","session":"$DB/$H1","key":"k-helpers-0000000002","payload":{"type":"get_state"}}
expect "key":"k-helpers-0000000002","payload":{"type":"response","command":"get_state","success":true
send {"type":"sync","session":"$DB/$H1","seq":-1,"key":"k-follow-helper-0001"}
expect "text":"helper 1"
expect {"type":"sync","session":"$DB/$H1"
EOS
done_ok $PR "get_state's helpers"
grep -F '"key":"k-helpers-0000000002"' "$T/ph1.run" | tail -1 | grep -qF '"helpers"' && fail "get_state: a helper with none has helpers"
grep -F '"key":"k-helpers-0000000001"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/helpers.json"
[ "$(hl "count(*)")" = 3 ] || fail "get_state's helpers: $(cat "$T/helpers.json")"
[ "$(hl "json_extract(value, '\$.title') || ':' || json_extract(value, '\$.state')" | LC_ALL=C sort | tr '\n' '|')" = \
    "helper 1:running|helper 2:running|helper:idle|" ] || fail "get_state's helpers: titles and states: $(cat "$T/helpers.json")"
[ "$(hl "min(json_extract(value, '\$.session') LIKE '$DB/%')")" = 1 ] ||
    fail "get_state's helpers: sessions: $(cat "$T/helpers.json")"
[ "$(hl "json_extract(value, '\$.title')" | tail -1)" = helper ] ||
    fail "get_state's helpers: not newest first: $(cat "$T/helpers.json")"
touch "$WS/release"
until_sql "SELECT count(*) FROM pic_submission WHERE status = 'admitted'" 0
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$DB/$PSID"
EOS
done_ok $PR "helpers done"
grep -F "\"session\":\"$DB/$PSID\"" "$T/ph1.run" | tail -1 | grep -qF '"helpers"' && fail "helpers: still counted after they ended"
script "$T/ph1" <<EOS
cmd k-helpers-0000000003 {"type":"command","session":"$DB/$PSID","key":"k-helpers-0000000003","payload":{"type":"get_state"}}
expect "key":"k-helpers-0000000003","payload":{"type":"response","command":"get_state","success":true
EOS
done_ok $PR "get_state's helpers after"
grep -F '"key":"k-helpers-0000000003"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/helpers.json"
[ "$(hl "count(*)")" = 3 ] && [ "$(hl "max(json_extract(value, '\$.running'))")" = 0 ] || fail "get_state's helpers: after they ended: $(cat "$T/helpers.json")"
# A helper is followed, not driven: pic remote allows only read-only get_* commands on it.
NH1=$(q "SELECT count(*) FROM pic_submission WHERE session_id = '$H1'")
NSES=$(q "SELECT count(*) FROM pic_session")
script "$T/ph1" <<EOS
cmd k-helpers-ro-000001 {"type":"command","session":"$DB/$H1","key":"k-helpers-ro-000001","payload":{"type":"prompt","message":"go on"}}
expect "key":"k-helpers-ro-000001","payload":{"code":"bad_command"
cmd k-helpers-ro-000002 {"type":"command","session":"$DB/$H1","key":"k-helpers-ro-000002","payload":{"type":"abort"}}
expect "key":"k-helpers-ro-000002","payload":{"code":"bad_command"
cmd k-helpers-ro-000003 {"type":"command","session":"$DB/$H1","key":"k-helpers-ro-000003","payload":{"type":"archive_session"}}
expect "key":"k-helpers-ro-000003","payload":{"code":"bad_command"
cmd k-helpers-ro-000004 {"type":"command","session":"$DB/$H1","key":"k-helpers-ro-000004","payload":{"type":"delete_session"}}
expect "key":"k-helpers-ro-000004","payload":{"code":"bad_command"
cmd k-helpers-ro-000005 {"type":"command","session":"$DB/$H1","key":"k-helpers-ro-000005","payload":{"type":"fork_session"}}
expect "key":"k-helpers-ro-000005","payload":{"code":"bad_command"
cmd k-helpers-ro-000006 {"type":"command","session":"$DB/$H1","key":"k-helpers-ro-000006","payload":{"type":"answer","id":"ask-1","value":"yes"}}
expect "key":"k-helpers-ro-000006","payload":{"code":"bad_command"
cmd k-helpers-ro-000007 {"type":"command","session":"$DB/$H1","key":"k-helpers-ro-000007","payload":{"type":"pause_wakes"}}
expect "key":"k-helpers-ro-000007","payload":{"code":"bad_command"
EOS
done_ok $PR "a helper is read-only"
[ "$(q "SELECT count(*) FROM pic_submission WHERE session_id = '$H1'")" = "$NH1" ] || fail "helpers: a prompt from the phone was taken"
[ "$(q "SELECT count(*) FROM pic_archive WHERE session_id = '$H1'")" = 0 ] || fail "helpers: archived"
[ "$(q "SELECT count(*) FROM pic_trash WHERE session_id = '$H1'")" = 0 ] || fail "helpers: deleted"
[ "$(q "SELECT count(*) FROM pic_session")" = "$NSES" ] || fail "helpers: forked"
printf 'PASS: pic remote refuses mutating commands (prompt, abort, archive, delete, fork) on a helper\n'
# A journal only older pics have opened has no record of origins: its conversations are a person's.
q "DROP TABLE pic_session_origin"
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$DB/$HSID"
EOS
done_ok $PR "no origins"
pic check > /dev/null || fail "origin: integrity"
[ "$(q "SELECT count(*) FROM pic_session_origin")" = 0 ] || fail "origin: the table is not made again on open"
script "$T/ph1" <<EOS
cmd k-helpers-0000000004 {"type":"command","session":"$DB/$PSID","key":"k-helpers-0000000004","payload":{"type":"get_state"}}
expect "key":"k-helpers-0000000004","payload":{"type":"response","command":"get_state","success":true
EOS
done_ok $PR "get_state's helpers, no origins"
grep -F '"key":"k-helpers-0000000004"' "$T/ph1.run" | tail -1 | grep -qF '"helpers"' && fail "get_state: helpers with no record of origins"
printf 'PASS: the phone lists the conversations a person drives, with their running helpers counted, and no workspace under a temporary directory; with no record of origins, every conversation\n'
printf 'PASS: get_state lists a conversation'"'"'s helpers, running or ended, newest first, and the phone follows one\n'
kill "$spid" 2> /dev/null
DB=$SAVE_DB WS=$SAVE_WS LOG=$SAVE_LOG spid=$SAVE_SPID PIC_MODELS_FILE=$SAVE_MODELS

# get_changes (pic's own): the files a conversation's write and edit calls changed, each from before
# the first of them to what it holds now, with its lines added and removed and its diff's hunks; a
# file put back as it was is left out, one whose earlier bytes are not text says so; a fork shows
# its origin's changes too.
printf 'v0\nkeep\n' > "$WS/ch-mod.txt"
printf 'gone\n' > "$WS/ch-del.txt"
printf 'same\n' > "$WS/ch-back.txt"
printf 'a\000b' > "$WS/ch-bin.dat"
TAB=$(printf '\t')
chedit() { printf 'raw edit {"path":"%s","edits":[{"oldText":"%s","newText":"%s"}]}' "$1" "$2" "$3"; }
printf '%s\n' "tool write ch-new.txt n1${TAB}$(chedit ch-mod.txt v0 v1)${TAB}write ch-del.txt x${TAB}$(chedit ch-back.txt same other)${TAB}write ch-bin.dat text" \
    "tool $(chedit ch-back.txt other same)" "text done" > "$T/changes.script"
pic submit k-changes-1 'change some files' > /dev/null || fail "changes: submit"
CSID=$(q "SELECT session_id FROM pic_submission WHERE request_key = 'k-changes-1'")
pic run --script "$T/changes.script" > /dev/null 2> "$T/changes.err" || fail "changes: run: $(cat "$T/changes.err")"
rm "$WS/ch-del.txt"
cl() { # SELECT [WHERE]: of the files the last get_changes listed
    "$SQLITE3" :memory: "SELECT $1 FROM json_each(json_extract(CAST(readfile('$T/changes.json') AS TEXT), '\$.payload.data.files')) ${2:-}"
}
script "$T/ph1" <<EOS
cmd k-changes-00000001 {"type":"command","session":"$DB/$CSID","key":"k-changes-00000001","payload":{"type":"get_changes"}}
expect "key":"k-changes-00000001","payload":{"type":"response","command":"get_changes","success":true
cmd k-changes-00000002 {"type":"command","session":"$SESS","key":"k-changes-00000002","payload":{"type":"get_changes"}}
expect "key":"k-changes-00000002","payload":{"type":"response","command":"get_changes","success":true,"data":{"files":[]}}
EOS
done_ok $PR "get_changes"
grep -F '"key":"k-changes-00000001"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/changes.json"
[ "$(cl "group_concat(json_extract(value, '\$.path') || ' ' || json_extract(value, '\$.status') || ' ' ||
    coalesce(json_extract(value, '\$.added') || '+' || json_extract(value, '\$.removed') || '-', json_extract(value, '\$.why')), '|')")" = \
    "ch-bin.dat modified binary|ch-del.txt deleted 0+1-|ch-mod.txt modified 1+1-|ch-new.txt added 1+0-" ] ||
    fail "get_changes: files: $(cat "$T/changes.json")"
[ "$(cl "json_extract(value, '\$.diff')" "WHERE json_extract(value, '\$.path') = 'ch-del.txt'" | head -1)" = "@@ -1,1 +0,0 @@" ] || fail "get_changes: the deleted file's diff: $(cat "$T/changes.json")"
cl "json_extract(value, '\$.diff')" "WHERE json_extract(value, '\$.path') = 'ch-mod.txt'" > "$T/ch-mod.diff"
grep -qx -- '-v0' "$T/ch-mod.diff" && grep -qx -- '+v1' "$T/ch-mod.diff" && grep -qx -- ' keep' "$T/ch-mod.diff" ||
    fail "get_changes: the edit's diff: $(cat "$T/ch-mod.diff")"
FORK=$(pic fork "$CSID" 2> "$T/chfork.err" | tail -1) || fail "changes: fork: $(cat "$T/chfork.err")"
FCSID=$(q "SELECT id FROM pic_session WHERE forked_from = '$CSID'")
[ -n "$FCSID" ] || fail "changes: no fork: $FORK"
script "$T/ph1" <<EOS
cmd k-changes-00000003 {"type":"command","session":"$DB/$FCSID","key":"k-changes-00000003","payload":{"type":"get_changes"}}
expect "key":"k-changes-00000003","payload":{"type":"response","command":"get_changes","success":true,"data":{"files":[{"path":"ch-bin.dat"
EOS
done_ok $PR "get_changes, a fork"
printf 'PASS: get_changes lists the files a conversation changed with their diffs, leaving out what was put back; a fork shows its origin'"'"'s\n'

# The limits, each counted as the bytes go out (JSON-escaped), so the answer fits a message: a
# file over 4 MiB now is too large; one whose earlier bytes were over rewindMaxBytes is not kept;
# a diff of control bytes (escaped six times over) over 256 KiB is too large, as are the diffs
# past 1 MiB together; none of these says lines added or removed. A helper the conversation
# started in this journal has its edits shown with the conversation's.
head -c 1572864 /dev/zero | tr '\0' 'o' > "$WS/ch-notkept.txt"
for f in big a b c d e f g h; do printf 'x\n' > "$WS/ch-esc-$f.txt"; done
printf '%s\n' "tool write ch-notkept.txt small${TAB}write ch-esc-big.txt y${TAB}write ch-esc-a.txt y${TAB}write ch-esc-b.txt y${TAB}write ch-esc-c.txt y${TAB}write ch-esc-d.txt y${TAB}write ch-esc-e.txt y${TAB}write ch-esc-f.txt y${TAB}write ch-esc-g.txt y${TAB}write ch-esc-h.txt y" \
    "text done" > "$T/limits.script"
pic submit k-limits-1 'change big files' > /dev/null || fail "limits: submit"
LSID=$(q "SELECT session_id FROM pic_submission WHERE request_key = 'k-limits-1'")
pic run --script "$T/limits.script" > /dev/null 2> "$T/limits.err" || fail "limits: run: $(cat "$T/limits.err")"
head -c 5242880 /dev/zero | tr '\0' 'z' > "$WS/ch-esc-big.txt"
esc() { awk -v n="$1" 'BEGIN { for (i = 0; i < n; i++) { for (j = 0; j < 29; j++) printf "\033"; printf "\n" } }'; }
esc 1800 > "$WS/ch-esc-a.txt" # 52 KiB, over 300 KiB escaped
for f in b c d e f g h; do esc 1024 > "$WS/ch-esc-$f.txt"; done # 30 KiB, about 177 KiB escaped each
LRDB="$(cd "$(dirname "$DB")" && pwd -P)/$(basename "$DB")"
printf '%s\n' "tool write ch-helper.txt h1" "text done" > "$T/helper.script"
env PIC_ORIGIN=agent PIC_PARENT="$LRDB/$LSID" "$PIC" --db "$DB" --workspace "$WS" --model fake/m submit k-limits-h 'a helper' > /dev/null || fail "limits: helper submit"
pic run --script "$T/helper.script" > /dev/null 2> "$T/helper.err" || fail "limits: helper run: $(cat "$T/helper.err")"
[ "$(q "SELECT parent FROM pic_session_origin WHERE session_id = (SELECT session_id FROM pic_submission WHERE request_key = 'k-limits-h')")" = "$LRDB/$LSID" ] ||
    fail "limits: the helper's origin: $(q "SELECT * FROM pic_session_origin")"
script "$T/ph1" <<EOS
cmd k-changes-00000004 {"type":"command","session":"$DB/$LSID","key":"k-changes-00000004","payload":{"type":"get_changes"}}
expect "key":"k-changes-00000004","payload":{"type":"response","command":"get_changes","success":true
EOS
done_ok $PR "get_changes, limits"
grep -F '"key":"k-changes-00000004"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/changes.json"
[ "$(wc -c < "$T/changes.json")" -lt 2097152 ] || fail "get_changes: limits: the answer is $(wc -c < "$T/changes.json") bytes"
[ "$(cl "group_concat(json_extract(value, '\$.path') || ' ' || coalesce(json_extract(value, '\$.why'), 'diff') ||
    coalesce(' ' || json_extract(value, '\$.added'), ''), '|')")" = \
    "ch-esc-a.txt too large|ch-esc-b.txt diff 1024|ch-esc-big.txt too large|ch-esc-c.txt diff 1024|ch-esc-d.txt diff 1024|ch-esc-e.txt diff 1024|ch-esc-f.txt diff 1024|ch-esc-g.txt too large|ch-esc-h.txt too large|ch-helper.txt diff 1|ch-notkept.txt not kept" ] ||
    fail "get_changes: limits: $(cl "group_concat(json_extract(value, '\$.path') || ' ' || coalesce(json_extract(value, '\$.why'), length(json_extract(value, '\$.diff'))), '|')")"
grep -qF '"cut"' "$T/changes.json" && fail "get_changes: limits: cut"
printf 'PASS: get_changes keeps to its limits as the bytes go out: too large and not kept, with no counts; a helper'"'"'s edits shown with its conversation'"'"'s\n'

# Past 200 files the list is cut, and says so.
i=0 calls=
: > "$T/many.script"
while [ $i -lt 201 ]; do # ten calls a turn
    calls="$calls${calls:+$TAB}write many/f$i.txt n$i"
    i=$((i + 1))
    if [ $((i % 10)) = 0 ] || [ $i = 201 ]; then
        printf 'tool %s\n' "$calls" >> "$T/many.script"
        calls=
    fi
done
printf 'text done\n' >> "$T/many.script"
pic submit k-many-files 'write many files' > /dev/null || fail "many: submit"
MSID=$(q "SELECT session_id FROM pic_submission WHERE request_key = 'k-many-files'")
pic run --script "$T/many.script" > /dev/null 2> "$T/many.err" || fail "many: run: $(cat "$T/many.err")"
script "$T/ph1" <<EOS
cmd k-changes-00000005 {"type":"command","session":"$DB/$MSID","key":"k-changes-00000005","payload":{"type":"get_changes"}}
expect "key":"k-changes-00000005","payload":{"type":"response","command":"get_changes","success":true
EOS
done_ok $PR "get_changes, 201 files"
grep -F '"key":"k-changes-00000005"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/changes.json"
[ "$(cl "count(*)")" = 200 ] && [ "$("$SQLITE3" :memory: "SELECT json_extract(CAST(readfile('$T/changes.json') AS TEXT), '\$.payload.data.cut')")" = 1 ] ||
    fail "get_changes: 201 files: $(cl "count(*)") listed, cut $(grep -o '"cut":[a-z]*' "$T/changes.json")"
printf 'PASS: get_changes lists 200 files at most, and says the list is cut\n'

# A FIFO, an oversized regular file (> 256 MiB), and invalid UTF-8 (surrogates/overlongs) at
# touched paths: get_changes answers within its budget, never blocks, and classifies each honestly.
printf 'ok\n' > "$WS/ch-fifo.txt"
printf 'ok\n' > "$WS/ch-huge.bin"
printf 'ok\n' > "$WS/ch-badutf8.txt"
printf '%s\n' "tool write ch-fifo.txt x${TAB}write ch-huge.bin x${TAB}write ch-badutf8.txt x${TAB}write ch-good.txt hi" "text done" > "$T/edge.script"
pic submit k-edge-files 'edge changes' > /dev/null || fail "edge: submit"
ESID=$(q "SELECT session_id FROM pic_submission WHERE request_key = 'k-edge-files'")
pic run --script "$T/edge.script" > /dev/null 2> "$T/edge.err" || fail "edge: run: $(cat "$T/edge.err")"
rm -f "$WS/ch-fifo.txt"
mkfifo "$WS/ch-fifo.txt"
dd if=/dev/zero of="$WS/ch-huge.bin" bs=1048576 count=0 seek=257 2>/dev/null
printf '\355\240\200\n' > "$WS/ch-badutf8.txt"
script "$T/ph1" <<EOS
timed 1500 k-changes-edge-0001 {"type":"command","session":"$DB/$ESID","key":"k-changes-edge-0001","payload":{"type":"get_changes"}}
expect "key":"k-changes-edge-0001","payload":{"type":"response","command":"get_changes","success":true
EOS
done_ok $PR "get_changes, fifo and oversized"
grep -F '"key":"k-changes-edge-0001"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/changes.json"
[ "$(cl "group_concat(json_extract(value, '\$.path') || ' ' || coalesce(json_extract(value, '\$.why'), 'diff'), '|')")" = \
    "ch-badutf8.txt binary|ch-fifo.txt not a file|ch-good.txt diff|ch-huge.bin too large" ] ||
    fail "get_changes: edge files: $(cat "$T/changes.json")"
rm -f "$WS/ch-fifo.txt" "$WS/ch-huge.bin"
printf 'PASS: get_changes handles a FIFO, >256 MiB file, and UTF-8 surrogate without hanging\n'

if [ "$FAULTS" = 1 ]; then
    # Out of memory in rw_diff is reported as an error, never mislabelled "binary".
    kill "$RP"
    gone "$RP"
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_DIFF_OOM=1 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
cmd k-changes-oom-00001 {"type":"command","session":"$DB/$CSID","key":"k-changes-oom-00001","payload":{"type":"get_changes"}}
expect "key":"k-changes-oom-00001","payload":{"type":"response","command":"get_changes","success":false
EOS
    done_ok $PR "get_changes, diff oom"
    grep -F '"key":"k-changes-oom-00001"' "$T/ph1.run" | tail -1 | grep -qF '"error":"out of memory"' ||
        fail "get_changes: diff oom: $(grep -F k-changes-oom-00001 "$T/ph1.run")"
    printf 'PASS: get_changes does not misreport diff OOM as binary\n'
    # Out of time (each file slow to read, a dev build's seam): the files read in time, honestly
    # labelled, and cut, well before the phone would be told busy; the workspace's next command
    # is answered at once.
    kill "$RP"
    gone "$RP"
    nr=$((nr + 1))
    RO="$T/remote$nr.out"
    PIC_TEST_CHANGES_FILE_MS=100 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
    RP=$!
    bg $RP
    await "$RO" 'pic remote: connected'
    script "$T/ph1" <<EOS
cmd k-changes-00000006 {"type":"command","session":"$DB/$MSID","key":"k-changes-00000006","payload":{"type":"get_changes"}}
expect "key":"k-changes-00000006","payload":{"type":"response","command":"get_changes","success":true
timed 1000 k-changes-00000007 {"type":"command","session":"$DB/$MSID","key":"k-changes-00000007","payload":{"type":"get_state"}}
expect "key":"k-changes-00000007","payload":{"type":"response","command":"get_state","success":true
EOS
    done_ok $PR "get_changes, out of time"
    grep -F '"key":"k-changes-00000006"' "$T/ph1.run" | tail -1 | sed 's/^<- //' > "$T/changes.json"
    n6=$(cl "count(*)")
    [ "$n6" -gt 0 ] && [ "$n6" -lt 200 ] && [ "$(cl "count(*)" "WHERE json_extract(value, '\$.diff') IS NULL")" = 0 ] &&
        [ "$("$SQLITE3" :memory: "SELECT json_extract(CAST(readfile('$T/changes.json') AS TEXT), '\$.payload.data.cut')")" = 1 ] ||
        fail "get_changes: out of time: $n6 listed: $(head -c 600 "$T/changes.json")"
    grep -q '^answered k-changes-00000007 in [0-9]* ms$' "$T/ph1.run" || fail "get_changes: out of time: the next command waited: $(grep -F k-changes-00000007 "$T/ph1.run")"
    grep -F 'k-changes-0000000' "$T/ph1.run" | grep -qF '"busy"' && fail "get_changes: out of time: told busy: $(grep -F busy "$T/ph1.run")"
    printf 'PASS: get_changes out of time answers the files read so far, cut, and never holds the workspace past its budget\n'
    kill "$RP"
    gone "$RP"
    remote
fi

# The reply as it streams: live values while it runs, rev rising, each the reply's text from its
# offset (the last 8 KiB of it), none after the committed reply, which carries the text once.
SAVE_DB=$DB SAVE_WS=$WS SAVE_LOG=$LOG SAVE_SPID=$spid SAVE_MODELS=$PIC_MODELS_FILE
spid=
{
    ev() { printf 'event: %s\ndata: %s\n\n' "$1" "$2"; }
    pause() { for p in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do ev ping '{"type": "ping"}'; done; }
    delta() { ev content_block_delta "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"$1\"}}"; }
    ev message_start '{"type":"message_start","message":{"id":"msg_l","type":"message","role":"assistant","model":"m","content":[],"stop_reason":null,"usage":{"input_tokens":5,"output_tokens":1}}}'
    ev content_block_start '{"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}'
    for w in one two three four five six; do delta "$w "; pause; done
    delta "$(head -c 9000 /dev/zero | tr '\0' y)"
    pause
    delta ' é end.'
    ev content_block_stop '{"type":"content_block_stop","index":0}'
    ev message_delta '{"type":"message_delta","delta":{"stop_reason":"end_turn","stop_sequence":null},"usage":{"output_tokens":12}}'
    ev message_stop '{"type":"message_stop"}'
} > "$T/live.sse"
serve "sse:$S/text.sse" "slow:$T/live.sse:25"
pic ask 'live first' > /dev/null 2> "$T/askl.err" || fail "ask: $(cat "$T/askl.err")"
SESSL="$DB/$(q "SELECT id FROM pic_session")"
kill "$RP" # started again, so the phone's requests reach this model server
gone "$RP"
remote
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$SESSL"
send {"type":"sync","session":"$SESSL","seq":-1}
expect "running":false
cmd k-live-00000000001 {"type":"command","session":"$SESSL","key":"k-live-00000000001","payload":{"type":"prompt","message":"stream it"}}
expect "type":"live"
expect "status":"answered"
sleep 600
EOS
done_ok $PR live
q "SELECT json_extract(body, '\$[0].text') FROM pic_entry WHERE kind IN ('answer', 'assistant') ORDER BY seq DESC LIMIT 1" | tr -d '\n' > "$T/final.txt"
case "$(cat "$T/final.txt")" in "one two three four five six yyy"*"y é end.") ;; *) fail "live: the reply: $(head -c 80 "$T/final.txt")" ;; esac
grep '^<- {"type":"live"' "$T/ph1.run" | sed 's/^<- //' > "$T/live.lines"
{ printf '['; paste -sd, "$T/live.lines"; printf ']'; } > "$T/live.json"
lq() { "$SQLITE3" :memory: "WITH l(k, v) AS (SELECT key, value FROM json_each(readfile('$T/live.json'))) $1"; }
[ "$(lq 'SELECT count(*) FROM l')" -ge 4 ] || fail "live: values: $(lq 'SELECT count(*) FROM l')"
[ "$(lq "SELECT count(*) FROM l WHERE json_extract(v, '\$.session') != '$SESSL'")" = 0 ] || fail "live: session"
[ "$(lq "SELECT count(*) FROM l a JOIN l b ON b.k = a.k + 1 WHERE json_extract(b.v, '\$.payload.rev') <= json_extract(a.v, '\$.payload.rev')")" = 0 ] ||
    fail "live: rev does not rise: $(lq "SELECT group_concat(json_extract(v, '\$.payload.rev')) FROM l")"
[ "$(lq "SELECT count(*) FROM l WHERE substr(CAST(readfile('$T/final.txt') AS TEXT), json_extract(v, '\$.payload.offset') + 1,
    length(json_extract(v, '\$.payload.text'))) != json_extract(v, '\$.payload.text')")" = 0 ] || fail "live: a value is not the reply's text"
[ "$(lq "SELECT max(length(CAST(json_extract(v, '\$.payload.text') AS BLOB))) <= 8192 AND max(json_extract(v, '\$.payload.offset')) > 0 FROM l")" = 1 ] ||
    fail "live: not the last 8 KiB: $(lq "SELECT group_concat(json_extract(v, '\$.payload.offset')) FROM l")"
[ "$(lq "SELECT count(DISTINCT json_extract(v, '\$.payload.text')) = count(*) FROM l")" = 1 ] || fail "live: a value sent twice"
reply=$(grep -n '"type":"message_end","seq":[0-9]*,"message":{"role":"assistant"' "$T/ph1.run" | tail -1)
[ "$(grep '"type":"message_end"' "$T/ph1.run" | grep -c 'y é end\.')" = 1 ] || fail "live: the committed reply came more than once"
case "$reply" in *'y é end.'*) ;; *) fail "live: the committed reply is not last: $reply" ;; esac
lastlive=$(grep -n '^<- {"type":"live"' "$T/ph1.run" | tail -1 | cut -d: -f1)
[ "$lastlive" -lt "${reply%%:*}" ] || fail "live: a value after the committed reply"
rseq=$(printf '%s' "$reply" | sed 's/.*"seq":\([0-9]*\),"key".*/\1/')
[ "$(lq "SELECT count(*) FROM l WHERE json_extract(v, '\$.seq') >= $rseq")" = 0 ] || fail "live: a value not behind the reply ($rseq)"
ls "$(dirname "$DB")/$(basename "$DB").pic-leases/"*.live > /dev/null 2>&1 && fail "live: the file outlived the reply"
printf 'PASS: the reply streams to the phone as live values: rev rising, the last 8 KiB, gone when it is committed\n'
kill "$spid" 2> /dev/null
# Controls from the phone: the models and levels it can pick, a model and level for the next
# request (held by pic remote, then recorded by the request), the conversation's stats, its name,
# deleting it and undoing that, compaction (answered once, the same answer to its key again); a mark says where a sync starts to
# show five more requests; the status file names the phone and what it follows.
spid=
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" \
    "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
for k in 1 2 3 4 5 6 7; do
    if [ "$k" = 1 ]; then pic ask "turn $k" > /dev/null 2> "$T/askc.err" || fail "ask: $(cat "$T/askc.err")"
    else pic ask --session "$(q 'SELECT id FROM pic_session')" "turn $k" > /dev/null 2> "$T/askc.err" || fail "ask $k: $(cat "$T/askc.err")"; fi
done
SIDC=$(q "SELECT id FROM pic_session")
SESSC="$DB/$SIDC"
sed 's/"models":\[{"id":"m"}\]/"models":[{"id":"m"},{"id":"m2","reasoning":true}]/' "$PIC_MODELS_FILE" > "$T/models-c.json"
export PIC_MODELS_FILE="$T/models-c.json"
E2=$(q "SELECT min(seq) - 1 FROM pic_entry WHERE submission_id = (SELECT min(id) + 1 FROM pic_submission)")
pic profiles set quick --model fake/m --thinking low > /dev/null 2> "$T/prof.err" || fail "profile: $(cat "$T/prof.err")"
kill "$RP"
gone "$RP"
remote
script "$T/ph1" <<EOS
send {"type":"sync","session":"$SESSC","seq":-1}
expect {"type":"sync","session":"$SESSC","seq":
seen "payload":{"running":false,"earlier":$E2}
send {"type":"sync","session":"$SESSC","seq":$E2}
expect "text":"turn 2"
seen "payload":{"running":false,"earlier":0}
send {"type":"sync","session":"$SESSC","seq":0}
expect "text":"turn 1"
expect "payload":{"running":false}}
cmd k-ctl-models-00001 {"type":"command","session":"$SESSC","key":"k-ctl-models-00001","payload":{"type":"get_available_models","id":"am"}}
expect "id":"m2"
seen {"provider":"openrouter","env":"OPENROUTER_API_KEY","fix":["pic auth login openrouter --command 'COMMAND THAT PRINTS THE KEY'","pic auth login openrouter --api-key"]}
cmd k-ctl-levels-00001 {"type":"command","session":"$SESSC","key":"k-ctl-levels-00001","payload":{"type":"get_available_thinking_levels"}}
expect "command":"get_available_thinking_levels","success":true,"data":{"levels":[
cmd k-ctl-setmod-00001 {"type":"command","session":"$SESSC","key":"k-ctl-setmod-00001","payload":{"type":"set_model","provider":"fake","modelId":"m2"}}
expect "command":"set_model","success":true,"data":{"id":"m2"
cmd k-ctl-badmod-00001 {"type":"command","session":"$SESSC","key":"k-ctl-badmod-00001","payload":{"type":"set_model","provider":"fake","modelId":"nope"}}
expect "error":"Model not found: fake/nope"
cmd k-ctl-level-000001 {"type":"command","session":"$SESSC","key":"k-ctl-level-000001","payload":{"type":"set_thinking_level","level":"high"}}
expect "command":"set_thinking_level","success":true
cmd k-ctl-badlvl-00001 {"type":"command","session":"$SESSC","key":"k-ctl-badlvl-00001","payload":{"type":"set_thinking_level","level":"loud"}}
expect "error":"Invalid thinking level: loud
cmd k-ctl-state-000001 {"type":"command","session":"$SESSC","key":"k-ctl-state-000001","payload":{"type":"get_state"}}
expect "model":{"provider":"fake","id":"m2"},"thinkingLevel":"high"
cmd k-ctl-stats-000001 {"type":"command","session":"$SESSC","key":"k-ctl-stats-000001","payload":{"type":"get_session_stats"}}
expect "command":"get_session_stats","success":true,"data":{"sessionId":"$SIDC","userMessages":7
cmd k-ctl-name-0000001 {"type":"command","session":"$SESSC","key":"k-ctl-name-0000001","payload":{"type":"set_session_name","name":"  named from the phone "}}
expect "command":"set_session_name","success":true
cmd k-ctl-name-0000002 {"type":"command","session":"$SESSC","key":"k-ctl-name-0000002","payload":{"type":"set_session_name","name":"  "}}
expect "error":"Session name cannot be empty"
cmd k-ctl-delete-00001 {"type":"command","session":"$SESSC","key":"k-ctl-delete-00001","payload":{"type":"delete_session"}}
expect "key":"k-ctl-delete-00001","payload":{"type":"response","command":"delete_session","success":true}}
send {"type":"sessions","payload":{"workspace":"$DB"}}
expect {"type":"sessions","payload":{"workspace":"$DB","sessions":[]}}
cmd k-ctl-restore-0001 {"type":"command","session":"$SESSC","key":"k-ctl-restore-0001","payload":{"type":"restore_session"}}
expect "key":"k-ctl-restore-0001","payload":{"type":"response","command":"restore_session","success":true}}
send {"type":"sessions","payload":{"workspace":"$DB"}}
expect {"type":"sessions","payload":{"workspace":"$DB","sessions":[{"session":"$SESSC"
cmd k-ctl-compact-0001 {"type":"command","session":"$SESSC","key":"k-ctl-compact-0001","payload":{"type":"compact"}}
expect "key":"k-ctl-compact-0001","payload":{"type":"response","command":"compact"
send {"type":"command","session":"$SESSC","key":"k-ctl-compact-0001","payload":{"type":"compact"}}
waitcount "key":"k-ctl-compact-0001","payload":{"type":"response","command":"compact" 2
mark go-status
waitfor go-status-done
cmd k-ctl-prompt-00001 {"type":"command","session":"$SESSC","key":"k-ctl-prompt-00001","payload":{"type":"prompt","message":"on the chosen model"}}
seen "command":"prompt","success":true
seen :k-ctl-prompt-00001","status":"answered"
cmd k-ctl-state-000002 {"type":"command","session":"$SESSC","key":"k-ctl-state-000002","payload":{"type":"get_state"}}
expect "model":{"provider":"fake","id":"m2"},"thinkingLevel":"high"
cmd k-ctl-creds-000001 {"type":"command","session":"$SESSC","key":"k-ctl-creds-000001","payload":{"type":"get_credentials"}}
expect "command":"get_credentials","success":true,"data":{"credentials":[
seen "provider":"fake","label":"env","kind":"env"
seen "missing":[
cmd k-ctl-setkey-00001 {"type":"command","session":"$SESSC","key":"k-ctl-setkey-00001","payload":{"type":"set_credential","provider":"fake","label":"env"}}
expect "command":"set_credential","success":true,"data":{"provider":"fake","label":"env","persist":false}
cmd k-ctl-badkey-00001 {"type":"command","session":"$SESSC","key":"k-ctl-badkey-00001","payload":{"type":"set_credential","provider":"fake","label":"nosuch"}}
expect "error":"fake has no key named \"nosuch\""
cmd k-ctl-state-000003 {"type":"command","session":"$SESSC","key":"k-ctl-state-000003","payload":{"type":"get_state"}}
expect "credential":"fake:env"
cmd k-ctl-profs-000001 {"type":"command","session":"$SESSC","key":"k-ctl-profs-000001","payload":{"type":"get_profiles"}}
expect "profiles":[{"name":"quick","model":"fake/m","credential":null,"thinking":"low"}]
cmd k-ctl-setprof-0001 {"type":"command","session":"$SESSC","key":"k-ctl-setprof-0001","payload":{"type":"set_model","profile":"quick"}}
expect "command":"set_model","success":true,"data":{"id":"m"
cmd k-ctl-state-000004 {"type":"command","session":"$SESSC","key":"k-ctl-state-000004","payload":{"type":"get_state"}}
expect "model":{"provider":"fake","id":"m"},"thinkingLevel":"low"
EOS
i=0
until [ -e "$T/ph1/go-status" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "controls: $(cat "$T/ph1.run")"; sleep 0.05; done
i=0
until "$PIC" remote status --json > /dev/null && grep -qF "\"phones\":[{\"name\":\"Phone One\",\"session\":\"$SESSC\",\"visible\"" "$HOME/.pic/remote.status"; do
    i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "controls: the status file: $(cat "$HOME/.pic/remote.status")"; sleep 0.05
done
"$PIC" remote status --json | grep -qF "\"session\":\"$SESSC\"" || fail "controls: status --json: $("$PIC" remote status --json)"
touch "$T/ph1/go-status-done"
done_ok $PR controls
[ "$(q "SELECT name FROM pic_session WHERE id = '$SIDC'")" = 'named from the phone' ] || fail "controls: name: $(q 'SELECT name FROM pic_session')"
[ "$(q "SELECT model || ' ' || thinking FROM pic_submission WHERE request_key LIKE 'rc:%:k-ctl-prompt-00001'")" = 'fake/m2 high' ] ||
    fail "controls: the request's model: $(q "SELECT model, thinking FROM pic_submission WHERE request_key LIKE 'rc:%'")"
[ "$(q "SELECT model FROM pic_submission WHERE request_key NOT LIKE 'rc:%' ORDER BY id DESC LIMIT 1")" = fake/m ] || fail "controls: earlier requests"
! grep -aqF "$ANTHROPIC_API_KEY" "$T/ph1.run" || fail "controls: a key reached the phone"
for k in models creds; do # each provider pic remote has no key for, with the fix; never one it has
    grep -F "\"key\":\"k-ctl-$k-" "$T/ph1.run" | grep -F '"success":true' | head -1 | sed 's/^<- //' > "$T/missing-$k.json"
    [ "$("$SQLITE3" :memory: "SELECT count(*) FROM json_each(json(readfile('$T/missing-$k.json')), '\$.payload.data.missing')
        WHERE json_extract(value, '\$.provider') = 'openrouter'")" = 1 ] || fail "controls: $k: no openrouter in missing: $(cat "$T/missing-$k.json")"
    [ "$("$SQLITE3" :memory: "SELECT count(*) FROM json_each(json(readfile('$T/missing-$k.json')), '\$.payload.data.missing')
        WHERE json_extract(value, '\$.provider') IN ('anthropic', 'fake')")" = 0 ] || fail "controls: $k: a provider with a key is missing"
done
printf 'PASS: controls from the phone: models and levels, a choice the next request records, stats, the name, delete and undo, compaction once; the keys with their state and a key for the conversation, never a key itself; profiles; the providers pic remote has no key for, with the fix; marks say where earlier requests start; the status names the phone and its conversation\n'

# Lists carry each conversation's start (created_ms) as startedMs, unchanged by later messages
# (#114). Archiving from the phone takes it out of the lists until it is unarchived; a list asked
# with archived includes it, marked (#112).
CREATED=$(q "SELECT created_ms FROM pic_session WHERE id = '$SIDC'")
[ "$CREATED" != "$(q "SELECT updated_ms FROM pic_session WHERE id = '$SIDC'")" ] || fail "startedMs: no later message"
script "$T/ph1" <<EOS
send {"type":"sessions","payload":{"workspace":"$DB"}}
expect "session":"$SESSC","name":"named from the phone","workspace":
seen "startedMs":$CREATED
cmd k-arc-000000000001 {"type":"command","session":"$SESSC","key":"k-arc-000000000001","payload":{"type":"archive_session"}}
expect "command":"archive_session","success":true,"data":{"session":"$SESSC","archived":true,"archivedMs":
send {"type":"sessions","payload":{"workspace":"$DB"}}
expect {"type":"sessions","payload":{"workspace":"$DB","sessions":[]}}
send {"type":"sessions","payload":{"workspace":"$DB","archived":true}}
expect "archived":true
cmd k-arc-000000000002 {"type":"command","session":"$SESSC","key":"k-arc-000000000002","payload":{"type":"unarchive_session"}}
expect "command":"unarchive_session","success":true,"data":{"session":"$SESSC","archived":false,"archivedMs":null}
send {"type":"sessions"}
expect "type":"sessions","payload":{"sessions":[
EOS
done_ok $PR "archive from the phone"
grep '"type":"sessions","payload":{"sessions":\[' "$T/ph1.run" | tail -1 | grep -qF "\"session\":\"$SESSC\"" || fail "unarchive: not in the list"
grep '"type":"sessions","payload":{"sessions":\[' "$T/ph1.run" | tail -1 | grep -qF "\"startedMs\":$CREATED" || fail "startedMs: not in the global list"
[ "$(q "SELECT count(*) FROM pic_archive")" = 0 ] || fail "unarchive: row left"
printf 'PASS: lists carry startedMs; a phone archives a conversation out of its lists and back\n'

# Deleted conversations from the phone (#108): a list asked with trash includes the deleted ones,
# marked with when; restore_session brings one back and purge_session empties one for good, which
# the lists then leave out.
pic submit throwaway-1 "throwaway turn" > /dev/null 2> "$T/askt.err" || fail "submit: $(cat "$T/askt.err")"
pic cancel throwaway-1 > /dev/null 2>&1 || fail "cancel"
TID=$(q "SELECT session_id FROM pic_submission WHERE request_key = 'throwaway-1'")
TSESS="$DB/$TID"
script "$T/ph1" <<EOS
cmd k-trash-0000000001 {"type":"command","session":"$TSESS","key":"k-trash-0000000001","payload":{"type":"delete_session"}}
expect "command":"delete_session","success":true
send {"type":"sessions","payload":{"workspace":"$DB","trash":true}}
expect "deleted":true,"deletedMs":
send {"type":"sessions","payload":{"trash":true}}
expect "type":"sessions","payload":{"sessions":[
cmd k-trash-0000000002 {"type":"command","session":"$TSESS","key":"k-trash-0000000002","payload":{"type":"restore_session"}}
expect "command":"restore_session","success":true
cmd k-trash-0000000003 {"type":"command","session":"$TSESS","key":"k-trash-0000000003","payload":{"type":"purge_session"}}
expect "command":"purge_session","success":false,"error":"Delete it first"
cmd k-trash-0000000004 {"type":"command","session":"$TSESS","key":"k-trash-0000000004","payload":{"type":"delete_session"}}
expect "command":"delete_session","success":true
cmd k-trash-0000000005 {"type":"command","session":"$TSESS","key":"k-trash-0000000005","payload":{"type":"purge_session"}}
expect "command":"purge_session","success":true
send {"type":"sessions","payload":{"workspace":"$DB","trash":true}}
expect "type":"sessions","payload":{"workspace":"$DB","sessions":[
EOS
done_ok $PR "trash from the phone"
# the list goes again on each change: one of them, before the purge, shows it deleted
grep '"type":"sessions","payload":{"sessions":\[' "$T/ph1.run" | grep -F "\"session\":\"$TSESS\"" | grep -qF '"deleted":true,"deletedMs":' ||
    fail "trash: not in the global list with trash: $(grep '"type":"sessions","payload":{"sessions"' "$T/ph1.run" | head -c 600)"
grep "\"workspace\":\"$DB\",\"sessions\":" "$T/ph1.run" | tail -1 | grep -qF "$TSESS" && fail "purge: still listed"
[ -n "$(q "SELECT purged_ms FROM pic_trash WHERE session_id = '$TID'")" ] || fail "purge: not purged"
pic check > /dev/null || fail "purge: integrity"
printf 'PASS: a phone lists deleted conversations, restores one, and purges one for good\n'

# A deleted conversation that was archived first is in the lists asked with trash, global and for
# its workspace, both flags kept; archived alone and a plain list leave it out; restored, it is
# archived again (#117).
pic submit throwaway-2 "archived then deleted" > /dev/null 2> "$T/askt.err" || fail "submit: $(cat "$T/askt.err")"
pic cancel throwaway-2 > /dev/null 2>&1 || fail "cancel"
AID=$(q "SELECT session_id FROM pic_submission WHERE request_key = 'throwaway-2'")
ASESS="$DB/$AID"
script "$T/ph1" <<EOS
cmd k-arcdel-000000001 {"type":"command","session":"$ASESS","key":"k-arcdel-000000001","payload":{"type":"archive_session"}}
expect "command":"archive_session","success":true
cmd k-arcdel-000000002 {"type":"command","session":"$ASESS","key":"k-arcdel-000000002","payload":{"type":"delete_session"}}
expect "command":"delete_session","success":true
send {"type":"sessions","payload":{"workspace":"$DB","trash":true}}
expect "workspace":"$DB","sessions":[
send {"type":"sessions","payload":{"workspace":"$DB","archived":true}}
expect "workspace":"$DB","sessions":[
send {"type":"sessions","payload":{"workspace":"$DB"}}
expect "workspace":"$DB","sessions":[
send {"type":"sessions","payload":{"trash":true}}
expect "type":"sessions","payload":{"sessions":[
mark arcdel-lists
cmd k-arcdel-000000003 {"type":"command","session":"$ASESS","key":"k-arcdel-000000003","payload":{"type":"restore_session"}}
expect "command":"restore_session","success":true
send {"type":"sessions","payload":{"workspace":"$DB","archived":true}}
expect "workspace":"$DB","sessions":[
send {"type":"sessions","payload":{"workspace":"$DB"}}
expect "workspace":"$DB","sessions":[
EOS
done_ok $PR "archived then deleted"
wl() { grep "\"workspace\":\"$DB\",\"sessions\":" "$T/ph1.run" | sed -n "$1p"; }
row() { printf '%s\n' "$1" | grep -o "{\"session\":\"$ASESS\"[^}]*}"; }
r=$(row "$(wl 1)")
[ -n "$r" ] || fail "#117: a trash list of the workspace leaves out a deleted, archived conversation: $(wl 1 | head -c 400)"
printf '%s' "$r" | grep -qF '"archived":true' && printf '%s' "$r" | grep -qF '"deleted":true' || fail "#117: flags: $r"
[ -z "$(row "$(wl 2)")" ] || fail "#117: archived alone lists a deleted conversation"
[ -z "$(row "$(wl 3)")" ] || fail "#117: a plain list shows a deleted conversation"
g=$(grep '"type":"sessions","payload":{"sessions":\[' "$T/ph1.run" | grep -F "\"session\":\"$ASESS\"" | head -1)
[ -n "$g" ] || fail "#117: no global trash list has the deleted, archived conversation"
printf '%s' "$(row "$g")" | grep -qF '"archived":true' || fail "#117: global flags: $(row "$g")"
r=$(row "$(wl 4)")
[ -n "$r" ] && printf '%s' "$r" | grep -qF '"archived":true' && ! printf '%s' "$r" | grep -qF '"deleted":true' ||
    fail "#117: restored, not archived again: $(wl 4 | head -c 400)"
[ -z "$(row "$(wl 5)")" ] || fail "#117: restored to archived, yet in a plain list"
printf 'PASS: a deleted conversation that was archived is in the trash lists, global and per workspace, and archived again once restored\n'

# Files from the phone (#109): upload_begin, upload_chunk and upload_end over the lanes write the
# file under the workspace's .pic/uploads, synced, answered uploaded with its path; the same name
# and content again is the same file, other content a new name; a name with a path, a size over the
# cap, a wrong sha256 and a chunk out of order are refused and leave nothing; a device has at most 4
# uploads open; a prompt names its files, which must be uploads of that workspace.
UP="$(cd "$WS" && pwd -P)/.pic/uploads"
D1=$(printf 'hello, ' | base64); D2=$(printf 'phone file\n' | base64); D3=$(printf 'other text\n' | base64)
SUM=$(printf 'hello, phone file\n' | shasum -a 256 | cut -d' ' -f1)
SUM3=$(printf 'other text\n' | shasum -a 256 | cut -d' ' -f1)
pic submit files-1 "files turn" > /dev/null 2>&1 || fail "files: submit"
pic cancel files-1 > /dev/null 2>&1 || fail "files: cancel"
FID=$(q "SELECT session_id FROM pic_submission WHERE request_key = 'files-1'")
script "$T/ph1" <<EOS
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-notes-0000000001","name":"notes.txt","size":18,"mime":"text/plain"}}
send {"type":"upload_chunk","payload":{"id":"up-notes-0000000001","n":0,"data":"$D1"}}
send {"type":"upload_chunk","payload":{"id":"up-notes-0000000001","n":1,"data":"$D2"}}
send {"type":"upload_end","payload":{"id":"up-notes-0000000001","sha256":"$SUM"}}
expect {"type":"uploaded","payload":{"id":"up-notes-0000000001","path":".pic/uploads/notes.txt"}}
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-notes-0000000002","name":"notes.txt","size":18,"mime":"text/plain"}}
send {"type":"upload_chunk","payload":{"id":"up-notes-0000000002","n":0,"data":"$D1"}}
send {"type":"upload_chunk","payload":{"id":"up-notes-0000000002","n":1,"data":"$D2"}}
send {"type":"upload_end","payload":{"id":"up-notes-0000000002","sha256":"$SUM"}}
expect {"type":"uploaded","payload":{"id":"up-notes-0000000002","path":".pic/uploads/notes.txt"}}
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-notes-0000000003","name":"notes.txt","size":11,"mime":"text/plain"}}
send {"type":"upload_chunk","payload":{"id":"up-notes-0000000003","n":0,"data":"$D3"}}
send {"type":"upload_end","payload":{"id":"up-notes-0000000003","sha256":"$SUM3"}}
expect {"type":"uploaded","payload":{"id":"up-notes-0000000003","path":".pic/uploads/notes-2.txt"}}
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-bad-00000000001","name":"../escape.txt","size":3,"mime":"text/plain"}}
expect "key":"up-bad-00000000001","payload":{"code":"bad_message"
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-bad-00000000002","name":"big.bin","size":999999999,"mime":"application/octet-stream"}}
expect "key":"up-bad-00000000002","payload":{"code":"too_large"
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-bad-00000000003","name":"wrong.txt","size":11,"mime":"text/plain"}}
send {"type":"upload_chunk","payload":{"id":"up-bad-00000000003","n":0,"data":"$D3"}}
send {"type":"upload_end","payload":{"id":"up-bad-00000000003","sha256":"$SUM"}}
expect "key":"up-bad-00000000003","payload":{"code":"bad_upload"
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-bad-00000000004","name":"order.txt","size":18,"mime":"text/plain"}}
send {"type":"upload_chunk","payload":{"id":"up-bad-00000000004","n":1,"data":"$D2"}}
expect "key":"up-bad-00000000004","payload":{"code":"bad_upload"
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-many-0000000001","name":"a.txt","size":1,"mime":"text/plain"}}
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-many-0000000002","name":"b.txt","size":1,"mime":"text/plain"}}
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-many-0000000003","name":"c.txt","size":1,"mime":"text/plain"}}
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-many-0000000004","name":"d.txt","size":1,"mime":"text/plain"}}
send {"type":"upload_begin","session":"$DB/$FID","payload":{"id":"up-many-0000000005","name":"e.txt","size":1,"mime":"text/plain"}}
expect "key":"up-many-0000000005","payload":{"code":"quota"
cmd k-files-0000000001 {"type":"command","session":"$DB/$FID","key":"k-files-0000000001","payload":{"type":"prompt","message":"look","files":["../../etc/passwd"]}}
expect "key":"k-files-0000000001","payload":{"code":"bad_command"
cmd k-files-0000000002 {"type":"command","session":"$DB/$FID","key":"k-files-0000000002","payload":{"type":"prompt","message":"look at it","files":[".pic/uploads/notes.txt"]}}
expect "command":"prompt","success":true
EOS
done_ok $PR "files"
[ "$(cat "$UP/notes.txt")" = "hello, phone file" ] || fail "files: notes.txt: $(cat "$UP/notes.txt" 2>&1)"
[ "$(cat "$UP/notes-2.txt")" = "other text" ] || fail "files: notes-2.txt"
for f in escape.txt big.bin wrong.txt order.txt; do [ ! -e "$UP/$f" ] && [ ! -e "$UP/../$f" ] || fail "files: $f was written"; done
[ "$(ls -A "$UP" | grep -c 'up-bad\|up-notes')" = 0 ] || fail "files: a partial file is left: $(ls -A "$UP")"
q "SELECT content FROM pic_submission WHERE request_key = 'rc:$DEV1B:k-files-0000000002'" | grep -qF '[attached: .pic/uploads/notes.txt]' ||
    fail "files: the prompt does not name its file: $(q "SELECT content FROM pic_submission WHERE request_key LIKE 'rc:%k-files%'")"
i=0; until pic sessions delete "$FID" > /dev/null 2>&1; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "files: cannot delete"; sleep 0.05; done
printf 'PASS: files from the phone: chunked, synced, de-duplicated, bounded and named by the prompt\n'

# A phone renames a device (#111): the name as pairing cleans it (control characters out, trimmed),
# the device list sent to every phone in a session, the terminal's list the same; an empty name or
# an unknown device is refused.
script "$T/ph1" <<EOS
send {"type":"rename_device","payload":{"device":"remote:$DEV1B","name":"  Phone\u0007 Uno  "}}
expect "name":"Phone Uno"
send {"type":"rename_device","payload":{"device":"$DEV1B","name":"   "}}
expect "code":"bad_message"
send {"type":"rename_device","payload":{"device":"remote:AAAAAAAAAAAAAAAAAAAAAA","name":"x"}}
expect "code":"no_device"
EOS
done_ok $PR "rename"
"$PIC" remote devices | grep -q 'Phone Uno' || fail "rename: the terminal's list: $("$PIC" remote devices)"
script "$T/ph1" <<EOS
send {"type":"rename_device","payload":{"device":"$DEV1B","name":"Phone One"}}
expect "name":"Phone One"
EOS
done_ok $PR "rename back"
printf 'PASS: a phone renames a device; every phone and the terminal see the new name\n'
kill "$spid" 2> /dev/null
export PIC_MODELS_FILE="$T/models$n.json"

# Images from the phone: pic says it takes them; a prompt with an image is admitted with it (the
# model gets it, the journal keeps it as a pasted one); the phone's events carry each image without
# its bytes, which it asks for by entry and index; a steer carries its image through the inbox; an
# image over several records arrives whole, and pic acknowledges what it read, so the relay is not
# left holding it; a new conversation starts with one; and what is not an image is refused.
spid=
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/bash_hold.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
sed 's/{"id":"m"}/{"id":"m","input":["text","image"]}/' "$PIC_MODELS_FILE" > "$T/models-see.json"
export PIC_MODELS_FILE="$T/models-see.json"
pic ask 'image first' > /dev/null 2> "$T/aski.err" || fail "ask: $(cat "$T/aski.err")"
SIDI=$(q "SELECT id FROM pic_session")
SESSI="$DB/$SIDI"
kill "$RP"
gone "$RP"
remote
PNG_B64='iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg=='
GIF_B64='R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7'
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "features":["images","asks","permissions"]
send {"type":"sync","session":"$SESSI","seq":-1}
expect "running":false
cmd k-img-bad-00000001 {"type":"command","session":"$SESSI","key":"k-img-bad-00000001","payload":{"type":"prompt","message":"not one","images":[{"type":"image","data":"aGVsbG8=","mimeType":"image/png"}]}}
expect {"type":"error","key":"k-img-bad-00000001","payload":{"code":"bad_command"
cmd k-img-0000000000001 {"type":"command","session":"$SESSI","key":"k-img-0000000000001","payload":{"type":"prompt","message":"look at this","images":[{"type":"image","data":"$PNG_B64","mimeType":"image/png"}]}}
expect {"type":"text","text":"look at this"},{"type":"image","mimeType":"image/png","index":0,"bytes":70}]
seen "command":"prompt","success":true
seen :k-img-0000000000001","status":"answered"
sleep 300
EOS
done_ok $PR "image prompt"
grep -qF "$PNG_B64" "$LOG/2.req" || fail "image prompt: the model did not get the image"
ISEQ=$(q "SELECT seq FROM pic_entry WHERE kind = 'user' AND body = 'look at this'")
[ -n "$ISEQ" ] || fail "image prompt: no entry"
[ "$(q "SELECT count(*) FROM pic_attachment a JOIN pic_image i ON i.hash = a.image WHERE a.entry_seq = $ISEQ AND i.mime = 'image/png' AND i.width = 1")" = 1 ] ||
    fail "image prompt: attachments: $(q 'SELECT entry_seq, queued_id, ordinal FROM pic_attachment')"
[ "$(q "SELECT count(*) FROM pic_submission WHERE request_key LIKE 'rc:%:k-img-bad-00000001'")" = 0 ] || fail "bad image: admitted"
grep '^<- ' "$T/ph1.run" | grep -qF "$PNG_B64" && fail "image prompt: an event carried the image's bytes"
script "$T/ph1" <<EOS
send {"type":"image","session":"$SESSI","seq":$ISEQ,"payload":{"index":0}}
expect {"type":"image","session":"$SESSI","seq":$ISEQ,"payload":{"index":0,"mimeType":"image/png","data":"$PNG_B64"}}
send {"type":"image","session":"$SESSI","seq":$ISEQ,"payload":{"index":3}}
expect "payload":{"index":3,"error":"no_image"}
send {"type":"image","session":"$SESSI","seq":1,"payload":{"index":0}}
expect "payload":{"index":0,"error":"no_image"}
EOS
done_ok $PR "image fetch"
"$PIC" --db "$DB" attach --session "$SIDI" --no-follow > "$T/attachi.out" 2> "$T/attachi.err" || fail "attach: $(cat "$T/attachi.err")"
grep -qF '{"type":"text","text":"look at this"},{"type":"image","data":"'"$PNG_B64"'","mimeType":"image/png"}]' "$T/attachi.out" ||
    fail "attach: the image is not in the user message: $(grep -F 'look at this' "$T/attachi.out" | head -c 400)"
printf 'PASS: a prompt from the phone with an image: the model gets it, the journal keeps it; events name it, the phone asks for its bytes; not an image is refused\n'

rm -f "$WS/started" "$WS/release"
pic ask --session "$SIDI" 'hold on' > "$T/holdi.out" 2> "$T/holdi.err" &
HP=$!
bg $HP
i=0
until [ -e "$WS/started" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "hold: did not start: $(cat "$T/holdi.err")"; sleep 0.05; done
script "$T/ph1" <<EOS
send {"type":"sync","session":"$SESSI","seq":-1}
expect "running":true
cmd k-img-steer-000001 {"type":"command","session":"$SESSI","key":"k-img-steer-000001","payload":{"type":"prompt","message":"and this","streamingBehavior":"steer","images":[{"type":"image","data":"$GIF_B64","mimeType":"image/gif"}]}}
expect {"type":"ack","key":"k-img-steer-000001"
mark go-release
expect "status":"answered"
EOS
i=0
until [ -e "$T/ph1/go-release" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "image steer: no ack: $(cat "$T/ph1.run")"; sleep 0.05; done
touch "$WS/release"
done_ok $PR "image steer"
gone $HP
grep -qF "$GIF_B64" "$LOG/4.req" || fail "image steer: the model did not get the image"
[ "$(q "SELECT count(*) FROM pic_attachment a JOIN pic_entry e ON e.seq = a.entry_seq WHERE e.body = 'and this'")" = 1 ] ||
    fail "image steer: attachments: $(q 'SELECT entry_seq, queued_id, ordinal FROM pic_attachment')"
printf 'PASS: a steer from the phone with an image reaches the running request with it\n'

# Over 300 KB: about thirty records, posted while pic reads; it acknowledges them as it goes.
B64CMD=$(command -v base64)
{ printf '%s' "$PNG_B64" | "$B64CMD" -d 2> /dev/null || printf '%s' "$PNG_B64" | "$B64CMD" -D; } > "$T/dot.png"
{ cat "$T/dot.png"; head -c 320000 /dev/zero | tr '\0' 'x'; } > "$T/big.png"
printf '{"type":"command","session":"%s","key":"k-img-big-00000001","payload":{"type":"prompt","message":"big one","images":[{"type":"image","data":"%s","mimeType":"image/png"}]}}\n' \
    "$SESSI" "$("$B64CMD" < "$T/big.png" | tr -d '\n')" > "$T/big.json"
script "$T/ph1" <<EOS
cmdfile k-img-big-00000001 $T/big.json
expect "key":"k-img-big-00000001","session":"$SESSI","payload":{"type":"response","command":"prompt","success":true
EOS
done_ok $PR "big image"
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-img-big-00000001'" answered
[ "$(q "SELECT i.sz FROM pic_attachment a JOIN pic_image i ON i.hash = a.image JOIN pic_entry e ON e.seq = a.entry_seq WHERE e.body = 'big one'")" = "$(wc -c < "$T/big.png" | tr -d ' ')" ] ||
    fail "big image: stored: $(q 'SELECT a.entry_seq, i.sz FROM pic_attachment a JOIN pic_image i ON i.hash = a.image')"
i=0
until state | grep -qF ' up 0"'; do
    i=$((i + 1))
    [ "$i" -lt $TRIES ] || fail "big image: the relay still holds what pic read: $(state)"
    sleep 0.05
done
printf 'PASS: an image over many records arrives whole, and pic acknowledges what it read\n'

W3=$DB
script "$T/ph1" <<EOS
cmd k-img-new-00000001 {"type":"command","session":"+$W3","key":"k-img-new-00000001","payload":{"type":"prompt","message":"","images":[{"type":"image","data":"$PNG_B64","mimeType":"image/png"}]}}
expect "key":"k-img-new-00000001","session":"$W3/
EOS
done_ok $PR "image new conversation"
grep -F '"key":"k-img-new-00000001"' "$T/ph1.run" | grep -qF '"command":"prompt","success":true' || fail "image new conversation: $(cat "$T/ph1.run")"
[ "$(q "SELECT count(*) FROM pic_attachment a JOIN pic_entry e ON e.seq = a.entry_seq JOIN pic_submission u ON u.id = e.submission_id
    WHERE u.request_key LIKE 'rc:%:k-img-new-00000001'")" = 1 ] || fail "image new conversation: attachments"
printf 'PASS: a new conversation from the phone starts with an image and no text\n'
kill "$spid" 2> /dev/null

# Notifications: a phone's subscription, sealed in its row, gets one line when a request ends (the
# conversation's title, the reply's first line), as its notify and remote.notify allow, and none
# while the page is showing; a push service that says the subscription is gone ends it. pic
# remote's look at the user database is slowed (2.5 s each), so remote.notify is seen as it is when
# a request ends, never as a look made before had it.
spid=
serve "sse:$S/text.sse"
pic ask 'push first' > /dev/null 2> "$T/askp.err" || fail "ask: $(cat "$T/askp.err")"
SIDP=$(q "SELECT id FROM pic_session")
SESSP="$DB/$SIDP"
kill "$RP"
gone "$RP"
export PIC_TEST_RC_JOB_MS="reading the paired devices and workspaces:2500"
remote
unset PIC_TEST_RC_JOB_MS
mkdir "$T/plog"
"$SERVER" "$T/pport" "$T/plog" 3600 status:201:- status:201:- status:201:- status:410:- status:201:- &
bg $!
i=0; until [ -s "$T/pport" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "push service did not start"; sleep 0.05; done
EP="http://127.0.0.1:$(cat "$T/pport")/push/ph1"
pushes() { ls "$T/plog" | grep -c '\.req$' || true; }
# Every request of this run's journals over, and pic remote past their ends: a request an earlier
# case left running (its provider gone, retrying) would otherwise end here and be notified too.
settle() {
    for f in "$T"/*.sqlite $(find "$T" -path '*/.pic/journal.sqlite' 2> /dev/null); do
        i=0
        while :; do
            running=$("$SQLITE3" -cmd ".timeout 10000" "$f" "SELECT count(*) FROM pic_submission WHERE status = 'admitted'" 2> /dev/null || :)
            [ -z "$running" ] || [ "$running" = 0 ] && break
            i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "settle: $f still runs a request"; sleep 0.05
        done
    done
    sleep 2
}
settle
none_for() { # MS: no push arrives for that long
    sleep "$1"
    [ "$(pushes)" = "$2" ] || fail "push: $(pushes) pushes, not $2"
}
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "session":"$SESSP"
send {"type":"push","payload":{"subscription":{"endpoint":"https://10.0.0.1/x","keys":{"p256dh":"AAAA","auth":"AAAA"}}}}
expect "code":"bad_message"
send $("$PHONE" "$T/ph1" pushkeys "$EP")
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR "push: subscribe"
"$PIC" remote devices --json | grep -qF '"name":"Phone One","pairedMs"' || fail "push: devices"
i=0 # the row is written by a job of the user database, after the pong
until "$PIC" remote devices --json | grep -F '"notify":"all"' > /dev/null; do
    i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "push: notify: $("$PIC" remote devices --json)"; sleep 0.05
done
uq "SELECT sealed FROM picu_remote_device" | grep -qF 'push/ph1' && fail "push: the subscription is not sealed"
# A request at the terminal ends: one push, its line decrypted as the phone's browser does.
pic ask --session "$SIDP" 'from the desk' > /dev/null 2> "$T/askp2.err" || fail "ask: $(cat "$T/askp2.err")"
await "$T/plog/1.req" 'Content-Length'
"$PHONE" "$T/ph1" pushread "$T/plog/1.req" > "$T/push1.json" || fail "push: does not open"
# The title is the conversation's: its first prompt's first line, as no name was given.
[ "$("$SQLITE3" :memory: "SELECT json_extract(readfile('$T/push1.json'), '\$.v') || '|' || json_extract(readfile('$T/push1.json'), '\$.title') || '|' ||
    json_extract(readfile('$T/push1.json'), '\$.body') || '|' || json_extract(readfile('$T/push1.json'), '\$.session')")" = "1|push first|Hello, \"world\"|$SESSP" ] ||
    fail "push: plaintext: $(cat "$T/push1.json")"
[ "$("$SQLITE3" :memory: "SELECT json_extract(readfile('$T/push1.json'), '\$.seq') = (SELECT 0)")" = 0 ] || fail "push: no seq"
grep -qF 'TTL: 3600' "$T/plog/1.req" && grep -qF 'Urgency: normal' "$T/plog/1.req" && grep -q '^Topic: [A-Za-z0-9_-]\{22\}' "$T/plog/1.req" &&
    grep -qF 'Authorization: vapid t=' "$T/plog/1.req" || fail "push: headers: $(head -12 "$T/plog/1.req")"
grep -aqF 'from the desk' "$T/plog/1.req" && fail "push: the prompt reached the push service"
printf 'PASS: a request that ends sends the phone one sealed line: the title, the reply'"'"'s first line, the conversation\n'
# notify remote: a request at the terminal sends nothing; one from the phone does. The choice holds
# from the message on, even while another process holds the user database past pic remote's write
# of it (here 6 s): the write is tried again, the choice never put back.
rm -f "$T/uhold.in"
mkfifo "$T/uhold.in"
"$SQLITE3" "$HOME/.pic/pic.sqlite" < "$T/uhold.in" > "$T/uhold.out" 2>&1 &
UHOLD=$!
bg $UHOLD
exec 5> "$T/uhold.in"
printf 'BEGIN IMMEDIATE; UPDATE picu_setting SET updated_ms = updated_ms;\nSELECT 1;\n' >&5
await "$T/uhold.out" 1
script "$T/ph1" <<EOS
send $("$PHONE" "$T/ph1" pushkeys "$EP" remote)
send {"type":"ping"}
expect {"type":"pong"}
sleep 6000
EOS
done_ok $PR "push: remote"
printf 'COMMIT;\n' >&5
exec 5>&-
gone $UHOLD
pic ask --session "$SIDP" 'desk again' > /dev/null 2> "$T/askp3.err" || fail "ask: $(cat "$T/askp3.err")"
none_for 1.5 1
script "$T/ph1" <<EOS
cmd k-push-00000000001 {"type":"command","session":"$SESSP","key":"k-push-00000000001","payload":{"type":"prompt","message":"from the phone"}}
expect "command":"prompt","success":true
EOS
done_ok $PR "push: phone prompt"
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-push-00000000001'" answered
await "$T/plog/2.req" 'Content-Length'
"$PHONE" "$T/ph1" pushread "$T/plog/2.req" | grep -qF '"body":"Hello, \"world\""' || fail "push: remote: $("$PHONE" "$T/ph1" pushread "$T/plog/2.req")"
printf 'PASS: a phone that asks only for its own requests is not sent the terminal'"'"'s\n'
# remote.notify off: nothing; the page showing: nothing; hidden again: a push.
"$PIC" settings remote.notify off > /dev/null
script "$T/ph1" <<EOS
cmd k-push-00000000002 {"type":"command","session":"$SESSP","key":"k-push-00000000002","payload":{"type":"prompt","message":"muted"}}
expect "command":"prompt","success":true
EOS
done_ok $PR "push: off"
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-push-00000000002'" answered
none_for 1.5 2
"$PIC" settings remote.notify all > /dev/null
script "$T/ph1" <<EOS
send {"type":"presence","payload":{"visible":true}}
cmd k-push-00000000003 {"type":"command","session":"$SESSP","key":"k-push-00000000003","payload":{"type":"prompt","message":"looking"}}
expect "command":"prompt","success":true
waitfor $T/go-hidden
send {"type":"presence","payload":{"visible":false}}
cmd k-push-00000000004 {"type":"command","session":"$SESSP","key":"k-push-00000000004","payload":{"type":"prompt","message":"away"}}
expect "command":"prompt","success":true
EOS
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-push-00000000003'" answered
none_for 1.5 2
touch "$T/go-hidden"
done_ok $PR "push: presence"
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-push-00000000004'" answered
await "$T/plog/3.req" 'Content-Length'
printf 'PASS: no notification while remote.notify is off or the page is showing; one once it is hidden\n'
# The push service answers 410: the subscription is gone from the row, and nothing more is sent.
script "$T/ph1" <<EOS
cmd k-push-00000000005 {"type":"command","session":"$SESSP","key":"k-push-00000000005","payload":{"type":"prompt","message":"gone"}}
expect "command":"prompt","success":true
EOS
done_ok $PR "push: gone"
await "$T/plog/4.req" 'Content-Length'
await "$RO" 'notifications to Phone One ended'
i=0 # its row rewritten by a job of the user database
while "$PIC" remote devices --json | grep -qF '"notify":"'; do
    i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "push: gone: still subscribed: $("$PIC" remote devices --json)"; sleep 0.05
done
script "$T/ph1" <<EOS
cmd k-push-00000000006 {"type":"command","session":"$SESSP","key":"k-push-00000000006","payload":{"type":"prompt","message":"after"}}
expect "command":"prompt","success":true
EOS
done_ok $PR "push: after gone"
until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-push-00000000006'" answered
none_for 1.5 4
printf 'PASS: a subscription the push service says is gone ends; nothing more is sent to it\n'
# Loops with the terminal closed (docs/design/wakes.md): pic remote fires a due loop and starts its
# request; the phone sees how many loops a conversation has, lists them and pauses, resumes and
# stops one; one of another conversation is refused; a loop that comes to need a person is one
# notification.
mkdir "$T/plog2"
"$SERVER" "$T/pport2" "$T/plog2" 300 status:201:- status:201:- status:201:- status:201:- status:201:- &
bg $!
i=0; until [ -s "$T/pport2" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "push service 2 did not start"; sleep 0.05; done
EP2="http://127.0.0.1:$(cat "$T/pport2")/push/ph1"
script "$T/ph1" <<EOS
send $("$PHONE" "$T/ph1" pushkeys "$EP2")
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR "loops: subscribe"
pic loop 5m loop from the remote > "$T/loop.out" 2>&1 || fail "loops: create: $(cat "$T/loop.out")"
SIDL=$(q "SELECT session_id FROM pic_wake")
SESSL="$DB/$SIDL"
until_sql "SELECT status FROM pic_submission WHERE request_key = 'inbox:wake:1:1'" answered
await "$T/plog2/1.req" 'Content-Length'
script "$T/ph1" <<EOS
send {"type":"sessions"}
expect "title":"loop from the remote","preview":"Hello, \\"world\\"","state":"idle","workspaceName":"$(basename "$WS")","loops":1}
cmd k-loop-list-000001 {"type":"command","session":"$SESSL","key":"k-loop-list-000001","payload":{"type":"get_wakes"}}
expect "command":"get_wakes","success":true,"data":{"wakes":[{"id":1,"name":"L1","kind":"loop"
cmd k-loop-pause-00001 {"type":"command","session":"$SESSL","key":"k-loop-pause-00001","payload":{"type":"pause_wake","id":"L1"}}
expect "state":"paused","why":"paused from a phone"
cmd k-loop-other-00001 {"type":"command","session":"$SESSP","key":"k-loop-other-00001","payload":{"type":"stop_wake","id":"L1"}}
expect "error":"no loop L1 in this conversation"
cmd k-loop-resume-0001 {"type":"command","session":"$SESSL","key":"k-loop-resume-0001","payload":{"type":"resume_wake","id":"L1"}}
expect "command":"resume_wake","success":true,"data":{"wakes":[{"id":1,"name":"L1","kind":"loop"
EOS
done_ok $PR "loops: phone"
[ "$(q "SELECT state FROM pic_wake")" = active ] || fail "loops: resume: $(q 'SELECT state, why FROM pic_wake')"
q "UPDATE pic_wake SET state = 'needs', why = 'its message was refused: a test', updated_ms = updated_ms + 1000"
await "$T/plog2/2.req" 'Content-Length'
"$PHONE" "$T/ph1" pushread "$T/plog2/2.req" | grep -qF '"body":"Loop L1 needs you: its message was refused: a test"' ||
    fail "loops: push: $("$PHONE" "$T/ph1" pushread "$T/plog2/2.req")"
# a loop the model asked for: the phone starts it
q "UPDATE pic_wake SET state = 'needs', why = 'waiting for your OK', options = json_set(coalesce(options, '{}'), '\$.approval', 'asked')"
script "$T/ph1" <<EOS
cmd k-loop-approve-001 {"type":"command","session":"$SESSL","key":"k-loop-approve-001","payload":{"type":"approve_wake","id":"L1"}}
expect "command":"approve_wake","success":true,"data":{"wakes":[{"id":1,"name":"L1","kind":"loop"
EOS
done_ok $PR "loops: approve"
[ "$(q "SELECT state, json_extract(options, '\$.approval') FROM pic_wake")" = "active|approved" ] || fail "loops: approve: $(q 'SELECT state, options FROM pic_wake')"
script "$T/ph1" <<EOS
cmd k-loop-stop-000001 {"type":"command","session":"$SESSL","key":"k-loop-stop-000001","payload":{"type":"stop_wake","id":"L1"}}
expect "command":"stop_wake","success":true,"data":{"wakes":[],"nowMs":
cmd k-loop-stop-000002 {"type":"command","session":"$SESSL","key":"k-loop-stop-000002","payload":{"type":"stop_wake","id":"L1"}}
expect "command":"stop_wake","success":true
EOS
done_ok $PR "loops: stop"
sleep 1.5
[ "$(ls "$T/plog2" | grep -c '\.req$')" = 2 ] || fail "loops: $(ls "$T/plog2") pushes, not 2"
pic check > /dev/null || fail "loops: integrity"
printf 'PASS: pic remote fires loops with the terminal closed; the phone lists, pauses, resumes and stops them; one that needs you is a notification\n'
# Asks (docs/dev/asks.md): a question the conversation waits on reaches the phone as an ask record
# and one notification in pic's own words; the list counts it and marks the row attention;
# get_state carries it. The phone answers with the command answer under the key ask-ID: an answer
# that is not one is bad_command, the first answer is answered and a resend of its key gets the
# same, a later one already_answered with the one that stands; every phone hears ask_settled with
# who answered. A question that expires unanswered is ask_settled as expired.
NOW=$(($(date +%s) * 1000))
AID=askaskaskaskaskaskask1
q "INSERT INTO pic_ask(id, ask_key, session_id, kind, title, spec, created_ms, expires_ms, state, version) VALUES('$AID', 'test:1', '$SIDL', 'select', 'Which branch?', '{\"options\":[{\"label\":\"main\",\"default\":true},{\"label\":\"dev\"}]}', $NOW, $NOW + 600000, 'open', (SELECT coalesce(max(version), 0) + 1 FROM pic_ask))"
await "$T/plog2/3.req" 'Content-Length'
"$PHONE" "$T/ph1" pushread "$T/plog2/3.req" | grep -qF '"body":"loop from the remote needs your answer"' ||
    fail "asks: push: $("$PHONE" "$T/ph1" pushread "$T/plog2/3.req")"
script "$T/ph1" <<EOS
seen {"type":"ask","session":"$SESSL","payload":{"id":"$AID","kind":"select","title":"Which branch?"
seen "options":[{"label":"main","default":true},{"label":"dev"}]
send {"type":"sessions"}
expect "state":"attention","workspaceName":"$(basename "$WS")","asks":1}
cmd k-ask-state-000001 {"type":"command","session":"$SESSL","key":"k-ask-state-000001","payload":{"type":"get_state"}}
expect "asks":[{"id":"$AID",
send {"type":"command","session":"$SESSL","key":"k-ask-answer-00000","payload":{"type":"answer","id":"nosuchquestionatall000","value":"dev"}}
expect "command":"answer","success":false,"error":"no such question in this conversation"
send {"type":"command","session":"$SESSL","key":"k-ask-answer-00001","payload":{"type":"answer","id":"$AID","value":"other"}}
expect "command":"answer","success":false,"error":"a select is answered with one of its labels"
send {"type":"command","session":"$SESSL","key":"k-ask-answer-00002","payload":{"type":"answer","id":"$AID","value":"$(printf 'z%.0s' $(seq 1 4001))"}}
expect "code":"bad_command"
send {"type":"command","session":"$SESSL","key":"ask-$AID","payload":{"type":"answer","id":"$AID","value":"dev"}}
expect "command":"answer","success":true,"data":{"result":"answered","id":"$AID","value":"dev","by":{"kind":"phone","device":"Phone One","deviceId":"remote:$DEV1B"}}
send {"type":"command","session":"$SESSL","key":"ask-$AID","payload":{"type":"answer","id":"$AID","value":"dev"}}
expect "command":"answer","success":true,"data":{"result":"answered","id":"$AID","value":"dev","by":{"kind":"phone","device":"Phone One","deviceId":"remote:$DEV1B"}}
send {"type":"command","session":"$SESSL","key":"k-ask-answer-00003","payload":{"type":"answer","id":"$AID","value":"main"}}
expect "data":{"result":"already_answered","id":"$AID","value":"dev","by":{"kind":"phone","device":"Phone One","deviceId":"remote:$DEV1B"}}
seen {"type":"ask_settled","session":"$SESSL","payload":{"id":"$AID","value":"dev","by":{"kind":"phone","device":"Phone One","deviceId":"remote:$DEV1B"}}}
EOS
done_ok $PR "asks: phone"
[ "$(q "SELECT state, answer, answered_by LIKE 'remote:%' FROM pic_ask WHERE id = '$AID'")" = 'answered|"dev"|1' ] || fail "asks: row: $(q "SELECT * FROM pic_ask WHERE id = '$AID'")"
NOW=$(($(date +%s) * 1000))
q "INSERT INTO pic_ask(id, ask_key, session_id, kind, title, created_ms, expires_ms, state, version) VALUES('askaskaskaskaskaskask2', 'test:2', '$SIDL', 'confirm', 'Soon gone?', $NOW, $NOW + 2000, 'open', (SELECT max(version) + 1 FROM pic_ask))"
script "$T/ph1" <<EOS
seen {"type":"ask_settled","session":"$SESSL","payload":{"id":"askaskaskaskaskaskask2","value":null,"by":{"kind":"expired","device":null,"deviceId":null}}}
EOS
done_ok $PR "asks: expired"
sleep 1.5
[ "$(ls "$T/plog2" | grep -c '\.req$')" = 4 ] || fail "asks: $(ls "$T/plog2") pushes, not 4"
printf 'PASS: a question reaches the phone as an ask and a notification, is counted in the list and in get_state, and is answered once from the phone; every phone hears how it settled\n'
# The asks fixture, test/pic/remote-asks.json: the records a phone sees about a question, as pic
# wrote them to the phone above (one record a line, nothing reformatted). pic-relay copies the file
# byte for byte, so its page is tested against pic's own records. Ids, times, the journal's path, the
# conversation's id and the device's id are fixed in it. PIC_UPDATE_FIXTURES=1 rewrites it.
FXD=$here/remote-asks.json
FXN=$(($(date +%s) * 1000))
FXC1=fxconfirmyes0000000001 FXC2=fxconfirmno00000000002 FXS=fxselect00000000000003 FXI=fxinput000000000000004
FXD0=fxdismiss0000000000005 FXX=fxexpire00000000000006 FXW=fxcancel00000000000007 FXK=fxwakeloop000000000008
FXT=fxterminal000000000009 FXA=fxattach00000000000010 FXR=fxrpc00000000000000011 FXG=fxunknown0000000000012
for id in $FXC1 $FXC2 $FXS $FXI $FXD0 $FXX $FXW $FXK $FXT $FXA $FXR $FXG; do [ "${#id}" = 22 ] || fail "asks fixture: $id is not 22 characters"; done
q "INSERT INTO pic_submission(request_key, content, status, session_id) VALUES('fx:run', '{}', 'answered', '$SIDL')"
FXSUB=$(q "SELECT id FROM pic_submission WHERE request_key = 'fx:run'")
fx_ask() { # ID KIND TITLE BODY SPEC EXPIRES [STATE [ANSWER BY [KEY]]]: ANSWER is JSON text
    fxa=NULL fxms=NULL
    [ -z "${8:-}" ] || { fxa="'$8'"; fxms=$FXN; }
    q "INSERT INTO pic_ask(id, ask_key, session_id, submission_id, kind, title, body, spec, created_ms, expires_ms, state, answer, answered_by, answered_ms, version) VALUES('$1', '${10:-test:fx:$1}', '$SIDL', $FXSUB, '$2', '$3', $4, $5, $FXN, $6, '${7:-open}', $fxa, ${9:-NULL}, $fxms, (SELECT coalesce(max(version), 0) + 1 FROM pic_ask))"
}
fx_ask $FXC1 confirm 'Delete the build folder?' "'It holds 212 files from the last build.'" NULL $((FXN + 600000))
fx_ask $FXC2 confirm 'Run the migration now?' NULL NULL $((FXN + 600000))
fx_ask $FXS select 'notes.txt already exists' NULL "'{\"options\":[{\"label\":\"Overwrite\",\"destructive\":true},{\"label\":\"Keep both\",\"default\":true},{\"label\":\"Skip\"}]}'" $((FXN + 600000))
fx_ask $FXI input 'Name the branch' "'Short, lower case.'" "'{\"placeholder\":\"feature/login\"}'" $((FXN + 600000))
fx_ask $FXD0 input 'Any notes for the release?' NULL NULL $((FXN + 600000))
WAKEID=$(q "SELECT id FROM pic_wake LIMIT 1")
[ -n "$WAKEID" ] || fail "asks fixture: no loop for a question to name"
fx_ask $FXK confirm 'Start loop L1, every 5m?' "'Look again at the deploy.'" NULL $((FXN + 600000)) open "" "" "wake:$WAKEID:fx"
fxcmd() { # NAME ID VALUE: the answer, in FXUP_NAME, and as a command in FXCMD_NAME
    eval "FXUP_$1='{\"type\":\"answer\",\"id\":\"$2\",\"value\":$3}'"
    eval "FXCMD_$1='{\"type\":\"command\",\"session\":\"$SESSL\",\"key\":\"fx-answer-$1-0000001\",\"payload\":{\"type\":\"answer\",\"id\":\"$2\",\"value\":$3}}'"
}
fxcmd yes $FXC1 true
fxcmd no $FXC2 false
fxcmd again $FXC2 true
fxcmd select $FXS '"Keep both"'
fxcmd badlabel $FXS '"Everything"'
fxcmd badwake $FXK null
fxcmd nosuch $FXG true
fxcmd text $FXI '"feature/login"'
fxcmd dismiss $FXD0 null
fxcmd late $FXX true
fxcmd after $FXT '"Skip"'
script "$T/ph1" <<EOS
seen {"type":"ask","session":"$SESSL","payload":{"id":"$FXC1",
seen {"type":"ask","session":"$SESSL","payload":{"id":"$FXK",
seen {"type":"ask","session":"$SESSL","payload":{"id":"$FXS",
seen {"type":"ask","session":"$SESSL","payload":{"id":"$FXI",
send {"type":"sessions"}
expect "state":"attention","workspaceName":"$(basename "$WS")","asks":6}
cmd fx-answer-yes-0000001 $FXCMD_yes
expect "command":"answer","success":true,"data":{"result":"answered","id":"$FXC1","value":true,"by":{"kind":"phone"
cmd fx-answer-no-0000001 $FXCMD_no
expect "command":"answer","success":true,"data":{"result":"answered","id":"$FXC2","value":false,"by":{"kind":"phone"
cmd fx-answer-again-0000001 $FXCMD_again
expect "command":"answer","success":true,"data":{"result":"already_answered","id":"$FXC2","value":false,"by":{"kind":"phone"
cmd fx-answer-badlabel-0000001 $FXCMD_badlabel
expect "command":"answer","success":false,"error":"a select is answered with one of its labels"
cmd fx-answer-badwake-0000001 $FXCMD_badwake
expect "command":"answer","success":false,"error":"a loop or goal is approved (true) or declined (false)"
cmd fx-answer-nosuch-0000001 $FXCMD_nosuch
expect "command":"answer","success":false,"error":"no such question in this conversation"
cmd fx-answer-select-0000001 $FXCMD_select
expect "command":"answer","success":true,"data":{"result":"answered","id":"$FXS"
count "key":"fx-answer-yes-0000001" 1
mark go-fx-answered
waitfor go-fx-flipped
cmd fx-get-state-0000001 {"type":"command","session":"$SESSL","key":"fx-get-state-0000001","payload":{"type":"get_state"}}
expect "command":"get_state","success":true
EOS
i=0; until [ -e "$T/ph1/go-fx-answered" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "asks fixture: $(cat "$T/ph1.run")"; sleep 0.05; done
q "UPDATE pic_submission SET status = 'admitted' WHERE id = $FXSUB" # a run still waiting: settled asks are told in get_state
: > "$T/ph1/go-fx-flipped"
done_ok $PR "asks fixture: answers"
cp "$T/ph1.run" "$T/fx-a.run"
script "$T/ph1" <<EOS
cmd fx-answer-text-0000001 $FXCMD_text
expect "command":"answer","success":true,"data":{"result":"answered","id":"$FXI"
cmd fx-answer-dismiss-0000001 $FXCMD_dismiss
expect "command":"answer","success":true,"data":{"result":"answered","id":"$FXD0"
mark go-fx-up
waitfor go-fx-told
seen {"type":"ask_settled","session":"$SESSL","payload":{"id":"$FXW",
seen {"type":"ask_settled","session":"$SESSL","payload":{"id":"$FXX",
seen {"type":"ask_settled","session":"$SESSL","payload":{"id":"$FXT",
seen {"type":"ask_settled","session":"$SESSL","payload":{"id":"$FXA",
seen {"type":"ask_settled","session":"$SESSL","payload":{"id":"$FXR",
cmd fx-answer-late-0000001 $FXCMD_late
expect "command":"answer","success":true,"data":{"result":"expired","id":"$FXX"
cmd fx-answer-after-0000001 $FXCMD_after
expect "command":"answer","success":true,"data":{"result":"already_answered","id":"$FXT"
EOS
i=0; until [ -e "$T/ph1/go-fx-up" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "asks fixture: $(cat "$T/ph1.run")"; sleep 0.05; done
q "UPDATE pic_submission SET status = 'answered' WHERE id = $FXSUB"
FXN2=$(($(date +%s) * 1000))
fx_ask $FXX confirm 'Still want the old build?' NULL NULL $((FXN2 + 2000))
fx_ask $FXW confirm 'Stop the watcher?' NULL NULL $((FXN + 600000)) withdrawn
fx_ask $FXT select 'Which tests should run?' NULL "'{\"options\":[{\"label\":\"Unit\"},{\"label\":\"Skip\"}]}'" $((FXN + 600000)) answered '"Unit"' "'terminal'"
fx_ask $FXA input 'Which branch?' NULL NULL $((FXN + 600000)) answered '"release/2.1"' "'attach'"
fx_ask $FXR confirm 'Push to origin?' NULL NULL $((FXN + 600000)) answered true "'rpc'"
: > "$T/ph1/go-fx-told"
done_ok $PR "asks fixture: settled"
cp "$T/ph1.run" "$T/fx-b.run"
cat "$T/fx-a.run" "$T/fx-b.run" | grep '^<- ' | sed 's/^<- //' > "$T/fx-all"
fxpick() { # TEXT [TEXT]: the first message the phone received that has both, as pic sent it
    grep -F -- "$1" "$T/fx-all" | grep -F -- "${2:-{}" | head -1
}
fxline() { # TEXT [TEXT] [PATH]: that message, or its PATH, a line of the file, with no comma
    local_m=$(fxpick "$1" "${2:-}")
    [ -n "$local_m" ] || fail "asks fixture: no message with $1 $2"
    if [ -n "${3:-}" ]; then "$SQLITE3" :memory: "SELECT json_extract(readfile('/dev/stdin'), '$3')" <<EOM
$local_m
EOM
    else printf '%s\n' "$local_m"; fi
}
fxask() { fxline '{"type":"ask","session":"'"$SESSL"'","payload":{"id":"'"$1"'"'; }
fxsettled() { fxline '{"type":"ask_settled","session":"'"$SESSL"'","payload":{"id":"'"$1"'"'; }
fxresp() { fxline '"key":"fx-answer-'"$1"'-0000001"' '"command":"answer"' '$.payload'; }
fxup() { eval "printf '%s\n' \"\$FXUP_$1\""; }
fxjoin() { # sed: a comma after each line but the last
    sed '$!s/$/,/' | sed 's/^/    /'
}
{
    printf '{\n  "about": "pic'"'"'s questions as they cross the relay (docs/design/remote-protocol.md, Questions), one record a line, as pic builds them. down: what a phone is sent (ask, ask_settled); up: what it sends (answer, under the key ask-ID); responses: pic'"'"'s response to an answer, nulls kept; state: get_state'"'"'s asks and settledAsks. Made by test/pic/remote.sh from a running pic remote.",\n'
    printf '  "down": [\n'
    { fxask $FXC1; fxask $FXK; fxask $FXS; fxask $FXI
      fxsettled $FXC1; fxsettled $FXS; fxsettled $FXT; fxsettled $FXA; fxsettled $FXR; fxsettled $FXD0; fxsettled $FXX; fxsettled $FXW; } | fxjoin
    printf '  ],\n  "up": [\n'
    { fxup yes; fxup no; fxup select; fxup text; fxup dismiss; fxup badlabel; fxup badwake; } | fxjoin
    printf '  ],\n  "responses": [\n'
    { fxresp yes; fxresp again; fxresp late; fxresp after; fxresp dismiss; fxresp badlabel; fxresp badwake; fxresp nosuch; } | fxjoin
    printf '  ],\n  "state": '
    fxstate=$(fxline '"key":"fx-get-state-0000001"' '"command":"get_state"' '$.payload.data' | sed "s/'/''/g")
    "$SQLITE3" :memory: "SELECT json_object('asks', json_extract('$fxstate', '\$.asks'), 'settledAsks', json_extract('$fxstate', '\$.settledAsks'))"
    printf '}\n'
} > "$T/asks.raw"
sed -e "s|$DB|/Users/me/.pic/journal.db|g" -e "s|$SIDL|c1a0b7e4|g" -e "s|$DEV1B|AAECAwQFBgcICQoLDA0ODw|g" \
    -e "s|$FXN2|1795665600000|g" -e "s|$FXN|1795665600000|g" -e "s|$((FXN + 600000))|1795669200000|g" -e "s|$((FXN2 + 2000))|1795665602000|g" "$T/asks.raw" > "$T/asks.json"
[ -z "${PIC_UPDATE_FIXTURES:-}" ] || { mkdir -p "$(dirname "$FXD")" && cp "$T/asks.json" "$FXD"; }
cmp -s "$T/asks.json" "$FXD" || fail "asks fixture: pic's records differ from test/pic/remote-asks.json (PIC_UPDATE_FIXTURES=1 rewrites it): $(diff "$FXD" "$T/asks.json" 2>&1 | head -30)"
printf 'PASS: the records a phone sees about a question are the ones in test/pic/remote-asks.json\n'
# Permission modes (docs/manual/permissions.md): the phone sets a conversation's mode with
# set_permission_mode, committed before the answer; the list and get_state carry permissionMode
# (the list only when it is not allow); a mode that is not one is refused. A call waiting on the
# mode is an ask like any other: the phone answers "Allow for this conversation" under ask-ID.
NOW=$(($(date +%s) * 1000))
PID1=permpermpermpermperm01
q "INSERT INTO pic_ask(id, ask_key, session_id, kind, title, body, spec, created_ms, expires_ms, state, version) VALUES('$PID1', 'perm:999999', '$SIDL', 'select', 'Allow bash: make deploy?', 'make deploy', '{\"options\":[{\"label\":\"Allow\"},{\"label\":\"Allow for this conversation\"},{\"label\":\"Deny\"}]}', $NOW, $NOW + 600000, 'open', (SELECT coalesce(max(version), 0) + 1 FROM pic_ask))"
script "$T/ph1" <<EOS
cmd k-perm-set-0000001 {"type":"command","session":"$SESSL","key":"k-perm-set-0000001","payload":{"type":"set_permission_mode","mode":"ask-all"}}
expect "command":"set_permission_mode","success":true,"data":{"permissionMode":"ask-all","allowed":[]}
cmd k-perm-set-0000002 {"type":"command","session":"$SESSL","key":"k-perm-set-0000002","payload":{"type":"set_permission_mode","mode":"sometimes"}}
expect "command":"set_permission_mode","success":false,"error":"a permission mode is allow, ask-edits, ask-all or read-only"
cmd k-perm-state-00001 {"type":"command","session":"$SESSL","key":"k-perm-state-00001","payload":{"type":"get_state"}}
expect "permissionMode":"ask-all"
send {"type":"sessions"}
expect "permissionMode":"ask-all"
seen {"type":"ask","session":"$SESSL","payload":{"id":"$PID1","kind":"select","title":"Allow bash: make deploy?"
send {"type":"command","session":"$SESSL","key":"ask-$PID1","payload":{"type":"answer","id":"$PID1","value":"Allow for this conversation"}}
expect "command":"answer","success":true,"data":{"result":"answered","id":"$PID1","value":"Allow for this conversation"
cmd k-perm-set-0000003 {"type":"command","session":"$SESSL","key":"k-perm-set-0000003","payload":{"type":"set_permission_mode","mode":"allow"}}
expect "command":"set_permission_mode","success":true,"data":{"permissionMode":"allow","allowed":[]}
EOS
done_ok $PR "permissions: phone"
# a resend of the first key after the mode was changed elsewhere (this journal holds the fixture's
# made-up rows, so a full pic would refuse it: the change is written as set_permission_mode writes it)
# gets the first answer, and changes nothing
q "UPDATE pic_permission SET mode = 'read-only' WHERE session_id = '$SIDL'"
script "$T/ph1" <<EOS
cmd k-perm-set-0000001 {"type":"command","session":"$SESSL","key":"k-perm-set-0000001","payload":{"type":"set_permission_mode","mode":"ask-all"}}
expect "command":"set_permission_mode","success":true,"data":{"permissionMode":"ask-all","allowed":[]}
EOS
done_ok $PR "permissions: resend"
[ "$(q "SELECT mode FROM pic_permission WHERE session_id = '$SIDL'")" = read-only ] || fail "permissions: the resend changed it: $(q 'SELECT * FROM pic_permission')"
q "UPDATE pic_permission SET mode = 'allow' WHERE session_id = '$SIDL'"
[ "$(q "SELECT mode FROM pic_permission WHERE session_id = '$SIDL'")" = allow ] || fail "permissions: the row: $(q 'SELECT * FROM pic_permission')"
[ "$(q "SELECT state, answer FROM pic_ask WHERE id = '$PID1'")" = 'answered|"Allow for this conversation"' ] || fail "permissions: the ask: $(q "SELECT * FROM pic_ask WHERE id = '$PID1'")"
printf 'PASS: the phone sets a conversation'"'"'s permission mode, sees it in the list and get_state, and answers a call that asks\n'
kill "$spid" 2> /dev/null
DB=$SAVE_DB WS=$SAVE_WS LOG=$SAVE_LOG spid=$SAVE_SPID PIC_MODELS_FILE=$SAVE_MODELS

# Paging back a long thread (5,000 entries) over a slow link to the relay: an earlier page is a
# fetch of at most 200 entries before the phone's first, ended by a fetch message that says
# whether there is more; the old sync from earlier still replays to the end. Posting is off the
# loop, so a second phone's ping is answered within a second throughout, its small post not
# waiting behind the first phone's large ones.
kill "$RP"
gone "$RP"
mkdir "$T/longws"
LONG="$T/long.sqlite"
"$PIC" --db "$LONG" --workspace "$T/longws" check > /dev/null 2>&1 || fail "long: check"
lpad=$(head -c 2000 /dev/zero | tr '\0' y)
"$SQLITE3" "$LONG" "BEGIN;
  INSERT INTO pic_session(id, created_ms, updated_ms) VALUES('l0001', 1, 1);
  INSERT INTO pic_submission(id, request_key, content, status, session_id)
    SELECT value, 'long-' || value, 'question ' || value, 'answered', 'l0001' FROM generate_series(1, 500);
  INSERT INTO pic_entry(submission_id, kind, body) SELECT 1 + (value - 1) / 10, iif((value - 1) % 10 = 0, 'user', 'assistant'),
    iif((value - 1) % 10 = 0, 'asked ' || value || ' $lpad', json_array(json_object('type', 'text', 'text', 'said ' || value || ' $lpad')))
    FROM generate_series(1, 5000);
  COMMIT" || fail "long: rows"
LS="$LONG/l0001"
lseq() { "$SQLITE3" "$LONG" "$1"; }
LMIN=$(lseq "SELECT min(seq) FROM pic_entry")
LTOP=$(lseq "SELECT max(seq) FROM pic_entry")
LLAST=$(lseq "SELECT min(seq) FROM pic_entry WHERE submission_id = 500")
LMID=$(lseq "SELECT min(seq) - 1 FROM pic_entry WHERE submission_id = 481")
[ "$((LTOP - LMIN))" = 4999 ] || fail "long: seqs $LMIN..$LTOP"
nr=$((nr + 1))
RO="$T/remote$nr.out"
"$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
ctl "slow?32768"
{
    printf 'send {"type":"ping"}\nexpect {"type":"pong"}\nmark ping-go\n'
    k=0
    while [ $k -lt 80 ]; do printf 'ping 1000\nsleep 250\n'; k=$((k + 1)); done
} > "$T/longping.script"
rm -f "$T/ph4/ping-go"
script "$T/ph4" < "$T/longping.script"
P4=$PR
i=0; until [ -e "$T/ph4/ping-go" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "long: the other phone did not start"; sleep 0.05; done
B1=$LLAST
{
    printf 'send {"type":"sync","session":"%s","seq":%s}\n' "$LS" "$LMID"
    printf 'expect {"type":"sync","session":"%s","seq":%s,\n' "$LS" "$LTOP"
    printf 'send {"type":"sync","session":"%s","seq":-1}\n' "$LS"
    printf 'expect {"type":"sync","session":"%s","seq":%s,\n' "$LS" "$LTOP"
    for k in 1 2 3 4 5; do
        printf 'send {"type":"fetch","session":"%s","key":"k-long-fetch-0000%s","payload":{"before":%s,"limit":20}}\n' "$LS" "$k" "$B1"
        B1=$((B1 - 20))
        printf 'expect {"type":"fetch","session":"%s","seq":%s,"key":"k-long-fetch-0000%s","payload":{"done":true,"more":true}}\n' "$LS" "$B1" "$k"
    done
    printf 'mark long-done\n'
} > "$T/long.script"
script "$T/ph1" < "$T/long.script"
P1=$PR
done_ok $P4 "long: the other phone"
late=$(grep -c '^late pong$' "$T/ph4.run" || true)
slowest=$(sed -n 's/^pong \([0-9]*\) ms$/\1/p' "$T/ph4.run" | sort -n | tail -1)
[ "$late" = 0 ] || fail "long: $late of the other phone's 80 pings waited over a second (slowest answered $slowest ms)"
[ "$(grep -c '^pong [0-9]* ms$' "$T/ph4.run")" = 80 ] || fail "long: pongs: $(grep -c '^pong' "$T/ph4.run")"
done_ok $P1 "long: earlier pages"
# Each page is the 20 entries before the last: no entry at or past its before, none twice.
B1=$LLAST
for k in 1 2 3 4 5; do
    seqs=$(grep -F '"key":"k-long-fetch-0000'"$k"'"' "$T/ph1.run" | grep -F '{"type":"event"' | sed -n 's/.*"seq":\([0-9]*\),.*/\1/p' | sort -un)
    [ "$(printf '%s\n' "$seqs" | wc -l | tr -d ' ')" = 20 ] || fail "long: page $k has $(printf '%s\n' "$seqs" | wc -l) entries"
    [ "$(printf '%s\n' "$seqs" | head -1)" = $((B1 - 20)) ] && [ "$(printf '%s\n' "$seqs" | tail -1)" = $((B1 - 1)) ] ||
        fail "long: page $k is $(printf '%s\n' "$seqs" | head -1)..$(printf '%s\n' "$seqs" | tail -1), not before $B1"
    B1=$((B1 - 20))
done
grep -F '"key":"k-long-fetch-00001"' "$T/ph1.run" | grep -qF '"type":"agent_end"' || fail "long: a whole request's end is not on its page"
ctl "slow?0"
# A larger limit is held to 200 entries; a page that reaches the first entry says there is no more.
script "$T/ph1" <<EOS
send {"type":"fetch","session":"$LS","key":"k-long-fetch-big001","payload":{"before":$LLAST,"limit":1000}}
expect {"type":"fetch","session":"$LS","seq":$((LLAST - 200)),"key":"k-long-fetch-big001","payload":{"done":true,"more":true}}
send {"type":"fetch","session":"$LS","key":"k-long-fetch-first1","payload":{"before":$((LMIN + 15)),"limit":200}}
expect {"type":"fetch","session":"$LS","seq":$LMIN,"key":"k-long-fetch-first1","payload":{"done":true,"more":false}}
send {"type":"fetch","session":"$LS","key":"k-long-fetch-bad001","payload":{"after":3,"to":9}}
expect {"type":"error","key":"k-long-fetch-bad001","payload":{"code":"not_available"
send {"type":"fetch","session":"$LS","payload":{"before":$LLAST,"limit":20}}
expect {"type":"error","payload":{"code":"bad_message"
EOS
done_ok $PR "long: limits"
[ "$(grep -F '"key":"k-long-fetch-big001"' "$T/ph1.run" | grep -F '{"type":"event"' | sed -n 's/.*"seq":\([0-9]*\),.*/\1/p' | sort -u | wc -l | tr -d ' ')" = 200 ] ||
    fail "long: a limit of 1000 was not held to 200"
grep -F '"key":"k-long-fetch-first1"' "$T/ph1.run" | grep -qF '"type":"agent_start"' || fail "long: the first request's start is not on the first page"
grep -F '"seq":' "$T/ph1.run" | grep -F '{"type":"event"' | grep -vF '"key":"' | grep -qF '"long-' &&
    fail "long: a fetch without a key was answered with events"
# A page is held to about 2 MiB as well: entries of 200 KB go about ten a page, the rest the next.
"$SQLITE3" "$LONG" "BEGIN;
  INSERT INTO pic_session(id, created_ms, updated_ms) VALUES('l0002', 1, 1);
  INSERT INTO pic_submission(id, request_key, content, status, session_id)
    SELECT 500 + value, 'wide-' || value, 'wide ' || value, 'answered', 'l0002' FROM generate_series(1, 3);
  INSERT INTO pic_entry(submission_id, kind, body) SELECT 501 + (value - 1) / 10, 'assistant',
    json_array(json_object('type', 'text', 'text', value || hex(zeroblob(100000)))) FROM generate_series(1, 30);
  COMMIT" || fail "long: wide rows"
LW="$LONG/l0002"
WEND=$(($(lseq "SELECT max(seq) FROM pic_entry") + 1))
script "$T/ph1" <<EOS
send {"type":"fetch","session":"$LW","key":"k-long-fetch-wide01","payload":{"before":$WEND,"limit":200}}
expect "key":"k-long-fetch-wide01","payload":{"done":true,"more":true}}
EOS
done_ok $PR "long: wide entries"
wseqs=$(grep -F '"key":"k-long-fetch-wide01"' "$T/ph1.run" | grep -F '{"type":"event"' | sed -n 's/.*"seq":\([0-9]*\),.*/\1/p' | sort -un)
wn=$(printf '%s\n' "$wseqs" | wc -l | tr -d ' ')
wbytes=$(grep -F '"key":"k-long-fetch-wide01"' "$T/ph1.run" | wc -c | tr -d ' ')
[ "$wn" -ge 5 ] && [ "$wn" -lt 30 ] || fail "long: a page of 200 KB entries held $wn of them"
[ "$wbytes" -le 2621440 ] || fail "long: a page of 200 KB entries came to $wbytes bytes"
grep -qF '{"type":"fetch","session":"'"$LW"'","seq":'"$(printf '%s\n' "$wseqs" | head -1)"',"key":"k-long-fetch-wide01"' "$T/ph1.run" ||
    fail "long: the wide page's end does not name its first entry"
# A pong is not queued behind the page on its way to the same phone: over a slow link (512 KB a
# second here, the page about 2 MB), a ping sent once the page has begun is answered before it ends.
ctl "slow?524288"
script "$T/ph1" <<EOS
send {"type":"fetch","session":"$LW","key":"k-long-fetch-wide02","payload":{"before":$WEND,"limit":200}}
expect "key":"k-long-fetch-wide02"
send {"type":"ping"}
expect {"type":"pong"}
expect "key":"k-long-fetch-wide02","payload":{"done":true,"more":true}}
EOS
done_ok $PR "long: a ping during a page"
ctl "slow?0"
pl=$(grep -n '^<- {"type":"pong"}' "$T/ph1.run" | tail -1 | cut -d: -f1)
el=$(grep -n '"key":"k-long-fetch-wide02","payload":{"done":true' "$T/ph1.run" | tail -1 | cut -d: -f1)
[ -n "$pl" ] && [ -n "$el" ] && [ "$pl" -lt "$el" ] || fail "long: the pong waited for the page (pong at line $pl, the page's end at $el)"
before=$(head -n "$pl" "$T/ph1.run" | grep -cF '"key":"k-long-fetch-wide02"' || true)
printf 'PASS: a ping during a long page to the same phone is answered before the page ends (after %s of its messages)\n' "$before"
# No poster thread would start (a dev build's seam): pic remote says so and posts on its loop.
kill "$RP"
gone "$RP"
nr=$((nr + 1))
RO="$T/remote$nr.out"
PIC_TEST_RC_NO_POSTER=1 "$PIC" remote > "$RO" 2> "$T/remote$nr.err" &
RP=$!
bg $RP
await "$RO" 'pic remote: connected'
script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
send {"type":"fetch","session":"$LS","key":"k-long-fetch-nopost","payload":{"before":$LLAST,"limit":5}}
expect "key":"k-long-fetch-nopost","payload":{"done":true,"more":true}}
EOS
done_ok $PR "long: no poster"
[ "$(grep -c 'no poster thread would start; posting to the relay on the loop' "$RO")" = 1 ] ||
    fail "long: no poster: not said once: $(cat "$RO")"
printf 'PASS: paging back 5,000 entries: each earlier page at most 200 entries before the phone'"'"'s first, ended with whether more is left, about 2 MiB at most, never without its key; with no poster, posted on the loop; another phone answered within a second throughout (slowest %s ms)\n' "$slowest"

# Every child pic remote starts is reaped: after phone-started requests and a compaction, none is
# left defunct.
spid=
serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse"
pic ask 'reap first' > /dev/null 2> "$T/askr.err" || fail "ask: $(cat "$T/askr.err")"
SESSR="$DB/$(q "SELECT id FROM pic_session")"
kill "$RP"
gone "$RP"
remote
children() { ps -A -o ppid= -o stat= | awk -v p="$RP" '$1 == p { print $2 }'; }
{
    printf 'send {"type":"sync","session":"%s","seq":-1}\nexpect {"type":"sync","session":"%s"\n' "$SESSR" "$SESSR"
    for k in 1 2 3 4; do
        printf 'cmd k-reap-prompt-00%s {"type":"command","session":"%s","key":"k-reap-prompt-00%s","payload":{"type":"prompt","message":"reap %s"}}\n' "$k" "$SESSR" "$k" "$k"
        printf 'seen :k-reap-prompt-00%s","status":"answered"\n' "$k"
    done
} > "$T/reap.script"
script "$T/ph1" < "$T/reap.script"
done_ok $PR "reap: prompts"
[ "$(q "SELECT count(*) FROM pic_submission WHERE request_key LIKE 'rc:%:k-reap-prompt-%' AND status = 'answered'")" = 4 ] ||
    fail "reap: $(q 'SELECT request_key, status FROM pic_submission')"
i=0
until [ -z "$(children | grep -v '^Z')" ] && [ -z "$(children | grep '^Z')" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || break
    sleep 0.05
done
[ -z "$(children | grep '^Z')" ] || fail "reap: $(children | grep -c '^Z') defunct children of pic remote"
printf 'PASS: every child pic remote starts is reaped: none defunct after phone-started requests\n'
kill "$spid" 2> /dev/null
DB=$SAVE_DB WS=$SAVE_WS LOG=$SAVE_LOG spid=$SAVE_SPID PIC_MODELS_FILE=$SAVE_MODELS

# ---- pairing from a paired phone (protocol, Amendments) -----------------------------------------
phone_offer() { # the URL in DIR.run's last pair_offer
    await "$1.run" '"type":"pair_offer"'
    URL=$(sed -n 's/.*"type":"pair_offer".*"url":"\([^"]*\)".*/\1/p' "$1.run" | tail -1)
    [ -n "$URL" ] || fail "phone offer: no address: $(cat "$1.run")"
}
rows=$(uq "SELECT count(*) FROM picu_remote_device")

# A paired phone asks for an offer, a new device pairs with it, both show the same six digits, and
# the paired phone's approval pairs it: nobody at the computer. A replay of the approval's record
# does nothing.
script "$T/ph1" <<EOS
send {"type":"devices"}
expect "type":"devices"
send {"type":"pair_offer"}
expect "type":"pair_offer"
expect "type":"pair_request"
send {"type":"pair_approve","payload":{"code":"\$CODE"}}
expect "result":"paired"
expect "name":"Phone Five"
replay
expectnot "type":"error" 2000
EOS
A=$PR
phone_offer "$T/ph1"
case "$URL" in "$BASE/#p1."*) ;; *) fail "phone offer: address $URL" ;; esac
phone_pair "$T/ph5" "Phone Five"
await "$T/ph5.out" 'code '
await "$T/ph1.run" '"type":"pair_request"'
c5=$(sed -n 's/^code //p' "$T/ph5.out" | tr -d ' ')
grep -qF "\"name\":\"Phone Five\",\"code\":\"$c5\"" "$T/ph1.run" || fail "phone pairing: the codes differ: $c5 / $(grep pair_request "$T/ph1.run")"
gone $PH
[ "$rc" = 0 ] || fail "phone pairing: new device exit $rc: $(cat "$T/ph5.out")"
done_ok $A "phone pairing: approver"
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = $((rows + 1)) ] || fail "phone pairing: rows"
await "$RO" 'Phone One paired Phone Five'
DEV5B=$(sed -n 's/.*"result":"paired".*"device":"\([^"]*\)".*/\1/p' "$T/ph1.run" | head -1)
[ -n "$DEV5B" ] || fail "phone pairing: no device id: $(grep pair_end "$T/ph1.run")"
script "$T/ph5" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
EOS
done_ok $PR "phone pairing: the new device's session"
printf 'PASS: a paired phone adds a device: the same six digits on both, its approval pairs it, a replay does nothing\n'

# A rival used the offer first: the approving phone shows the rival's name and digits, the owner's
# device gets no answer, and a no from the phone pairs nobody.
script "$T/ph1" <<EOS
send {"type":"pair_offer"}
expect "type":"pair_offer"
expect "name":"Rival"
mark go-rival
waitfor go-deny
send {"type":"pair_deny"}
expect "result":"refused"
EOS
A=$PR
phone_offer "$T/ph1"
phone_pair "$T/rv" "Rival"
RV=$PH
i=0; until [ -e "$T/ph1/go-rival" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "rival: $(cat "$T/ph1.run")"; sleep 0.05; done
phone_pair "$T/own" "Owner's Phone"
gone $PH
[ "$rc" = 6 ] || fail "rival: the owner's device was answered: exit $rc: $(cat "$T/own.out")"
touch "$T/ph1/go-deny"
gone $RV
[ "$rc" = 3 ] || fail "rival: exit $rc: $(cat "$T/rv.out")"
done_ok $A "rival: approver"
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = $((rows + 1)) ] || fail "rival: rows"
printf 'PASS: a rival that used the offer first shows its own name and digits on the approving phone; no pairs nobody\n'

# One try: an approval with other digits refuses the offer, and the right digits after it change
# nothing. Another paired phone cannot approve, nor can it take a second offer meanwhile.
script "$T/ph1" <<EOS
send {"type":"pair_offer"}
expect "type":"pair_offer"
expect "type":"pair_request"
mark go-asked
waitfor go-wrong
send {"type":"pair_approve","payload":{"code":"999999x"}}
expect "result":"refused"
send {"type":"pair_approve","payload":{"code":"\$CODE"}}
expect "code":"no_offer"
EOS
A=$PR
phone_offer "$T/ph1"
phone_pair "$T/ph7" "Phone Seven"
await "$T/ph7.out" 'code '
i=0; until [ -e "$T/ph1/go-asked" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "one try: $(cat "$T/ph1.run")"; sleep 0.05; done
c7=$(sed -n 's/^code //p' "$T/ph7.out" | tr -d ' ')
P1=$A
script "$T/ph4" <<EOS
send {"type":"pair_approve","payload":{"code":"$c7"}}
expect "code":"no_offer"
send {"type":"pair_offer"}
expect "result":"busy"
EOS
done_ok $PR "another phone's approval"
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = $((rows + 1)) ] || fail "another phone's approval: rows"
touch "$T/ph1/go-wrong"
gone $PH
[ "$rc" = 3 ] || fail "one try: exit $rc: $(cat "$T/ph7.out")"
done_ok $P1 "one try: approver"
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = $((rows + 1)) ] || fail "one try: rows"
printf 'PASS: only the asking phone approves, once: other digits refuse, a later approval and a rival phone change nothing\n'

# remote.phonePairing off: no offer.
"$PIC" settings remote.phonePairing off > /dev/null
script "$T/ph1" <<EOS
send {"type":"pair_offer"}
expect "result":"off"
EOS
done_ok $PR "phone pairing off"
"$PIC" settings remote.phonePairing on > /dev/null
printf 'PASS: remote.phonePairing off: a phone cannot add a device\n'

# A phone unpairs another: the list is sent again, and the unpaired device cannot come back.
script "$T/ph1" <<EOS
send {"type":"devices"}
expect "Phone Five"
send {"type":"unpair_device","payload":{"device":"$DEV5B"}}
expect "type":"devices"
EOS
done_ok $PR "unpair another"
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = "$rows" ] || fail "unpair another: rows"
grep '"type":"devices"' "$T/ph1.run" | tail -1 | grep -qF 'Phone Five' && fail "unpair another: still listed"
await "$RO" 'Phone One unpaired Phone Five'
script "$T/ph5" <<EOS
awaitgone
EOS
gone $PR
[ "$rc" = 4 ] || fail "unpair another: it came back: exit $rc: $(cat "$T/ph5.run")"
printf 'PASS: a phone unpairs another; it cannot connect again, and the device list follows\n'

# Unpaired from the phone: its row goes, and its channel at the relay.
script "$T/ph4" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
send {"type":"unpair"}
awaitgone
EOS
gone $PR
[ "$rc" = 4 ] || fail "unpair from the phone: exit $rc: $(cat "$T/ph4.run")"
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = 1 ] || fail "unpair from the phone: rows"
state | grep -qF 'channels 1 ' || fail "unpair from the phone: relay channels: $(state)"
printf 'PASS: a phone that forgets this computer is unpaired, its channel deleted\n'

# Unpaired at the terminal, no passphrase asked: the running pic remote tells the phone, ends its
# session and deletes its channel; the phone cannot come back.
script "$T/ph1" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
mark go-unpair
expect {"type":"unpaired"}
awaitgone
EOS
i=0; until [ -e "$T/ph1/go-unpair" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "unpair: $(cat "$T/ph1.run")"; sleep 0.05; done
env -u PIC_TEST_PASSPHRASE "$PIC" remote unpair "$(printf %.8s "$DEV1")" < /dev/null > "$T/unpair.out" 2> "$T/unpair.err" ||
    fail "unpair: $(cat "$T/unpair.err")"
gone $PR
[ "$rc" = 4 ] || fail "unpair: phone exit $rc: $(cat "$T/ph1.run")"
await "$RO" 'Phone One was unpaired'
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = 0 ] || fail "unpair: rows"
state | grep -qF 'channels 0 ' || fail "unpair: relay channels: $(state)"
script "$T/ph1" <<EOS
awaitgone
EOS
gone $PR
[ "$rc" = 4 ] || fail "unpair: the phone came back: exit $rc: $(cat "$T/ph1.run")"
printf 'PASS: unpaired at the terminal: the phone is told, its session and channel end, it cannot return\n'

# Unpair every device from a phone: one paired at the terminal adds another, which unpairs both.
term_pair() { # DIR NAME: pair at the terminal, with a yes
    offer
    phone_pair "$1" "$2"
    await "$PO" '"type":"code"'
    echo y >&3
    gone $PH
    [ "$rc" = 0 ] || fail "pair $2: phone exit $rc: $(cat "$1.out")"
    gone $PP
    exec 3>&-
}
term_pair "$T/ph9" "Phone Nine"
await "$RO" 'serving Phone Nine'
script "$T/ph9" <<EOS
send {"type":"pair_offer"}
expect "type":"pair_offer"
expect "type":"pair_request"
send {"type":"pair_approve","payload":{"code":"\$CODE"}}
expect "result":"paired"
expect {"type":"unpaired"}
awaitgone
EOS
P9=$PR
phone_offer "$T/ph9"
phone_pair "$T/ph10" "Phone Ten"
gone $PH
[ "$rc" = 0 ] || fail "unpair all: pairing: exit $rc: $(cat "$T/ph10.out")"
script "$T/ph10" <<EOS
send {"type":"unpair_all"}
expect {"type":"unpaired"}
awaitgone
EOS
gone $PR
[ "$rc" = 4 ] || fail "unpair all: the asking phone: exit $rc: $(cat "$T/ph10.run")"
gone $P9
[ "$rc" = 4 ] || fail "unpair all: the other phone: exit $rc: $(cat "$T/ph9.run")"
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = 0 ] || fail "unpair all: rows"
state | grep -qF 'channels 0 ' || fail "unpair all: relay channels: $(state)"
await "$RO" 'Phone Ten unpaired every device'
printf 'PASS: a phone unpairs every device, itself included: each is told, every row and channel goes\n'

# And at the computer: pic remote unpair --all, no passphrase.
term_pair "$T/ph11" "Phone Eleven"
await "$RO" 'serving Phone Eleven'
env -u PIC_TEST_PASSPHRASE "$PIC" remote unpair --all < /dev/null > "$T/unpairall.out" 2> "$T/unpairall.err" ||
    fail "unpair --all: $(cat "$T/unpairall.err")"
grep -qx 'unpaired 1 device' "$T/unpairall.out" || fail "unpair --all: $(cat "$T/unpairall.out")"
await "$RO" 'Phone Eleven was unpaired'
[ "$(uq "SELECT count(*) FROM picu_remote_device")" = 0 ] || fail "unpair --all: rows"
[ "$(uq "SELECT count(*) FROM picu_remote_key")" = 3 ] || fail "unpair --all: the keys went too"
printf 'PASS: pic remote unpair --all unpairs every phone and keeps the keys\n'

# SIGTERM: pic remote says it stopped and exits 0, and nothing is left to clean up.
kill "$RP"
gone "$RP"
[ "$rc" = 0 ] || fail "stop: exit $rc"
grep -qF 'pic remote: stopped' "$RO" || fail "stop: $(cat "$RO")"
# Reset while one runs (no phone is paired now, so it waits for one): it is stopped first, not left
# serving keys that are gone.
"$PIC" remote > "$T/rwait.out" 2> "$T/rwait.err" &
RP=$!
bg $RP
await "$T/rwait.out" 'waiting'
"$PIC" remote reset > "$T/reset.out" 2> "$T/reset.err" || fail "reset: $(cat "$T/reset.err")"
gone "$RP"
[ "$rc" = 0 ] || fail "reset: the running pic remote: exit $rc"
"$PIC" remote status | grep -qF 'is not running' || fail "reset: status: $("$PIC" remote status)"
[ "$(uq "SELECT count(*) FROM picu_remote_key")" = 0 ] || fail "reset: keys"
state | grep -qF 'mailboxes 0 ' || fail "reset: relay: $(state)"
printf 'PASS: pic remote stops on SIGTERM; reset stops a running one and deletes the keys and the mailbox\n'

# ---- pairing against a reconnect, a second phone and odd names; a session that ignores bye ----
codes_match() { # PHONE_OUT WHAT: the phone's code is the one pic showed
    await "$1" 'code '
    want=$(sed -n 's/^code //p' "$1")
    grep -qF "\"code\":\"$want\"" "$PO" || fail "$2: the codes differ: $(cat "$PO") / $want"
}
refuse() { # PHONE_OUT WHAT: answer no; the phone hears it under the keys it made
    echo n >&3
    gone $PH
    [ "$rc" = 3 ] || fail "$2: phone exit $rc: $(cat "$1")"
    gone $PP
    exec 3>&-
}
# The phone sends its first message again after it has the second (its stream reconnected): pic
# answers with the second it made, and does not make new keys the phone never sees.
offer
phone_pair "$T/pr1" "Phone Resend" resend
await "$PO" '"type":"code"'
codes_match "$T/pr1.out" resend
refuse "$T/pr1.out" resend
printf 'PASS: a first message sent again gets the same answer, and the pairing goes on\n'

# A second phone that scanned the same code posts its first message mid-pairing: it is ignored.
offer
phone_pair "$T/pr2" "Phone First" rival
await "$PO" '"type":"code"'
codes_match "$T/pr2.out" rival
grep -qF '"name":"Phone First"' "$PO" || fail "rival: name: $(cat "$PO")"
grep -qF 'Rival' "$PO" && fail "rival: the second phone was heard: $(cat "$PO")"
refuse "$T/pr2.out" rival
printf 'PASS: a second phone'"'"'s first message cannot take over a pairing under way\n'

# A second first message whose channel is 12 bytes leaves the paired phone's channel as it was.
offer
phone_pair "$T/pr3" "Phone Chan" rival-badchan
await "$PO" '"type":"code"'
echo y >&3
gone $PH
[ "$rc" = 0 ] || fail "short channel: phone exit $rc: $(cat "$T/pr3.out")"
gone $PP
exec 3>&-
chan=$(sed -n 's/^channel //p' "$T/pr3.out")
[ "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$BASE/_test/channel?$chan")" = 204 ] ||
    fail "short channel: the phone's channel $chan is not at the relay"
printf 'PASS: the device channel is the paired phone'"'"'s; a short one in a second message changes nothing\n'

# A name with C1 and bidi controls is shown with them replaced, and quoted at the terminal.
offer
phone_pair "$T/pr4" 'Odd‮Name\u0085⁦x'
await "$PO" '"type":"code"'
grep -qF '"name":"Odd?Name??x"' "$PO" || fail "name: $(cat "$PO")"
refuse "$T/pr4.out" name
if [ -n "${DRIVE:-}" ]; then
    # At the terminal: a y typed before the question is not its answer, and the name is quoted.
    mkfifo "$T/pr5.in"
    "$DRIVE" "$T/pr5.tx" 200 60 "$PIC" remote pair < "$T/pr5.in" > "$T/pr5.drv" 2>&1 &
    DP=$!
    bg $DP
    exec 4> "$T/pr5.in"
    printf '%s\n' 'expect add your other devices' 'send y\r' >&4
    await "$T/pr5.tx" 'add your other devices'
    URL=$(grep -ao "$BASE/#p1\.[A-Za-z0-9_-]*" "$T/pr5.tx" | awk '{ if (length($0) > length(u)) u = $0 } END { print u }')
    phone_pair "$T/pr5" 'Odd‏Name'
    printf '%s\n' 'expect any other key does not' 'wait 1000' 'send n' 'wait 500' >&4
    exec 4>&-
    gone $PH
    [ "$rc" = 3 ] || fail "typeahead: phone exit $rc: $(cat "$T/pr5.out")"
    gone $DP
    grep -aqF 'Pair "Odd?Name"? It should show' "$T/pr5.tx" || fail "name: prompt: $(cat "$T/pr5.tx")"
fi
printf 'PASS: a name'"'"'s control and bidi characters are replaced, and the prompt quotes it\n'

# A phone that ignores bye (asked to start again) loses its session after the grace.
export PIC_TEST_RC_REKEY_MS=1500
remote
unset PIC_TEST_RC_REKEY_MS
export FAKE_PHONE_IGNORE_BYE=1
script "$T/pr3" <<EOS
send {"type":"ping"}
expect "type":"pong"
expect "type":"bye"
sleep 3500
send {"type":"ping"}
expectreset
EOS
unset FAKE_PHONE_IGNORE_BYE
done_ok $PR "bye ignored"
sed -n '/"type":"bye"/,$p' "$T/pr3.run" | grep -qx reset || fail "bye ignored: the session lived on: $(cat "$T/pr3.run")"
kill "$RP"
gone "$RP"
printf 'PASS: a phone that ignores bye loses its session: its next record is answered with a reset\n'

# Reset with a phone connected: the running pic remote tells it, as unpair does, before it stops
# and the mailbox goes; the phone says it was unpaired, not that the relay lost its pairing.
remote
script "$T/pr3" <<EOS
send {"type":"ping"}
expect {"type":"pong"}
mark go-reset
expect {"type":"unpaired"}
awaitgone
EOS
i=0; until [ -e "$T/pr3/go-reset" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "reset: $(cat "$T/pr3.run")"; sleep 0.05; done
"$PIC" remote reset > "$T/reset2.out" 2> "$T/reset2.err" || fail "reset: $(cat "$T/reset2.err")"
gone $PR
[ "$rc" = 4 ] && grep -qF '<- {"type":"unpaired"}' "$T/pr3.run" || fail "reset: the phone was not told: exit $rc: $(cat "$T/pr3.run")"
gone "$RP"
printf 'PASS: reset tells a connected phone it is unpaired before the mailbox goes\n'

# /rc in the terminal interface: with no phone paired it pairs one at once (asking for the store's
# passphrase first, the pairing running as pic remote pair --pipe with the key handed down), and
# remote control goes on; s turns it off, p then Esc cancels a pairing, a number then y unpairs, R
# then y resets. Driven on a pseudo-terminal.
if [ -n "${DRIVE:-}" ]; then
    TX="$T/tui.tx"
    mkfifo "$T/tui.in"
    env -u PIC_TEST_PASSPHRASE PIC_TEST_RC="-|testmac.local|1" "$DRIVE" "$TX" 220 70 \
        "$PIC" --db "$DB" --workspace "$WS" --model fake/m < "$T/tui.in" > "$T/tui.out" 2>&1 &
    TP=$!
    bg $TP
    exec 4> "$T/tui.in"
    say() { printf '%s\n' "$@" >&4; }
    plain() { perl -pe 's/\e\][^\a]*\a//g; s/\e\[[0-9;?]*[HJK]/\n/g; s/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$TX"; }
    tx() { # PATTERN: wait for the fixed string in the screen's text (120 s)
        i=0
        until plain | grep -qF -- "$1"; do
            i=$((i + 1))
            [ "$i" -lt $((TRIES / 2)) ] || fail "tui: never saw $1: $(plain | grep -v '^\s*$' | tail -15)"
            kill -0 "$TP" 2> /dev/null || fail "tui: the driver ended: $(cat "$T"/tui*.out): $(plain | grep -v '^\s*$' | grep -v '▀' | tail -15)"
            sleep 0.1
        done
    }
    # The store is locked in this process: /rc asks for the passphrase (and, once, whether to stop
    # asking: no), then pairs.
    say 'expect fake/m' 'send /rc\r' 'expect /rc goes on once it opens' 'send remote-test-pass\r' \
        'expect Stop asking for this passphrase?' 'send n' 'expect Scan this with the phone' \
        'expect check its six digits here' # the line after the address: the address is all there
    tx 'check its six digits here'
    URL=$(plain | grep -o "$BASE/#p1\.[A-Za-z0-9_-]*" | awk '{ if (length($0) > length(u)) u = $0 } END { print u }')
    [ -n "$URL" ] || fail "tui pair: no address on the page"
    phone_pair "$T/pht" "Phone TUI"
    await "$T/pht.out" 'code '
    code=$(sed -n 's/^code //p' "$T/pht.out")
    say "expect Pair \"Phone TUI\"? It should show $code. [y/N]" 'send y' 'expect Paired Phone TUI.' 'expect ● Remote control is on'
    tx 'Paired Phone TUI.'
    gone $PH
    [ "$rc" = 0 ] || fail "tui pair: phone exit $rc: $(cat "$T/pht.out")"
    grep -qx paired "$T/pht.out" || fail "tui pair: phone: $(cat "$T/pht.out")"
    [ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 1 ] || fail "tui pair: rows"
    say 'send d' 'expect 1 then y: unpair' 'expect Phone TUI, ' 'send \e' 'expect d devices'
    say 'send s' 'expect Turn remote control off? [y/N]' 'send y' 'expect ○ Remote control is off'
    tx '○ Remote control is off'
    "$PIC" remote status > "$T/tuistatus.out"
    grep -qF 'pic remote is not running' "$T/tuistatus.out" || fail "tui s: $(cat "$T/tuistatus.out")"
    printf 'PASS: /rc with no phone pairs one: the passphrase, the QR code and address, the code, a yes, remote on, the phone listed\n'
    # p, then Esc before any phone answers: the offer ends and nothing is paired.
    say 'send p' 'expect Scan this with the phone' 'send \e' 'expect Pairing cancelled.' 'expect s turn on'
    tx 'Pairing cancelled.'
    [ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 1 ] || fail "tui cancel: rows"
    printf 'PASS: Esc cancels a pairing in /rc\n'
    # 1 then n keeps it; 1 then y unpairs it.
    say 'send d' 'expect Paired phones' 'send 1' 'expect Unpair Phone TUI? [y/N]' 'send n' 'wait 300' 'send 1' 'expect Unpair Phone TUI? [y/N]' 'send y' \
        'expect Unpaired Phone TUI.'
    tx 'Unpaired Phone TUI.'
    [ "$(uq 'SELECT count(*) FROM picu_remote_device')" = 0 ] || fail "tui unpair: rows"
    printf 'PASS: a number then y unpairs a phone in /rc; n keeps it\n'
    say 'send R' 'expect Reset remote control' 'send y' 'expect Reset: every phone unpaired'
    tx 'Reset: every phone unpaired'
    [ "$(uq 'SELECT count(*) FROM picu_remote_key')" = 0 ] || fail "tui reset: keys"
    state | grep -qF 'mailboxes 0 ' || fail "tui reset: relay: $(state)"
    say 'send \e' 'wait 300' 'send \e' 'wait 300' 'send \x04\x04'
    exec 4>&-
    gone $TP
    [ "$rc" = 0 ] || fail "tui: driver exit $rc: $(cat "$T/tui.out")"
    printf 'PASS: R then y resets remote control from /rc, the mailbox deleted\n'
fi

# Remote control from the Mac and the phone at once: /rc turns it on (pic remote detached, the key
# handed down, it outlives the interface), a phone's prompt shows in the interface marked with the
# phone's name, a message typed meanwhile steers it through the inbox, a pic remote that dies of a
# signal is started again, and it keeps running after the interface exits.
if [ -n "${DRIVE:-}" ]; then
    offer
    phone_pair "$T/phv" "Phone V2"
    await "$PO" '"type":"code"'
    echo y >&3
    gone $PH
    [ "$rc" = 0 ] || fail "v2 pair: phone exit $rc: $(cat "$T/phv.out")"
    gone $PP
    exec 3>&-
    serve "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/bash_hold.sse" "sse:$S/text.sse" "sse:$S/text.sse"
    pic ask 'mac question' > /dev/null 2> "$T/ask3.err" || fail "ask: $(cat "$T/ask3.err")"
    SID2=$(q "SELECT id FROM pic_session ORDER BY updated_ms DESC LIMIT 1")
    SESS2="$DB/$SID2"
    TX="$T/tui2.tx"
    mkfifo "$T/tui2.in"
    env -u PIC_TEST_PASSPHRASE PIC_TEST_RC="-|testmac.local|1" "$DRIVE" "$TX" 220 70 \
        "$PIC" --db "$DB" --workspace "$WS" --model fake/m -c < "$T/tui2.in" > "$T/tui2.out" 2>&1 &
    TP=$!
    bg $TP
    exec 4> "$T/tui2.in"
    say 'expect fake/m' 'send /rc\r' 'expect /rc goes on once it opens' 'send remote-test-pass\r' \
        'expect ● Remote control is on'
    tx '● Remote control is on'
    "$PIC" remote status --json > "$T/v2status.json"
    RCP=$("$SQLITE3" :memory: "SELECT json_extract(readfile('$T/v2status.json'), '\$.pid')")
    TUIP=$(ps -axo pid=,ppid= | awk -v p="$TP" '$2 == p { print $1 }')
    [ -n "$RCP" ] && [ "$(ps -o ppid= -p "$RCP" | tr -d ' ')" = "$TUIP" ] || fail "v2: pic remote $RCP is not the interface's ($TUIP)"
    bg "$RCP"
    [ "$(ps -o pgid= -p "$RCP" | tr -d ' ')" = "$RCP" ] || fail "v2: pic remote is not in a session of its own"
    printf 'PASS: /rc turns remote control on: pic remote runs detached, connected, with the key handed down\n'
    say 'send \e' 'wait 300'
    script "$T/phv" <<EOF2
cmd k-v2-prompt-000001 {"type":"command","session":"$SESS2","key":"k-v2-prompt-000001","payload":{"type":"prompt","message":"hello from the phone"}}
expect "command":"prompt","success":true
EOF2
    done_ok $PR "v2 prompt"
    say 'expect from Phone V2: hello from the phone' 'expect world'
    tx 'from Phone V2: hello from the phone'
    until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-v2-prompt-000001'" answered
    tx 'world'
    printf 'PASS: a prompt from the phone shows in the interface, marked with the phone'"'"'s name, and its reply\n'
    # The phone opens this conversation, on screen: the footer names it.
    script "$T/phv" <<EOF2
send {"type":"presence","payload":{"visible":true}}
send {"type":"sync","session":"$SESS2","seq":-1}
expect "type":"sync"
EOF2
    done_ok $PR "v2 watch"
    say 'expect Phone V2 watching'
    tx 'Phone V2 watching' # the footer's cells that changed: "Phone V2 watching"
    printf 'PASS: the footer names the phone that has this conversation open\n'
    # The phone starts a request that waits; a line typed in the interface meanwhile steers it.
    rm -f "$WS/started" "$WS/release"
    script "$T/phv" <<EOF2
cmd k-v2-prompt-000002 {"type":"command","session":"$SESS2","key":"k-v2-prompt-000002","payload":{"type":"prompt","message":"hold from the phone"}}
expect "command":"prompt","success":true
EOF2
    done_ok $PR "v2 hold"
    i=0; until [ -e "$WS/started" ]; do i=$((i + 1)); [ "$i" -lt $TRIES ] || fail "v2 hold: did not start"; sleep 0.05; done
    say 'expect A request from elsewhere is running here' 'send steer from the mac\r'
    until_sql "SELECT count(*) FROM pic_inbox WHERE json_extract(command, '\$.message') = 'steer from the mac'" 1
    touch "$WS/release"
    until_sql "SELECT status FROM pic_submission WHERE request_key LIKE 'rc:%:k-v2-prompt-000002'" answered
    [ "$(q "SELECT count(*) FROM pic_entry WHERE kind = 'user' AND body = 'steer from the mac'")" = 1 ] || fail "v2 steer: entries"
    [ "$(q "SELECT count(*) FROM pic_submission")" = 3 ] || fail "v2 steer: the line started a request of its own"
    printf 'PASS: a line typed in the interface while the phone'"'"'s request runs steers it through the inbox\n'
    # Killed: the interface starts it again. (The driver reads the screen only while it waits.)
    say 'expect pic remote ended (signal 9); starting it again'
    kill -9 "$RCP"
    i=0
    until "$PIC" remote status --json > "$T/v2status.json" && grep -qF '"state":"connected"' "$T/v2status.json" &&
        ! grep -qF "\"pid\":$RCP," "$T/v2status.json"; do
        i=$((i + 1))
        [ "$i" -lt $((TRIES / 2)) ] || fail "v2 restart: $(cat "$T/v2status.json"): $(plain | grep -v "^\s*$" | tail -12)"
        sleep 0.1
    done
    RCP2=$("$SQLITE3" :memory: "SELECT json_extract(readfile('$T/v2status.json'), '\$.pid')")
    bg "$RCP2"
    tx 'pic remote ended (signal 9); starting it again'
    printf 'PASS: a pic remote killed while the interface runs is started again\n'
    say 'send \x04\x04'
    exec 4>&-
    gone $TP
    [ "$rc" = 0 ] || fail "v2: driver exit $rc: $(cat "$T/tui2.out")"
    kill -0 "$RCP2" 2> /dev/null || fail "v2: pic remote ended with the interface"
    "$PIC" remote stop > "$T/v2stop.out" 2>&1 || fail "v2 stop: $(cat "$T/v2stop.out")"
    "$PIC" remote status > "$T/v2status.out"
    grep -qF 'pic remote is not running' "$T/v2status.out" || fail "v2 stop: $(cat "$T/v2status.out")"
    printf 'PASS: pic remote outlives the interface; pic remote stop ends it\n'
    # Opened again, the conversation still says which messages a phone sent.
    "$DRIVE" "$T/tui3.tx" 220 70 "$PIC" --db "$DB" --workspace "$WS" --model fake/m -c > "$T/tui3.out" 2>&1 <<'EOF3' ||
expect hold from the phone
wait 300
send \x04\x04
EOF3
        fail "reopened: $(cat "$T/tui3.out")"
    perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/tui3.tx" | grep -q 'from [^:]*: hello from the phone' ||
        fail "reopened: the phone's prompt is not marked: $(perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/tui3.tx" | grep -F 'hello from the phone')"
    perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/tui3.tx" | grep -q 'from [^:]*: mac question' && fail "reopened: the terminal's prompt marked"
    printf 'PASS: a conversation opened again marks the messages a phone sent\n'
fi
