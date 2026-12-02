#!/bin/sh
# Scaled inline image previews in the terminal UI, on a pseudo-terminal against
# a fake server and fake clipboard (PIC_CLIPBOARD_IMAGE_FILE). Covers:
#   - PI_IMAGE_PROTOCOL=kitty and iterm2 (inline and fullscreen)
#   - PI_IMAGE_PROTOCOL=none and terminal.showImages=false fallbacks
#   - read tool returning an image live and replayed on session resume
set -eu
PIC=${PIC:?set PIC to the pic binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
DRIVE=${DRIVE:?set DRIVE to the pty_drive binary}
S=$(cd "$(dirname "$0")/../pic/streams" && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-tui-images.XXXXXX")
spid=
cleanup() { [ -n "$spid" ] && kill "$spid" 2>/dev/null || :; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
mkdir "$T/ws" "$T/log" "$T/home" "$T/tmp"
export HOME="$T/home" ANTHROPIC_API_KEY=pic-tui-img-key PIC_MODELS_FILE="$T/models.json" PIC_MODEL_CATALOG=offline
export PIC_NO_NATIVE_CLIPBOARD=1 TERM=xterm-256color TMPDIR="$T/tmp"
"$PIC" settings cacheRetention none > /dev/null

PNG_B64='iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg=='
printf '%s' "$PNG_B64" | base64 -d > "$T/ws/dot.png" 2>/dev/null || printf '%s' "$PNG_B64" | base64 -D > "$T/ws/dot.png"
[ "$(wc -c < "$T/ws/dot.png" | tr -d ' ')" = 70 ] || fail "fixture: dot.png"

cat > "$T/read_img.sse" <<'EOF'
event: message_start
data: {"type":"message_start","message":{"id":"msg_01","type":"message","role":"assistant","model":"claude-opus-5-5","content":[],"stop_reason":null,"usage":{"input_tokens":25,"output_tokens":1}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_img1","name":"read","input":{}}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"path\": \"dot.png\"}"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"tool_use","stop_sequence":null},"usage":{"output_tokens":30}}

event: message_stop
data: {"type":"message_stop"}

EOF

"$SERVER" "$T/port" "$T/log" 120 \
    "sse:$S/text.sse" "sse:$S/text.sse" \
    "sse:$S/text.sse" "sse:$S/text.sse" \
    "sse:$S/text.sse" "sse:$S/text.sse" \
    "sse:$T/read_img.sse" "sse:$S/text.sse" \
    "sse:$T/read_img.sse" "sse:$S/text.sse" &
spid=$!
i=0
while [ ! -s "$T/port" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "server"; sleep 0.05; done
printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$ANTHROPIC_API_KEY","models":[{"id":"m","contextWindow":200000,"input":["text","image"]}]}}}' \
    "$(cat "$T/port")" > "$T/models.json"

has_raw() { perl -e 'my $needle = shift; local $/; my $s = <STDIN>; exit(index($s, $needle) >= 0 ? 0 : 1)' "$2" < "$1" || fail "$3"; }
lacks_raw() { perl -e 'my $needle = shift; local $/; my $s = <STDIN>; exit(index($s, $needle) < 0 ? 0 : 1)' "$2" < "$1" || fail "$3"; }

drive_db() {
    name=$1 mode=$2 db=$3
    shift 3
    "$DRIVE" "$T/$name.tx" 80 24 "$PIC" --tui-mode "$mode" --db "$db" --workspace "$T/ws" --model fake/m "$@" ||
        fail "$name: $(perl -pe 's/\e\[[0-9;?]*[A-Za-z]//g; s/\r//g' "$T/$name.tx" | grep -v '^\s*$' | tail -8)"
}

export PIC_CLIPBOARD_IMAGE_FILE="$T/ws/dot.png"

# 1. Kitty protocol (regular and fullscreen): emits APC graphics, strips Pimg marker, deletes on exit.
for mode in regular fullscreen; do
    PI_IMAGE_PROTOCOL=kitty drive_db "kitty-$mode" "$mode" "$T/j-kitty-$mode" <<'EOS'
expect pic fake/m
send look \x16\r
expect Hello, "world"
send \x04\x04
expect pic: conversation
EOS
    has_raw "$T/kitty-$mode.tx" "$(printf '\033_Ga=T,f=100,q=2,C=1')" "kitty $mode: emits Kitty graphics"
    has_raw "$T/kitty-$mode.tx" "$(printf '\033_Ga=d,d=A,q=2\033\\')" "kitty $mode: emits delete-all on exit"
    lacks_raw "$T/kitty-$mode.tx" "$(printf '\033_Pimg:')" "kitty $mode: strips internal metadata marker"
done
printf 'PASS: PI_IMAGE_PROTOCOL=kitty renders attached image previews and cleans up on exit (regular and fullscreen)\n'

# 2. iTerm2 protocol (regular and fullscreen): emits OSC 1337 graphics, strips Pimg marker.
for mode in regular fullscreen; do
    PI_IMAGE_PROTOCOL=iterm2 drive_db "iterm2-$mode" "$mode" "$T/j-iterm2-$mode" <<'EOS'
expect pic fake/m
send look \x16\r
expect Hello, "world"
send \x04\x04
expect pic: conversation
EOS
    has_raw "$T/iterm2-$mode.tx" "$(printf '\033]1337;File=inline=1;size=70;')" "iterm2 $mode: emits OSC 1337 graphics"
    lacks_raw "$T/iterm2-$mode.tx" "$(printf '\033_Pimg:')" "iterm2 $mode: strips internal metadata marker"
done
printf 'PASS: PI_IMAGE_PROTOCOL=iterm2 renders attached image previews (regular and fullscreen)\n'

# 3. PI_IMAGE_PROTOCOL=none: renders muted fallback text with no graphics escapes.
PI_IMAGE_PROTOCOL=none drive_db "none-fs" fullscreen "$T/j-none" <<'EOS'
expect pic fake/m
send look \x16\r
expect Hello, "world"
send \x04\x04
expect pic: conversation
EOS
has_raw "$T/none-fs.tx" "[Image: image/png 1x1 (70 B)]" "none: shows fallback placeholder"
lacks_raw "$T/none-fs.tx" "$(printf '\033_Ga=T')" "none: no Kitty graphics"
lacks_raw "$T/none-fs.tx" "$(printf '\033]1337;File=')" "none: no iTerm2 graphics"
printf 'PASS: PI_IMAGE_PROTOCOL=none renders text fallback with no graphics sequences\n'

# 4. terminal.showImages=false suppresses graphics even when PI_IMAGE_PROTOCOL=kitty.
"$PIC" settings terminal.showImages false > /dev/null
PI_IMAGE_PROTOCOL=kitty drive_db "off-fs" fullscreen "$T/j-off" <<'EOS'
expect pic fake/m
send look \x16\r
expect Hello, "world"
send \x04\x04
expect pic: conversation
EOS
has_raw "$T/off-fs.tx" "[Image: image/png 1x1 (70 B)]" "showImages=false: shows fallback placeholder"
lacks_raw "$T/off-fs.tx" "$(printf '\033_Ga=T')" "showImages=false: suppresses Kitty graphics"
"$PIC" settings terminal.showImages true > /dev/null
printf 'PASS: terminal.showImages=false suppresses inline image previews\n'

# 5. read tool returning an image renders live (fullscreen & regular) and on session resume.
for mode in fullscreen regular; do
    PI_IMAGE_PROTOCOL=kitty drive_db "tool-$mode" "$mode" "$T/j-tool-$mode" <<'EOS'
expect pic fake/m
send read the dot\r
expect Hello, "world"
send \x04\x04
expect pic: conversation
EOS
    has_raw "$T/tool-$mode.tx" "$(printf '\033_Ga=T,f=100,q=2,C=1')" "tool $mode: read image emits Kitty graphics"
    lacks_raw "$T/tool-$mode.tx" "$(printf '\033_Pimg:')" "tool $mode: strips internal metadata marker"
done

# Resume the fullscreen tool session with Kitty enabled -> replays tool image preview!
PI_IMAGE_PROTOCOL=kitty drive_db "resume-kitty" fullscreen "$T/j-tool-fullscreen" -c <<'EOS'
expect Hello, "world"
send \x04\x04
expect pic: conversation
EOS
has_raw "$T/resume-kitty.tx" "$(printf '\033_Ga=T,f=100,q=2,C=1')" "resume kitty: replays tool image preview"

# Resume the same session with terminal.showImages=false -> replays fallback placeholder with filename!
"$PIC" settings terminal.showImages false > /dev/null
PI_IMAGE_PROTOCOL=kitty drive_db "resume-off" fullscreen "$T/j-tool-fullscreen" -c <<'EOS'
expect Hello, "world"
send \x04\x04
expect pic: conversation
EOS
has_raw "$T/resume-off.tx" "[Image: dot.png image/png 1x1 (70 B)]" "resume off: replays fallback with filename"
lacks_raw "$T/resume-off.tx" "$(printf '\033_Ga=T')" "resume off: no Kitty graphics"
printf 'PASS: read tool image renders live and on session resume (Kitty and fallback)\n'
