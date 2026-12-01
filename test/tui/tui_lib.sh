#!/bin/sh
# Shared harness helpers for test/tui/tui_*.sh shards.
# Sourced after PIC, SERVER, DRIVE, FAULTS, S, V, T and HOME are set.
: "${PIC:?set PIC to the pic binary}"
: "${SERVER:?set SERVER to the fake_server binary}"
: "${DRIVE:?set DRIVE to the pty_drive binary}"
: "${T:?set T to the temp dir}"
SQLITE3=${SQLITE3:-sqlite3}
export HOME="${HOME:-$T/home}"
mkdir -p "$HOME"
export ANTHROPIC_API_KEY=pic-tui-test-key PIC_MODEL_CATALOG=offline
unset TMUX STY TERM_PROGRAM_VERSION
export TERM=xterm-256color TERM_PROGRAM=Apple_Terminal # deterministic terminal; Apple_Terminal hides OSC 8 in PTY expects unless a test opts in
export T # pty_drive scripts name files as $T/...
export PIC_NO_NATIVE_CLIPBOARD=1 # never the real clipboard
unset PIC_TEST_PASSPHRASE OPENAI_API_KEY GROQ_API_KEY
pids=
cleanup() {
    for p in $pids; do kill "$p" 2>/dev/null || :; done
    rm -rf -- "$T"
}
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
bg() { pids="$pids $1"; }
rpid=
touch_when() { # FILE PATTERN TARGET: create TARGET once PATTERN is in FILE (waits up to 30s, then gives up)
    (
        n=0
        until grep -aqF -- "$2" "$1" 2>/dev/null; do
            n=$((n + 1))
            [ "$n" -lt 600 ] || exit 0
            sleep 0.05
        done
        : > "$3"
    ) &
    rpid=$!
    bg "$rpid"
}
plain() { perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$1"; }
last_at() { perl -0777 -ne 'BEGIN { $s = shift; $s =~ s/\\e/\e/g } print rindex($_, $s), "\n"' "$2" "$1"; }
after_leave() {
    perl -0777 -ne '$i = rindex($_, "\e[?1049l"); $_ = $i < 0 ? "" : substr($_, $i + 8);
        s/\e\][^\a]*\a//g; s/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g; print' "$1"
}
start_server() { # PORTFILE LOGDIR DEADLINE SPEC...
    portfile=$1 logdir=$2 deadline=$3
    shift 3
    mkdir -p "$logdir"
    "$SERVER" "$portfile" "$logdir" "$deadline" "$@" &
    bg $!
    i=0
    while [ ! -s "$portfile" ]; do
        i=$((i + 1))
        [ "$i" -lt 600 ] || fail "server $portfile"
        sleep 0.05
    done
}
write_models() { # PORTFILE MODELSFILE [MODELS_JSON_LIST]
    models_list=${3:-'{"id":"m","contextWindow":200000},{"id":"r","contextWindow":200000,"reasoning":true}'}
    printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$ANTHROPIC_API_KEY","models":[%s]}}}' \
        "$(cat "$1")" "$models_list" > "$2"
}
drive_with() { # MODE COLS ROWS DB WS MODEL NAME [pic args...]
    d_mode=$1 d_cols=$2 d_rows=$3 d_db=$4 d_ws=$5 d_model=$6 d_name=$7
    shift 7
    if [ "$d_mode" = default ]; then
        "$DRIVE" "$T/$d_name.tx" "$d_cols" "$d_rows" "$PIC" --db "$d_db" --workspace "$d_ws" --model "$d_model" "$@" ||
            fail "$d_name: $(plain "$T/$d_name.tx" | grep -v '^\s*$' | tail -8)"
    else
        "$DRIVE" "$T/$d_name.tx" "$d_cols" "$d_rows" "$PIC" --tui-mode "$d_mode" --db "$d_db" --workspace "$d_ws" --model "$d_model" "$@" ||
            fail "$d_name: $(plain "$T/$d_name.tx" | grep -v '^\s*$' | tail -8)"
    fi
}
